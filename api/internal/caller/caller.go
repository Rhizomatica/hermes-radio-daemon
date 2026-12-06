// Package caller is the station's caller (docs/api-design/hf-channel-access.md
// §13 step 2; main:caller_enable): radiod calls the stations it holds traffic
// for, in the windows of the schedules (api/internal/schedule), over ALE when
// ALE owns the radio, one call at a time. It replaces a gateway's caller.sh,
// which called every station of a window whether or not anything was waiting.
//
// A call that leaves the jobs it was for in the queue failed: the station is
// tried again after main:caller_retry_interval_s, each wait twice the one
// before, give or take half (two stations that failed together spread out),
// for main:caller_retries attempts; then it waits for new traffic for it.
// The central server (main:uucico_tcp_systems) is called every
// main:caller_central_interval_s, as caller.sh did; main:caller_poll_s calls a
// station of an open window that has not been called for that long even with
// nothing for it, for remotes that do not call by themselves.
package caller

import (
	"context"
	"log/slog"
	"math/rand/v2"
	"sort"
	"time"

	rad "github.com/Rhizomatica/hermes-radio-daemon/api/cgo/radio"
	"github.com/Rhizomatica/hermes-radio-daemon/api/internal/schedule"
	"github.com/Rhizomatica/hermes-radio-daemon/api/internal/store"
	"github.com/Rhizomatica/hermes-radio-daemon/api/internal/transport"
)

// TickInterval is how often the caller looks at the queue and the windows.
var TickInterval = 15 * time.Second

// retryBackoff, retryJitter: each wait is this times the one before, give or
// take this share of it (hf-channel-access §12 retry_backoff, retry_jitter).
const (
	retryBackoff = 2.0
	retryJitter  = 0.5
)

// Calls is what the caller needs of the transport layer (transport.Layer).
type Calls interface {
	Calling() bool
	Call(dest string, via transport.Kind) ([]transport.Kind, error)
	Queue(ctx context.Context) ([]transport.Job, error)
	Stations() []transport.Station
}

// Schedules is what the caller needs of the store (store.Store).
type Schedules interface {
	ListSchedules(ctx context.Context) ([]store.Schedule, error)
}

// Caller decides whom to call; Tick does one step.
type Caller struct {
	Settings  func() rad.TransportSettings
	Layer     func() Calls
	Schedules Schedules           // nil: no schedules, so any time
	Ale       func() rad.AleState // nil: no ALE, so no busy rule
	Now       func() time.Time
	Rand      func() float64 // [0, 1): the retries' spread
	Log       *slog.Logger

	stations    map[string]*station
	pending     *pending
	lastCentral time.Time
	central     int // the next of the TCP systems to call
}

type station struct {
	fails    int
	nextTry  time.Time
	lastCall time.Time
	gaveUp   map[string]bool // the jobs it was tried for, when it gave up
}

// pending is the call in progress: whom, and the jobs it was for.
type pending struct {
	station string
	jobs    map[string]bool
	poll    bool
}

// New is the station's caller over its radio and store (nil: no schedules).
func New(r rad.Radio, st *store.Store) *Caller {
	c := &Caller{
		Settings: r.Transport,
		Ale:      r.AleState,
		Layer:    func() Calls { return transport.ForRadio(r) },
		Now:      time.Now,
		Rand:     rand.Float64,
		Log:      slog.Default(),
	}
	if st != nil {
		c.Schedules = st
	}
	return c
}

// Run ticks until ctx ends.
func (c *Caller) Run(ctx context.Context) {
	t := time.NewTicker(TickInterval)
	defer t.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-t.C:
			c.Tick(ctx)
		}
	}
}

func (c *Caller) state(name string) *station {
	if c.stations == nil {
		c.stations = map[string]*station{}
	}
	s := c.stations[name]
	if s == nil {
		s = &station{}
		c.stations[name] = s
	}
	return s
}

// Tick does one step: settles the call that ended, then starts at most one.
func (c *Caller) Tick(ctx context.Context) {
	set := c.Settings()
	if !set.Caller.Enable {
		return
	}
	l := c.Layer()
	if l.Calling() {
		return // ours or anyone's: one call at a time
	}
	now := c.Now()
	jobs, err := l.Queue(ctx)
	if err != nil {
		c.Log.Error("caller: cannot read the queue", "error", err)
		return
	}
	byStation := map[string][]transport.Job{}
	for _, j := range jobs {
		byStation[j.Station] = append(byStation[j.Station], j)
	}
	if c.pending != nil {
		c.settle(byStation[c.pending.station], set.Caller, now)
		c.pending = nil
	}

	if tcp := set.UucicoTCPSystems; set.Caller.CentralInterval > 0 && len(tcp) > 0 &&
		now.Sub(c.lastCentral) >= set.Caller.CentralInterval {
		sys := tcp[c.central%len(tcp)]
		c.central++
		if c.central%len(tcp) == 0 {
			c.lastCentral = now // the round is done
		}
		c.Log.Info("caller: calling the central server", "system", sys)
		if _, err := l.Call(sys, transport.UUCP); err != nil {
			c.Log.Error("caller: call not started", "station", sys, "error", err)
		}
		return
	}

	open, allowed := c.windows(ctx, now)
	if !open || c.busy(set.Caller, now) {
		return
	}
	if p := c.pick(byStation, allowed, l, set.Caller, now); p != nil {
		via := transport.Kind("")
		if js := byStation[p.station]; len(js) > 0 {
			via = js[0].Transport
		}
		st := c.state(p.station)
		st.lastCall = now
		c.Log.Info("caller: calling", "station", p.station, "jobs", len(p.jobs), "poll", p.poll, "attempt", st.fails+1)
		if _, err := l.Call(p.station, via); err != nil {
			c.Log.Error("caller: call not started", "station", p.station, "error", err)
			c.fail(p.station, set.Caller, now)
			return
		}
		c.pending = p
	}
}

