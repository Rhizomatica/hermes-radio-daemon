package transport

// Calls over ALE (docs/api-design/hf-channel-access.md §4): while ALE owns
// the radio, a call over the air first links with the station by ALE,
// asking for data (AleDataToken in the call's AMD). Once linked, the
// channel is Mercury's: the call runs as it always does (uucico,
// hermes-nncp-call), and when it ends, so does the link. The station
// called answers the link (its ale:answer), and its Mercury, listening as
// always, takes the session.

import (
	"context"
	"errors"
	"log/slog"
	"strconv"
	"strings"
	"sync"
	"time"

	rad "github.com/Rhizomatica/hermes-radio-daemon/api/cgo/radio"
)

// Ale is the station's ALE link layer, as the calls drive it (rad.Radio).
type Ale interface {
	AleState() rad.AleState
	AleCall(to, amd, generation, waveform string) (uint64, error)
	AleTerminate(id uint64) error
}

// AleDataToken in a call's AMD asks the station called for a data link
// (modem/ale_handoff.h ALE_TOKEN_DATA); AleSOSToken says the call is an
// emergency's (hf-channel-access.md §6, §8); aleQueueToken how much is
// queued for the station called: ^Q:n, about 4^n kB.
const (
	AleDataToken  = "^D"
	AleSOSToken   = "^SOS"
	aleQueueToken = "^Q:"
	// aleQueueMax is the largest n: 4^9 kB is 256 MB, more than any HF queue.
	aleQueueMax = 9
	kib         = 1024
)

// queueToken is ^Q:n for bytes queued, n the smallest with 4^n kB >= them
// ("" for none).
func queueToken(bytes int64) string {
	if bytes <= 0 {
		return ""
	}
	kb := (bytes + kib - 1) / kib
	n, size := 0, int64(1)
	for size < kb && n < aleQueueMax {
		n++
		size *= 4
	}
	return aleQueueToken + strconv.Itoa(n)
}

// AleLinkTimeout bounds an ALE call: PC-ALE tries the station on each
// channel of the list in turn, and a call on one channel links in 16 to
// 19 s (ALE-DESIGN §17).
var AleLinkTimeout = 3 * time.Minute

// AlePoll is how often a call looks at ALE's state while it links.
var AlePoll = 250 * time.Millisecond

// ErrNoAleAddress: a station with no name that is a callsign, so no ALE
// address to call it by.
var ErrNoAleAddress = errors.New("the station has no callsign to call it by ALE")

// AleAddressMax is the longest ALE address (ale_engine.h ALE_ADDRESS_MAX).
const AleAddressMax = 15

// aleWord is the length of an address word: ALE gives some addresses by
// their first word only (modem/ale_handoff.h ALE_ADDRESS_WORD).
const aleWord = 3

// Log is where the calls over ALE report, as they run after Call returns.
var Log = slog.Default()

// One call over ALE at a time, station-wide: the radio has one link.
var aleRun struct {
	sync.Mutex
	busy    bool
	cancel  context.CancelFunc
	nextID  int64
	pending []Transfer
	recent  []Transfer
}

// Transfer records local UUCP or NNCP execution over a particular ALE
// call. Only a separate recipient receipt can confirm message delivery.
type Transfer struct {
	ID        string    `json:"id"`
	Station   string    `json:"station"`
	Transport Kind      `json:"transport"`
	Phase     string    `json:"phase"`
	CallID    string    `json:"call_id,omitempty"`
	UpdatedAt time.Time `json:"updated_at"`
}

const transferHistory = 32

// Transfers returns current work in call order, then recent results newest first.
func Transfers() []Transfer {
	aleRun.Lock()
	defer aleRun.Unlock()
	out := append([]Transfer{}, aleRun.pending...)
	return append(out, aleRun.recent...)
}

// The single station worker owns the first pending transfer.
func progress(phase string, id uint64, finished bool) {
	aleRun.Lock()
	defer aleRun.Unlock()
	t := &aleRun.pending[0]
	t.Phase, t.UpdatedAt = phase, time.Now().UTC()
	if id != 0 {
		t.CallID = strconv.FormatUint(id, 10)
	}
	if finished {
		aleRun.recent = append([]Transfer{*t}, aleRun.recent...)
		if len(aleRun.recent) > transferHistory {
			aleRun.recent = aleRun.recent[:transferHistory]
		}
		aleRun.pending = aleRun.pending[1:]
	}
}

func aleCalling() bool {
	aleRun.Lock()
	defer aleRun.Unlock()
	return aleRun.busy
}

func aleStop() {
	aleRun.Lock()
	defer aleRun.Unlock()
	if aleRun.cancel != nil {
		aleRun.cancel()
	}
}

// AleAddress is the ALE address a station is called by: its base callsign
// (hf-channel-access §5), the first of its names that is one (UUCP names a
// station by its callsign), upper case and without an SSID ("-2").
func AleAddress(st Station) string {
	for _, n := range append([]string{st.Name}, st.Aliases...) {
		base, _, _ := strings.Cut(strings.ToUpper(n), "-")
		if isCallsign(base) {
			return base
		}
	}
	return ""
}

