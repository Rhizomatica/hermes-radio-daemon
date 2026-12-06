package caller

import (
	"context"
	"io"
	"log/slog"
	"reflect"
	"testing"
	"time"

	rad "github.com/Rhizomatica/hermes-radio-daemon/api/cgo/radio"
	"github.com/Rhizomatica/hermes-radio-daemon/api/internal/store"
	"github.com/Rhizomatica/hermes-radio-daemon/api/internal/transport"
)

// fakeCalls is the transport layer: a queue, the stations, and the calls
// placed; a call stays "in progress" until done() is called.
type fakeCalls struct {
	jobs     []transport.Job
	stations []transport.Station
	calls    []string // "dest via"
	calling  bool
}

func (f *fakeCalls) Calling() bool { return f.calling }
func (f *fakeCalls) Call(dest string, via transport.Kind) ([]transport.Kind, error) {
	f.calls = append(f.calls, dest+" "+string(via))
	f.calling = true
	return []transport.Kind{via}, nil
}
func (f *fakeCalls) Queue(context.Context) ([]transport.Job, error) { return f.jobs, nil }
func (f *fakeCalls) Stations() []transport.Station                  { return f.stations }

// done ends the call in progress, taking the jobs for station off the queue
// when it worked.
func (f *fakeCalls) done(station string, worked bool) {
	f.calling = false
	if !worked {
		return
	}
	var left []transport.Job
	for _, j := range f.jobs {
		if j.Station != station {
			left = append(left, j)
		}
	}
	f.jobs = left
}

type fakeSchedules []store.Schedule

func (s fakeSchedules) ListSchedules(context.Context) ([]store.Schedule, error) { return s, nil }

var zone = time.FixedZone("station", -5*3600)

type rig struct {
	c   *Caller
	f   *fakeCalls
	now time.Time
	set rad.TransportSettings
}

func newRig(sched Schedules) *rig {
	r := &rig{
		f:   &fakeCalls{},
		now: time.Date(2026, time.December, 7, 9, 0, 0, 0, zone),
		set: rad.TransportSettings{Caller: rad.CallerSettings{Enable: true, Retries: 3, RetryInterval: time.Minute}},
	}
	r.c = &Caller{
		Settings:  func() rad.TransportSettings { return r.set },
		Layer:     func() Calls { return r.f },
		Schedules: sched,
		Now:       func() time.Time { return r.now },
		Rand:      func() float64 { return 0.5 }, // no spread: the waits are exact
		Log:       slog.New(slog.NewTextHandler(io.Discard, nil)),
	}
	return r
}

func job(id, station string, queued time.Time) transport.Job {
	return transport.Job{ID: id, Transport: transport.UUCP, Station: station, QueuedAt: queued}
}

func (r *rig) tick(advance time.Duration) {
	r.now = r.now.Add(advance)
	r.c.Tick(context.Background())
}

func TestOff(t *testing.T) {
	r := newRig(nil)
	r.set.Caller.Enable = false
	r.f.jobs = []transport.Job{job("uucp.B0AH.1", "B0AH", r.now)}
	r.tick(0)
	if len(r.f.calls) != 0 {
		t.Errorf("calls with the caller off: %v", r.f.calls)
	}
}

// Traffic is called, the oldest first, one call at a time; nothing is
// called for a station with nothing queued.
func TestCallsTrafficOldestFirst(t *testing.T) {
	r := newRig(nil)
	r.f.stations = []transport.Station{{Name: "B0AB"}, {Name: "B0AH"}, {Name: "B0AC"}}
	r.f.jobs = []transport.Job{job("uucp.B0AH.2", "B0AH", r.now.Add(-time.Minute)),
		job("uucp.B0AB.1", "B0AB", r.now.Add(-time.Hour))}
	r.tick(0)
	r.tick(time.Second) // still calling: nothing more
	if !reflect.DeepEqual(r.f.calls, []string{"B0AB uucp"}) {
		t.Fatalf("calls = %v", r.f.calls)
	}
	r.f.done("B0AB", true)
	r.tick(time.Second)
	r.f.done("B0AH", true)
	r.tick(time.Second)
	if !reflect.DeepEqual(r.f.calls, []string{"B0AB uucp", "B0AH uucp"}) {
		t.Errorf("calls = %v", r.f.calls)
	}
}

// A call that leaves its jobs failed: retried after 1, then 2 minutes, and
// after the third attempt the station waits for new traffic.
func TestRetriesThenNewTraffic(t *testing.T) {
	r := newRig(nil)
	r.f.jobs = []transport.Job{job("uucp.B0AH.1", "B0AH", r.now)}
	attempts := func() int { return len(r.f.calls) }
	r.tick(0) // attempt 1
	r.f.done("B0AH", false)
	r.tick(59 * time.Second) // settles; the wait is 60 s from here
	if attempts() != 1 {
		t.Fatalf("retried early: %v", r.f.calls)
	}
	r.tick(60 * time.Second) // attempt 2
	if attempts() != 2 {
		t.Fatalf("no retry after a minute: %v", r.f.calls)
	}
	r.f.done("B0AH", false)
	r.tick(time.Second)
	r.tick(119 * time.Second)
	if attempts() != 2 {
		t.Fatalf("second wait not doubled: %v", r.f.calls)
	}
	r.tick(time.Second) // attempt 3
	r.f.done("B0AH", false)
	r.tick(time.Second) // gives up
	r.tick(time.Hour)
	if attempts() != 3 {
		t.Fatalf("tried past caller_retries: %v", r.f.calls)
	}
	r.f.jobs = append(r.f.jobs, job("uucp.B0AH.2", "B0AH", r.now))
	r.tick(time.Second)
	if attempts() != 4 {
		t.Errorf("new traffic not called: %v", r.f.calls)
	}
}

