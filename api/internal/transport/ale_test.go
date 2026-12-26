package transport

import (
	"context"
	"errors"
	"reflect"
	"strings"
	"sync"
	"testing"
	"time"

	rad "github.com/Rhizomatica/hermes-radio-daemon/api/cgo/radio"
)

// fakeAle is ALE's link layer: a call is answered after linkPolls polls of
// its state (or never, with answer false), and a terminate ends the link.
type fakeAle struct {
	mu           sync.Mutex
	handoff      string
	ending       bool
	closingPolls chan struct{}
	id           uint64
	mode         string
	state        string
	peer         string
	answer       bool
	polls        int
	linkPolls    int
	called       []string // "to amd"
	ended        int
}

func newAle(mode string) *fakeAle {
	idle := "IDLE"
	if mode == "monitor" {
		idle = "OFF"
	}
	return &fakeAle{handoff: "data", mode: mode, state: idle, answer: true, linkPolls: 2}
}

func (a *fakeAle) AleState() rad.AleState {
	a.mu.Lock()
	defer a.mu.Unlock()
	if a.state == "CALLING" {
		a.polls++
		if a.polls >= a.linkPolls {
			if a.answer {
				a.state = "LINKED"
			} else {
				a.state, a.peer = "SCANNING", ""
			}
		}
	}
	if a.ending {
		select {
		case a.closingPolls <- struct{}{}:
		default:
		}
	}
	return rad.AleState{Call: rad.AleSession{ID: a.id}, Handoff: a.handoff, Ending: a.ending, Running: true, Mode: a.mode, State: a.state, Peer: a.peer}
}

func (a *fakeAle) AleCall(to, amd, generation, waveform string) (uint64, error) {
	a.mu.Lock()
	defer a.mu.Unlock()
	if a.state != "IDLE" && a.state != "SCANNING" {
		return 0, errors.New("busy")
	}
	a.called = append(a.called, to+" "+amd)
	a.state, a.peer, a.polls = "CALLING", to, 0
	a.id++
	return a.id, nil
}

func (a *fakeAle) AleTerminate(id uint64) error {
	a.mu.Lock()
	defer a.mu.Unlock()
	if a.state != "LINKED" || id != a.id {
		return errors.New("no link")
	}
	a.ended++
	a.state, a.peer = "SCANNING", ""
	return nil
}

func (a *fakeAle) snapshot() ([]string, int) {
	a.mu.Lock()
	defer a.mu.Unlock()
	return append([]string(nil), a.called...), a.ended
}

// waitIdle waits for the calls over ALE to end.
func waitIdle(t *testing.T) {
	t.Helper()
	for end := time.Now().Add(5 * time.Second); aleCalling(); {
		if time.Now().After(end) {
			t.Fatal("the call over ALE did not end")
		}
		time.Sleep(time.Millisecond)
	}
}

func fastAle(t *testing.T) {
	poll := AlePoll
	AlePoll = time.Millisecond
	t.Cleanup(func() { AlePoll = poll })
}

func TestAleAddress(t *testing.T) {
	for _, c := range []struct {
		st   Station
		want string
	}{
		{Station{Name: "B0AA", Aliases: []string{"gw"}}, "B0AA"},
		{Station{Name: "pu2uit-2"}, "PU2UIT"},                          // base callsign, upper case
		{Station{Name: "mercedes", Aliases: []string{"B0AF"}}, "B0AF"}, // NNCP's name, then UUCP's
		{Station{Name: "mercedes"}, ""},
		{Station{Name: "1234"}, ""},
		{Station{Name: "ABCDEFGHIJ12345X"}, ""}, // longer than an ALE address
	} {
		if got := AleAddress(c.st); got != c.want {
			t.Errorf("AleAddress(%+v) = %q, want %q", c.st, got, c.want)
		}
	}
}

// A call over the air, with ALE scanning: the ALE link (asking for data),
// the call on it, then the link's end.
func TestCallOverAle(t *testing.T) {
	station(t, ptr(sysFile), []string{"gw"})
	fastAle(t)
	f, a := newFake(), newAle("scan")
	l := New(Settings{Prefer: UUCP, UucicoAirOptions: []string{"-Y"}}, f).WithAle(a)
	busyDuring := false
	f.callHook = func(context.Context) { busyDuring = l.Calling() }

	kinds, ids, err := l.CallTracked("B0AB", "")
	if err != nil || !reflect.DeepEqual(kinds, []Kind{UUCP}) {
		t.Fatalf("Call = %v %v", kinds, err)
	}
	waitIdle(t)
	results := Transfers()
	if len(ids) != 1 || len(results) == 0 || results[0].ID != ids[0] || results[0].CallID != "1" || results[0].Phase != "completed" {
		t.Fatalf("transfers %v %v", ids, results)
	}
	called, ended := a.snapshot()
	if !reflect.DeepEqual(called, []string{"B0AB ^D"}) || ended != 1 {
		t.Errorf("ALE calls %q, %d links ended", called, ended)
	}
	if f.last() != "call uucico -m -Y -S B0AB" {
		t.Errorf("ran %q", f.last())
	}
	if !busyDuring {
		t.Error("not busy during the call")
	}
	if l.Calling() {
		t.Error("still busy after it")
	}
}