// isCallsign: an ALE address (A-Z 0-9) with a letter and a digit, as every
// callsign has; a name such as "mercedes" is not one.
func isCallsign(s string) bool {
	if s == "" || len(s) > AleAddressMax {
		return false
	}
	letter, digit := false, false
	for _, c := range s {
		switch {
		case c >= 'A' && c <= 'Z':
			letter = true
		case c >= '0' && c <= '9':
			digit = true
		default:
			return false
		}
	}
	return letter && digit
}

// aleSame: the address ALE reports is the one called (or its first word).
func aleSame(a, b string) bool {
	if a == b {
		return true
	}
	if len(a) > len(b) {
		a, b = b, a
	}
	return len(a) == aleWord && strings.HasPrefix(b, a)
}

func (l *Layer) aleOwnsRadio() bool {
	if l.ale == nil {
		return false
	}
	st := l.ale.AleState()
	return st.Running && (st.Mode == "listen" || st.Mode == "scan")
}

// aleTarget is one station to call over ALE.
type aleTarget struct {
	kind  Kind
	addr  string // its name on the transport
	ale   string // its ALE address
	bytes int64  // queued for it (^Q:n)
}

// callOverAle: Call while ALE owns the radio. Calls over TCP go straight
// out; the ones over the air run one after another on ALE links, after
// Call returns.
func (l *Layer) callOverAle(dest string, via Kind) ([]Kind, []string, error) {
	var targets []aleTarget
	called := []Kind{}
	if dest != "" {
		k, st, addr, err := l.routeVia(dest, via)
		if err != nil {
			return nil, nil, err
		}
		b := l.backend(k)
		if !b.overAir(addr) {
			return []Kind{k}, nil, l.start(b, addr)
		}
		a := AleAddress(st)
		if a == "" {
			return nil, nil, ErrNoAleAddress
		}
		targets = append(targets, aleTarget{k, addr, a, l.queuedFor(st, addr)})
		called = append(called, k)
	} else {
		var err error
		if targets, called, err = l.queuedTargets(via); err != nil {
			return called, nil, err
		}
	}
	if len(targets) == 0 {
		return called, nil, nil
	}
	ctx, cancel := context.WithCancel(context.Background())
	aleRun.Lock()
	if aleRun.busy {
		aleRun.Unlock()
		cancel()
		return nil, nil, ErrBusy
	}
	ids := make([]string, len(targets))
	now := time.Now().UTC()
	aleRun.pending = make([]Transfer, len(targets))
	for i, t := range targets {
		aleRun.nextID = max(aleRun.nextID+1, now.UnixMilli())
		ids[i] = strconv.FormatInt(aleRun.nextID, 10)
		aleRun.pending[i] = Transfer{ID: ids[i], Station: t.addr, Transport: t.kind, Phase: "queued", UpdatedAt: now}
	}
	aleRun.busy, aleRun.cancel = true, cancel
	aleRun.Unlock()
	go func() {
		defer func() {
			aleRun.Lock()
			aleRun.busy, aleRun.cancel = false, nil
			aleRun.Unlock()
			cancel()
		}()
		for i, t := range targets {
			if ctx.Err() != nil {
				progress("cancelled", 0, true)
				continue
			}
			phase, id := l.callOne(ctx, t)
			if ctx.Err() != nil && phase != "completed" {
				phase = "cancelled"
			}
			progress(phase, id, true)
			// ALE can spend several seconds waiting for the ARQ tail.
			// Never launch the next target on the preceding link.
			if i+1 < len(targets) && id != 0 && !l.waitReleased(ctx, id) {
				cancel()
			}
		}
	}()
	return called, ids, nil
}

// queuedTargets: every station with work queued, over via ("": any): the
// ones over TCP are called now, the others returned to call over ALE.
func (l *Layer) queuedTargets(via Kind) ([]aleTarget, []Kind, error) {
	jobs, err := l.Queue(context.Background())
	if err != nil {
		return nil, nil, err
	}
	all := l.Stations()
	var targets []aleTarget
	called := []Kind{}
	seen := map[string]bool{}
	index := map[string]int{} // a target's place in targets
	for _, j := range jobs {
		key := string(j.Transport) + " " + j.Station
		if via != "" && via != j.Transport {
			continue
		}
		if i, ok := index[key]; ok {
			targets[i].bytes += j.Bytes // another job for a station already listed
			continue
		}
		if seen[key] {
			continue
		}
		seen[key] = true
		b := l.backend(j.Transport)
		if b == nil {
			continue
		}
		if !containsKind(called, j.Transport) {
			called = append(called, j.Transport)
		}
		if !b.overAir(j.Station) {
			if err := l.start(b, j.Station); err != nil {
				Log.Error("call not started", "station", j.Station, "error", err)
			}
			continue
		}
		a := ""
		for _, st := range all {
			if st.Addr[j.Transport] == j.Station {
				a = AleAddress(st)
				break
			}
		}
		if a == "" {
			Log.Error("not called: no callsign to call it by ALE", "station", j.Station)
			continue
		}
		index[key] = len(targets)
		targets = append(targets, aleTarget{j.Transport, j.Station, a, j.Bytes})
	}
	return targets, called, nil
}