// busy: others were heard on the channel within the busy hold (ALE running
// its link layer; hf-channel-access §3 (5)). Not waited for by an SOS, which
// is called straight from the beacon, not here.
func (c *Caller) busy(set rad.CallerSettings, now time.Time) bool {
	if c.Ale == nil || set.BusyHold <= 0 {
		return false
	}
	st := c.Ale()
	if !st.Running || (st.Mode != "listen" && st.Mode != "scan") || st.ChannelHeard.IsZero() {
		return false
	}
	return now.Sub(st.ChannelHeard) < set.BusyHold
}

// windows says whether a window is open now, and the stations its windows
// list (nil: every station, when a window lists none or no schedule is on).
func (c *Caller) windows(ctx context.Context, now time.Time) (bool, map[string]bool) {
	if c.Schedules == nil {
		return true, nil
	}
	list, err := c.Schedules.ListSchedules(ctx)
	if err != nil {
		c.Log.Error("caller: cannot read the schedules", "error", err)
		return false, nil
	}
	enabled := false
	for _, sc := range list {
		enabled = enabled || sc.Enabled
	}
	if !enabled {
		return true, nil // hf-channel-access §12 windows: none, always
	}
	active := schedule.Active(list, now)
	if len(active) == 0 {
		return false, nil
	}
	allowed := map[string]bool{}
	for _, w := range active {
		if len(w.Stations) == 0 {
			return true, nil
		}
		for _, s := range w.Stations {
			allowed[s] = true
		}
	}
	return true, allowed
}

// pick is the next call: the station with the oldest job first, then (with
// polling) a station of an open window not called for a while.
func (c *Caller) pick(byStation map[string][]transport.Job, allowed map[string]bool, l Calls,
	set rad.CallerSettings, now time.Time) *pending {
	names := make([]string, 0, len(byStation))
	for n := range byStation {
		names = append(names, n)
	}
	sort.Slice(names, func(i, k int) bool {
		a, b := oldest(byStation[names[i]]), oldest(byStation[names[k]])
		if !a.Equal(b) {
			return a.Before(b)
		}
		return names[i] < names[k]
	})
	for _, n := range names {
		if allowed != nil && !allowed[n] {
			continue
		}
		ids := jobIDs(byStation[n])
		if c.eligible(n, ids, now) {
			return &pending{station: n, jobs: ids}
		}
	}
	if set.Poll <= 0 {
		return nil
	}
	var poll []string
	if allowed != nil {
		for n := range allowed {
			poll = append(poll, n)
		}
	} else {
		for _, s := range l.Stations() {
			poll = append(poll, s.Name)
		}
	}
	sort.Strings(poll)
	for _, n := range poll {
		if len(byStation[n]) > 0 {
			continue // has traffic: not a poll
		}
		if st := c.state(n); now.Sub(st.lastCall) >= set.Poll && !now.Before(st.nextTry) {
			return &pending{station: n, jobs: map[string]bool{}, poll: true}
		}
	}
	return nil
}

func oldest(js []transport.Job) time.Time {
	t := js[0].QueuedAt
	for _, j := range js[1:] {
		if j.QueuedAt.Before(t) {
			t = j.QueuedAt
		}
	}
	return t
}

func jobIDs(js []transport.Job) map[string]bool {
	ids := make(map[string]bool, len(js))
	for _, j := range js {
		ids[j.ID] = true
	}
	return ids
}

// eligible: not waiting before a retry, and, after giving up, only for new
// traffic.
func (c *Caller) eligible(name string, ids map[string]bool, now time.Time) bool {
	st := c.state(name)
	if st.gaveUp != nil {
		fresh := false
		for id := range ids {
			fresh = fresh || !st.gaveUp[id]
		}
		if !fresh {
			return false
		}
		st.gaveUp, st.fails, st.nextTry = nil, 0, time.Time{}
	}
	return !now.Before(st.nextTry)
}

// settle judges the call that ended by the station's jobs now: it failed if
// any it was for is still there.
func (c *Caller) settle(after []transport.Job, set rad.CallerSettings, now time.Time) {
	p := c.pending
	left := 0
	for _, j := range after {
		if p.jobs[j.ID] {
			left++
		}
	}
	if left == 0 {
		st := c.state(p.station)
		st.fails, st.nextTry, st.gaveUp = 0, time.Time{}, nil
		c.Log.Info("caller: call done", "station", p.station, "jobs", len(p.jobs))
		return
	}
	c.Log.Info("caller: call left jobs queued", "station", p.station, "left", left)
	c.fail(p.station, set, now)
	if st := c.state(p.station); st.fails >= set.Retries {
		st.gaveUp = jobIDs(after)
		c.Log.Warn("caller: giving up until new traffic", "station", p.station, "attempts", st.fails)
	}
}

// fail counts a failed attempt and sets the wait before the next.
func (c *Caller) fail(name string, set rad.CallerSettings, now time.Time) {
	st := c.state(name)
	st.fails++
	wait := float64(set.RetryInterval)
	for i := 1; i < st.fails; i++ {
		wait *= retryBackoff
	}
	wait *= 1 + retryJitter*(2*c.Rand()-1)
	st.nextTry = now.Add(time.Duration(wait))
}