// No answer: nothing runs, no link to end.
func TestCallOverAleUnanswered(t *testing.T) {
	station(t, ptr(sysFile), nil)
	fastAle(t)
	f, a := newFake(), newAle("listen")
	a.answer = false
	l := New(Settings{}, f).WithAle(a)
	if _, err := l.Call("B0AB", ""); err != nil {
		t.Fatal(err)
	}
	waitIdle(t)
	for _, c := range f.calls {
		if strings.HasPrefix(c, "call ") {
			t.Errorf("ran %q with no link", c)
		}
	}
	if _, ended := a.snapshot(); ended != 0 {
		t.Errorf("ended %d links", ended)
	}
}

// Over TCP, or with ALE only monitoring, a call goes straight out.
func TestCallWithoutAleLink(t *testing.T) {
	station(t, ptr(sysFile), nil)
	f, a := newFake(), newAle("scan")
	l := New(Settings{UucicoTCPSystems: []string{"B0AA"}}, f).WithAle(a)
	if _, err := l.Call("B0AA", ""); err != nil || f.last() != "start uucico -m -S B0AA" {
		t.Errorf("over TCP: %v, ran %q", err, f.last())
	}
	l = New(Settings{}, f).WithAle(newAle("monitor"))
	if _, err := l.Call("B0AB", ""); err != nil || f.last() != "start uucico -m -S B0AB" {
		t.Errorf("ALE monitoring: %v, ran %q", err, f.last())
	}
	if called, _ := a.snapshot(); len(called) != 0 {
		t.Errorf("ALE called %q", called)
	}
}

func TestCallOverAleNeedsACallsign(t *testing.T) {
	station(t, ptr("system mercedes\nport HF\n"), nil)
	l := New(Settings{}, newFake()).WithAle(newAle("scan"))
	if _, err := l.Call("mercedes", ""); !errors.Is(err, ErrNoAleAddress) {
		t.Errorf("Call = %v", err)
	}
}

// Every station with work queued, one ALE link after another.
func TestCallEveryoneOverAle(t *testing.T) {
	station(t, ptr(sysFile), nil)
	fastAle(t)
	f, a := newFake(), newAle("scan")
	f.out["uustat"] = "B0AB.C00A9 B0AB root 11-06 16:00 Executing dec_message (sending 99 bytes)\n" +
		"B0AA.C00A6 B0AA root 11-06 15:23 Executing rmail a@b (sending 1234 bytes)\n" +
		"B0AA.C00A7 B0AA root 11-06 15:24 Executing rmail c@d (sending 99 bytes)\n"
	l := New(Settings{}, f).WithAle(a)
	if kinds, err := l.Call("", ""); err != nil || !reflect.DeepEqual(kinds, []Kind{UUCP}) {
		t.Fatalf("Call = %v %v", kinds, err)
	}
	waitIdle(t)
	called, ended := a.snapshot()
	// B0AA: 1234 + 99 bytes, 2 kB (^Q:1); B0AB: 99 bytes, 1 kB (^Q:0)
	if !reflect.DeepEqual(called, []string{"B0AA ^D ^Q:1", "B0AB ^D ^Q:0"}) || ended != 2 {
		t.Errorf("ALE calls %q, %d links ended", called, ended)
	}
}

// Stop ends the call in progress and the link, and calls no one else.
func TestStopCallOverAle(t *testing.T) {
	station(t, ptr(sysFile), nil)
	fastAle(t)
	f, a := newFake(), newAle("scan")
	f.out["uustat"] = "B0AA.C00A6 B0AA root 11-06 15:23 Executing rmail a@b (sending 1234 bytes)\n" +
		"B0AB.C00A9 B0AB root 11-06 16:00 Executing dec_message (sending 99 bytes)\n"
	running := make(chan struct{})
	f.callHook = func(ctx context.Context) {
		close(running)
		<-ctx.Done()
	}
	l := New(Settings{}, f).WithAle(a)
	if _, err := l.Call("", ""); err != nil {
		t.Fatal(err)
	}
	<-running
	if _, err := l.Call("B0AB", ""); !errors.Is(err, ErrBusy) {
		t.Errorf("a second call: %v", err)
	}
	l.Stop()
	waitIdle(t)
	if called, ended := a.snapshot(); !reflect.DeepEqual(called, []string{"B0AA ^D ^Q:1"}) || ended != 1 {
		t.Errorf("ALE calls %q, %d links ended", called, ended)
	}
}