// queuedFor is the bytes queued for st (0 when the queue cannot be read).
func (l *Layer) queuedFor(st Station, addr string) int64 {
	jobs, err := l.Queue(context.Background())
	if err != nil {
		return 0
	}
	var n int64
	for _, j := range jobs {
		if j.Station == st.Name || j.Station == addr {
			n += j.Bytes
		}
	}
	return n
}

// amd is the AMD a call to t carries: data, how much is queued, and an
// emergency's mark.
func (l *Layer) amd(t aleTarget) string {
	words := []string{AleDataToken}
	if q := queueToken(t.bytes); q != "" {
		words = append(words, q)
	}
	if l.sos {
		words = append(words, AleSOSToken)
	}
	return strings.Join(words, " ")
}

func (l *Layer) waitReleased(ctx context.Context, id uint64) bool {
	ctx, cancel := context.WithTimeout(ctx, AleLinkTimeout)
	defer cancel()
	tick := time.NewTicker(AlePoll)
	defer tick.Stop()
	for {
		st := l.ale.AleState()
		if st.Call.ID != id || st.State == "SCANNING" || st.State == "IDLE" {
			return st.Running && (st.Mode == "listen" || st.Mode == "scan") && (st.State == "SCANNING" || st.State == "IDLE")
		}
		select {
		case <-ctx.Done():
			return false
		case <-tick.C:
		}
	}
}

// callOne links with t by ALE, runs its call on the link, and ends the
// link.
func (l *Layer) callOne(ctx context.Context, t aleTarget) (string, uint64) {
	progress("calling", 0, false)
	id, err := l.ale.AleCall(t.ale, l.amd(t), "", "")
	if err == nil {
		progress("calling", id, false)
		err = l.aleLink(ctx, t.ale, id)
	}
	if err != nil {
		Log.Error("ALE call failed: not called", "station", t.addr, "ale", t.ale, "error", err)
		return "link_failed", id
	}
	progress("transferring", id, false)
	Log.Info("ALE link up: calling", "station", t.addr, "ale", t.ale, "transport", t.kind)
	name, args := l.backend(t.kind).callCmd(t.addr)
	start := time.Now()
	// Mercury can release ARQ while the transport is still closing its
	// files. Keep the process until it exits or this particular link goes.
	runCtx, cancel := context.WithCancel(ctx)
	done := make(chan struct{})
	go func() {
		defer close(done)
		tick := time.NewTicker(AlePoll)
		defer tick.Stop()
		for {
			select {
			case <-runCtx.Done():
				return
			case <-tick.C:
				if !sameDataLink(l.ale.AleState(), id, t.ale) {
					cancel()
					return
				}
			}
		}
	}()
	err = l.run.Call(runCtx, name, args...)
	// A successful exit can race the last poll observing a released link.
	interrupted := err != nil && runCtx.Err() != nil
	cancel()
	<-done
	Log.Info("call over ALE ended", "station", t.addr, "seconds", int(time.Since(start).Seconds()),
		"error", err)
	// a data link ends once its channel is quiet (radiod's ale_link.c); one
	// the station called already ended needs nothing
	if st := l.ale.AleState(); !st.Ending && sameDataLink(st, id, t.ale) {
		if err := l.ale.AleTerminate(id); err != nil {
			Log.Error("could not end the ALE link", "ale", t.ale, "error", err)
		}
	}
	if interrupted {
		return "interrupted", id
	}
	if err != nil {
		return "failed", id
	}
	return "completed", id
}

func sameDataLink(st rad.AleState, id uint64, addr string) bool {
	return id != 0 && st.Call.ID == id && st.State == "LINKED" && st.Handoff == "data" && aleSame(st.Peer, addr)
}

// aleLink waits for the data handoff, which can follow LINKED by an over.
func (l *Layer) aleLink(ctx context.Context, addr string, id uint64) error {
	if id == 0 {
		return errors.New("missing ALE call id")
	}
	ctx, cancel := context.WithTimeout(ctx, AleLinkTimeout)
	defer cancel()
	tick := time.NewTicker(AlePoll)
	defer tick.Stop()
	for {
		select {
		case <-ctx.Done():
			if err := l.ale.AleTerminate(id); err != nil {
				Log.Warn("could not cancel pending ALE call", "ale", addr, "call_id", id, "error", err)
			}
			return ctx.Err()
		case <-tick.C:
		}
		st := l.ale.AleState()
		if st.Call.ID != id || st.Ending || st.State == "OFF" || st.State == "ERROR" || st.State == "SCANNING" || st.State == "IDLE" {
			return errors.New("ALE call ended or replaced")
		}
		if sameDataLink(st, id, addr) {
			return nil
		}
		if st.State == "LINKED" && (!aleSame(st.Peer, addr) || st.Handoff == "voice") {
			return errors.New("unexpected ALE peer or service")
		}
	}
}