// Windows: outside them nothing is called; inside, only their stations (or
// every station, for a window that lists none).
func TestWindows(t *testing.T) {
	sc := store.Schedule{ID: 1, Title: "w", Start: "10:00", End: "11:00", Enabled: true, ByDay: []string{},
		Transport: "uucp", Stations: []string{"B0AH"}}
	r := newRig(fakeSchedules{sc})
	r.f.jobs = []transport.Job{job("uucp.B0AB.1", "B0AB", r.now), job("uucp.B0AH.1", "B0AH", r.now)}
	r.tick(0) // 09:00: no window open
	if len(r.f.calls) != 0 {
		t.Fatalf("called outside the window: %v", r.f.calls)
	}
	r.tick(time.Hour) // 10:00
	if !reflect.DeepEqual(r.f.calls, []string{"B0AH uucp"}) {
		t.Fatalf("in the window = %v", r.f.calls)
	}
	r.f.done("B0AH", true)
	r.tick(time.Second)
	if len(r.f.calls) != 1 {
		t.Errorf("B0AB, not in the window, was called: %v", r.f.calls)
	}

	sc.Stations = []string{}
	r = newRig(fakeSchedules{sc})
	r.f.jobs = []transport.Job{job("uucp.B0AB.1", "B0AB", r.now)}
	r.tick(time.Hour)
	if !reflect.DeepEqual(r.f.calls, []string{"B0AB uucp"}) {
		t.Errorf("a window listing none = %v", r.f.calls)
	}
}

func TestCentralServer(t *testing.T) {
	r := newRig(nil)
	r.set.UucicoTCPSystems = []string{"hermes"}
	r.set.Caller.CentralInterval = 315 * time.Second
	r.tick(0)
	r.f.done("hermes", true)
	r.tick(time.Second)
	if !reflect.DeepEqual(r.f.calls, []string{"hermes uucp"}) {
		t.Fatalf("calls = %v", r.f.calls)
	}
	r.tick(315 * time.Second)
	if len(r.f.calls) != 2 {
		t.Errorf("central server not called again: %v", r.f.calls)
	}
}

// With polling, a station of an open window is called with nothing queued,
// once per poll interval.
func TestPoll(t *testing.T) {
	r := newRig(nil)
	r.set.Caller.Poll = 30 * time.Minute
	r.f.stations = []transport.Station{{Name: "B0AH"}}
	r.tick(0)
	if !reflect.DeepEqual(r.f.calls, []string{"B0AH "}) {
		t.Fatalf("poll = %v", r.f.calls)
	}
	r.f.done("B0AH", true)
	r.tick(time.Minute)
	r.tick(time.Minute)
	if len(r.f.calls) != 1 {
		t.Fatalf("polled again too soon: %v", r.f.calls)
	}
	r.tick(30 * time.Minute)
	if len(r.f.calls) != 2 {
		t.Errorf("not polled after the interval: %v", r.f.calls)
	}
}

// Someone else's call (the operator's "call now") holds the caller back.
func TestWaitsForAnotherCall(t *testing.T) {
	r := newRig(nil)
	r.f.jobs = []transport.Job{job("uucp.B0AH.1", "B0AH", r.now)}
	r.f.calling = true
	r.tick(0)
	if len(r.f.calls) != 0 {
		t.Errorf("called during another call: %v", r.f.calls)
	}
}

// Others heard on the channel hold calls back for the busy hold, with ALE
// running its link layer; with ALE only monitoring there is no hold.
func TestBusyHold(t *testing.T) {
	r := newRig(nil)
	r.set.Caller.BusyHold = 30 * time.Second
	ale := rad.AleState{Running: true, Mode: "scan", ChannelHeard: r.now.Add(-10 * time.Second)}
	r.c.Ale = func() rad.AleState { return ale }
	r.f.jobs = []transport.Job{job("uucp.B0AA.1", "B0AA", r.now)}
	r.tick(0)
	r.tick(19 * time.Second) // heard 29 s ago
	if len(r.f.calls) != 0 {
		t.Fatalf("called while the channel was busy: %v", r.f.calls)
	}
	r.tick(time.Second)
	if len(r.f.calls) != 1 {
		t.Fatalf("not called after the hold: %v", r.f.calls)
	}

	r = newRig(nil)
	r.set.Caller.BusyHold = 30 * time.Second
	ale = rad.AleState{Running: true, Mode: "monitor", ChannelHeard: r.now}
	r.c.Ale = func() rad.AleState { return ale }
	r.f.jobs = []transport.Job{job("uucp.B0AA.1", "B0AA", r.now)}
	r.tick(0)
	if len(r.f.calls) != 1 {
		t.Errorf("held back with ALE only monitoring: %v", r.f.calls)
	}
}