func TestQueueToken(t *testing.T) {
	for _, c := range []struct {
		bytes int64
		want  string
	}{{0, ""}, {1, "^Q:0"}, {1024, "^Q:0"}, {1025, "^Q:1"}, {4096, "^Q:1"}, {4097, "^Q:2"},
		{1 << 40, "^Q:9"}} {
		if got := queueToken(c.bytes); got != c.want {
			t.Errorf("queueToken(%d) = %q, want %q", c.bytes, got, c.want)
		}
	}
}

// An SOS's calls say so; the queue's size rides along.
func TestCallOverAleSOS(t *testing.T) {
	station(t, ptr(sysFile), nil)
	fastAle(t)
	f, a := newFake(), newAle("listen")
	f.out["uustat"] = "B0AA.C00A7 B0AA root 11-06 15:24 Executing dec_beacon (sending 14 bytes)\n"
	l := New(Settings{}, f).WithAle(a).WithSOS()
	if _, err := l.Call("B0AA", ""); err != nil {
		t.Fatal(err)
	}
	waitIdle(t)
	if called, _ := a.snapshot(); !reflect.DeepEqual(called, []string{"B0AA ^D ^Q:0 ^SOS"}) {
		t.Errorf("ALE calls %q", called)
	}
}

func TestNoTransferOnVoiceLink(t *testing.T) {
	fastAle(t)
	a := newAle("listen")
	a.handoff = "voice"
	l := New(Settings{}, newFake()).WithAle(a)
	id, err := a.AleCall("B0AB", "^D", "", "")
	if err != nil {
		t.Fatal(err)
	}
	if err := l.aleLink(context.Background(), "B0AB", id); err == nil {
		t.Fatal("accepted a voice handoff")
	}
}

func TestTransferDrainsOnARQRelease(t *testing.T) {
	station(t, ptr(sysFile), nil)
	fastAle(t)
	f, a := newFake(), newAle("listen")
	l := New(Settings{Prefer: UUCP}, f).WithAle(a)
	a.closingPolls = make(chan struct{}, 2)
	f.callHook = func(ctx context.Context) {
		a.mu.Lock()
		a.ending = true
		a.mu.Unlock()
		// The watcher must survive the first poll of the closing link.
		for i := 0; i < 2; i++ {
			select {
			case <-a.closingPolls:
			case <-ctx.Done():
				t.Error("transport killed on ARQ release")
				return
			case <-time.After(time.Second):
				t.Error("no poll of closing link")
				return
			}
		}
	}
	if _, err := l.Call("B0AB", ""); err != nil {
		t.Fatal(err)
	}
	waitIdle(t)
	if _, ended := a.snapshot(); ended != 0 || Transfers()[0].Phase != "completed" {
		t.Fatalf("terminated=%d transfer=%v", ended, Transfers()[0])
	}
	if err := l.aleLink(context.Background(), "B0AB", 1); err == nil {
		t.Fatal("started new work on closing link")
	}
}

func TestTransferStopsOnReplacement(t *testing.T) {
	for _, tc := range []struct {
		result error
		phase  string
	}{{context.Canceled, "interrupted"}, {nil, "completed"}} {
		t.Run(tc.phase, func(t *testing.T) {
			station(t, ptr(sysFile), nil)
			fastAle(t)
			f, a := newFake(), newAle("listen")
			f.err["uucico"] = tc.result
			l := New(Settings{Prefer: UUCP}, f).WithAle(a)
			stopped := false
			f.callHook = func(ctx context.Context) {
				a.mu.Lock()
				a.id++ // a different call to the same station
				a.mu.Unlock()
				select {
				case <-ctx.Done():
					stopped = true
				case <-time.After(time.Second):
				}
			}
			if _, err := l.Call("B0AB", ""); err != nil {
				t.Fatal(err)
			}
			waitIdle(t)
			if _, ended := a.snapshot(); !stopped || ended != 0 {
				t.Fatalf("stopped=%v terminated=%d", stopped, ended)
			}
			if got := Transfers()[0].Phase; got != tc.phase {
				t.Fatalf("phase=%s want %s", got, tc.phase)
			}
		})
	}
}
