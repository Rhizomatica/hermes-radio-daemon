// Package ale serves ALE, 2G and 4G (WALE) (api-rest.yaml tag ale; hermes.v1
// ale.*): its state, its events, and the operator's actions (listening,
// scanning, calls, accept, reject, terminate, sounding). radiod's
// modem/ale_link.c does the work; this package validates and answers.
package ale

import (
	"context"
	"encoding/json/jsontext"
	"errors"
	"math"
	"net/http"
	"regexp"
	"strconv"
	"strings"
	"time"

	rad "github.com/Rhizomatica/hermes-radio-daemon/api/cgo/radio"
	"github.com/Rhizomatica/hermes-radio-daemon/api/internal/api"
	"github.com/Rhizomatica/hermes-radio-daemon/api/spec"
)

// eventsMax is radiod's ring (ALE_LINK_EVENTS_MAX): as much as one read gives.
const eventsMax = 256

// addressRe is an ALE address: 1-15 of the basic set (A.5.2.4.2).
var addressRe = regexp.MustCompile(`^[A-Z0-9@?]{1,15}$`)

// amdMax is AMD's length (A.5.7.2): at most 90 characters of the expanded set.
const amdMax = 90

// State is AleState (api-rest.yaml).
type State struct {
	Call           *Call    `json:"call"`
	VoiceReady     bool     `json:"voice_ready"`
	ARQActive      bool     `json:"arq_active"`
	RadeSync       bool     `json:"rade_sync"`
	RadeSNRdB      *float32 `json:"rade_snr_db"`
	Running        bool     `json:"running"`
	Mode           string   `json:"mode"`
	State          string   `json:"state"`
	Self           string   `json:"self"`
	Peer           *string  `json:"peer"`
	FrequencyHz    uint32   `json:"frequency_hz"`
	Sideband       string   `json:"sideband"`
	Transmitting   bool     `json:"transmitting"`
	LinkSeconds    uint32   `json:"link_seconds"`
	Votes          int      `json:"votes"`
	Channels       int      `json:"channels"`
	Owner          string   `json:"owner"`
	Handoff        string   `json:"handoff"`
	ChannelHeardAt *string  `json:"channel_heard_at"`
	AutoRespond    bool     `json:"auto_respond"`
	SamplesDropped uint64   `json:"samples_dropped"`
	Generation     string   `json:"generation"`
	CallsGen       string   `json:"calls_generation"`
	CallWaiting    bool     `json:"call_waiting"`
}

// Event is AleEvent (api-rest.yaml).
type Event struct {
	CallID      *string `json:"call_id"`
	ID          uint64  `json:"id"`
	At          string  `json:"at"`
	Kind        string  `json:"kind"`
	Peer        *string `json:"peer"`
	Text        *string `json:"text"`
	FrequencyHz *uint32 `json:"frequency_hz"`
	Receiver    *string `json:"receiver"`
	Combined    *int    `json:"combined"`
	Preamble    *string `json:"preamble"`
	Unanimous   *int    `json:"unanimous"`
	Generation  string  `json:"generation"`
}

func str(s string) *string {
	if s == "" {
		return nil
	}
	return &s
}

// Call stays the same across channel attempts. Phase describes the
// application workflow, while State.State retains the engine detail.
type Call struct {
	ID          string     `json:"id"`
	Phase       string     `json:"phase"`
	Direction   string     `json:"direction"`
	Peer        string     `json:"peer"`
	Generation  string     `json:"generation"`
	FrequencyHz uint32     `json:"frequency_hz"`
	Service     string     `json:"service"`
	VoiceMode   *string    `json:"voice_mode"`
	StartedAt   string     `json:"started_at"`
	LinkedAt    *string    `json:"linked_at"`
	EndedAt     *string    `json:"ended_at"`
	Reason      *string    `json:"reason"`
	Wale        *WaleSetup `json:"wale,omitempty"`
}

// WaleSetup describes the handshake. The two SNRs are measured at
// different receivers and remain snapshots through a voice or data call.
type WaleSetup struct {
	Waveform  string   `json:"waveform"`
	Attempt   uint8    `json:"attempt,omitzero"`
	Channels  uint8    `json:"channels,omitzero"`
	RXSNRDB   *float32 `json:"rx_snr_db"`
	PeerSNRDB *int     `json:"peer_snr_db"`
}

func callOf(c rad.AleSession) *Call {
	if c.ID == 0 {
		return nil
	}
	stamp := func(ms int64) string { return time.UnixMilli(ms).UTC().Format(time.RFC3339Nano) }
	out := &Call{ID: strconv.FormatUint(c.ID, 10), Direction: "outgoing", Phase: "calling", Peer: c.Peer,
		Generation: c.Generation, FrequencyHz: c.FrequencyHz, Service: c.Service, VoiceMode: str(c.VoiceMode), StartedAt: stamp(c.StartedMs)}
	if c.Incoming {
		out.Direction = "incoming"
		out.Phase = "answering"
	}
	if c.Generation == "4g" && c.WaleWaveform != "" {
		w := &WaleSetup{Waveform: c.WaleWaveform}
		if !c.Incoming {
			w.Attempt, w.Channels = c.WaleAttempt, c.WaleChannels
			if c.WalePeerValid {
				w.PeerSNRDB = &c.WalePeerDB
			}
		}
		if c.WaleRXValid && !math.IsNaN(float64(c.WaleRXDB)) && !math.IsInf(float64(c.WaleRXDB), 0) {
			w.RXSNRDB = &c.WaleRXDB
		}
		out.Wale = w
	}
	if c.LinkedMs != 0 {
		out.LinkedAt = str(stamp(c.LinkedMs))
		out.Phase = "linked"
	}
	if c.EndedMs != 0 {
		out.EndedAt = str(stamp(c.EndedMs))
		out.Phase = "ended"
		out.Reason = str(c.Reason)
	}
	return out
}

func stateOf(s rad.AleState) State {
	out := State{
		Running: s.Running, Mode: s.Mode, State: s.State, Self: s.Self, Peer: str(s.Peer),
		FrequencyHz: s.FrequencyHz, Sideband: "LSB", Transmitting: s.Transmitting,
		LinkSeconds: s.LinkSeconds, Votes: s.Votes, Channels: s.Channels, Owner: s.Owner, Handoff: s.Handoff,
		AutoRespond: s.AutoRespond, SamplesDropped: s.SamplesDropped,
		Generation: s.Generation, CallsGen: s.CallsGeneration,
		CallWaiting: s.CallWaiting,
		Call:        callOf(s.Call), VoiceReady: s.VoiceReady, ARQActive: s.ARQActive, RadeSync: s.RadeSync,
	}
	if out.Call != nil {
		switch {
		case s.Ending:
			out.Call.Phase = "ending"
		case s.CallWaiting:
			out.Call.Phase = "ringing"
		case s.VoiceReady || s.ARQActive:
			out.Call.Phase = "active"
		}
	}
	if s.RadeSync && !math.IsNaN(float64(s.RadeSNRdB)) && !math.IsInf(float64(s.RadeSNRdB), 0) {
		out.RadeSNRdB = &s.RadeSNRdB
	}
	if out.Generation == "" {
		out.Generation = "2g"
	}
	if out.CallsGen == "" {
		out.CallsGen = "2g"
	}
	if s.USB {
		out.Sideband = "USB"
	}
	if out.Mode == "" {
		out.Mode = "monitor"
	}
	if out.Owner == "" {
		out.Owner = "none"
	}
	if out.Handoff == "" {
		out.Handoff = "none"
	}
	if !s.ChannelHeard.IsZero() {
		at := s.ChannelHeard.UTC().Format(time.RFC3339Nano)
		out.ChannelHeardAt = &at
	}
	if out.State == "" {
		out.State = "OFF"
	}
	return out
}

func eventOf(e rad.AleEvent) Event {
	out := Event{
		ID:         e.Seq,
		At:         time.UnixMilli(e.TimeMs).UTC().Format(time.RFC3339Nano),
		Kind:       e.Kind,
		Peer:       str(e.Peer),
		Text:       str(e.Text),
		Generation: e.Generation,
	}
	if out.Generation == "" {
		out.Generation = "2g"
	}
	if e.CallID != 0 {
		out.CallID = str(strconv.FormatUint(e.CallID, 10))
	}
	if e.FrequencyHz != 0 {
		hz := e.FrequencyHz
		out.FrequencyHz = &hz
	}
	if e.Kind == "word" {
		recv, un := "stock", e.Unanimous
		if e.Combined > 0 {
			recv = "combining"
			k := e.Combined
			out.Combined = &k
		}
		out.Receiver, out.Unanimous, out.Preamble = &recv, &un, str(e.Preamble)
	}
	if e.Kind == "sounding" {
		un := e.Unanimous
		out.Unanimous = &un
	}
	return out
}

// Register adds ALE's operations, commands and topics.
func Register(rt *api.Router) {
	h := handlers{rt.Radio()}
	rt.Op("getAleState", h.getState)
	rt.Op("getAleEvents", h.getEvents)
	rt.Op("getAleCalls", h.getCalls)
	rt.Op("startAle", h.rest(h.start))
	rt.Op("stopAle", h.rest(func(jsontext.Value) error { return h.r.AleStop() }))
	rt.Op("callAle", h.rest(h.call))
	rt.Op("exchangeAleLQA", h.rest(h.exchange))
	rt.Op("acceptAle", h.rest(guarded(h.r.AleAccept)))
	rt.Op("rejectAle", h.rest(guarded(h.r.AleReject)))
	rt.Op("terminateAle", h.rest(guarded(h.r.AleTerminate)))
	rt.Op("soundAle", h.rest(h.sound))

	rt.Command("ale.rank", spec.RoleReadonly, h.rank)
	rt.Command("ale.start", spec.RoleOperator, h.cmd(h.start))
	rt.Command("ale.stop", spec.RoleOperator, h.cmd(func(jsontext.Value) error { return h.r.AleStop() }))
	rt.Command("ale.call", spec.RoleOperator, h.cmd(h.call))
	rt.Command("ale.lqa_exchange", spec.RoleOperator, h.cmd(h.exchange))
	rt.Command("ale.accept", spec.RoleOperator, h.cmd(guarded(h.r.AleAccept)))
	rt.Command("ale.reject", spec.RoleOperator, h.cmd(guarded(h.r.AleReject)))
	rt.Command("ale.terminate", spec.RoleOperator, h.cmd(guarded(h.r.AleTerminate)))
	rt.Command("ale.sound", spec.RoleOperator, h.cmd(h.sound))

	rt.Topic("ale.state", spec.RoleReadonly, h.topicState)
	rt.Stream("ale.events", spec.RoleReadonly, h.stream)
}

type handlers struct{ r rad.Radio }

// errNotRunning: radiod has no ALE (not built in, or ale:enable_ale off).
var errNotRunning = errors.New("ALE is not running in this daemon")

// fieldError is a request field that failed validation.
type fieldError struct{ field, msg string }

func (e fieldError) Error() string { return e.field + ": " + e.msg }

// ── one validator for each REST body and its command ──

// A missing ID preserves existing operator clients. Reject empty, null,
// zero and malformed IDs so a failed guard cannot become unconditional.
func guarded(action func(uint64) error) func(jsontext.Value) error {
	return func(args jsontext.Value) error {
		var a struct {
			ID jsontext.Value `json:"call_id"`
		}
		if err := decode(args, &a); err != nil {
			return err
		}
		if args.Kind() == 'n' {
			return fieldError{"call_id", "expected an object"}
		}
		if len(a.ID) == 0 {
			return action(0)
		}
		var id string
		if err := api.DecodeArgs(a.ID, &id); err == nil {
			n, err := strconv.ParseUint(id, 10, 64)
			if err == nil && n > 0 && strconv.FormatUint(n, 10) == id {
				return action(n)
			}
		}
		return fieldError{"call_id", "expected the current call ID"}
	}
}

// rank asks the worker for a snapshot without reserving the radio. An
// unmapped address still gets the local channel list for operator setup.
func (h handlers) rank(_ context.Context, _ *api.Conn, args jsontext.Value) (any, *api.CmdError) {
	var a struct {
		To       string  `json:"to"`
		Waveform *string `json:"waveform"`
	}
	if err := api.DecodeArgs(args, &a); err != nil {
		return nil, err
	}
	if a.To == "" {
		return nil, api.Errf(api.CodeMissingArg, "to")
	}
	if !addressRe.MatchString(a.To) {
		return nil, api.Errf(api.CodeOutOfRange, "invalid ALE address")
	}
	wf, err := h.waveformOf(a.Waveform, "4g")
	if err != nil {
		return nil, api.Errf(api.CodeOutOfRange, "%v", err)
	}
	plan, err := h.r.AleRank(a.To, wf)
	if errors.Is(err, rad.ErrNotSupported) {
		return nil, api.Errf(api.CodeNotSupported, "start ALE listen or scan to preview channels")
	}
	if errors.Is(err, rad.ErrBusy) {
		return nil, api.Errf(api.CodeBusy, "ALE worker busy")
	}
	if err != nil {
		return nil, api.Errf(api.CodeInternal, "%v", err)
	}
	type channel struct {
		Waveform   string     `json:"waveform"`
		Hz         uint32     `json:"frequency_hz"`
		Sideband   string     `json:"sideband"`
		Quality    string     `json:"quality"`
		RX         *float32   `json:"rx_snr_db"`
		Peer       *float32   `json:"peer_snr_db"`
		RXAt       *time.Time `json:"rx_at"`
		PeerAt     *time.Time `json:"peer_at"`
		Missed     *time.Time `json:"unanswered_at"`
		Noise      *float32   `json:"noise_db"`
		NoiseUnit  *string    `json:"noise_unit"`
		NoiseAt    *time.Time `json:"noise_at"`
		ObservedAt *time.Time `json:"observed_at"`
		Dwells     uint8      `json:"dwells"`
		Occupancy  *uint8     `json:"occupancy_pct"`
	}
	stamp := func(ms int64) *time.Time {
		if ms == 0 {
			return nil
		}
		t := time.UnixMilli(ms).UTC()
		return &t
	}
	rows := make([]channel, 0, len(plan.Channels))
	for _, q := range plan.Channels {
		r := channel{Hz: q.Hz, Sideband: "LSB", Quality: q.Quality, RXAt: stamp(q.RXMs), PeerAt: stamp(q.PeerMs), Missed: stamp(q.MissedMs)}
		r.Waveform = q.Waveform
		if q.USB {
			r.Sideband = "USB"
		}
		if q.RXMs != 0 {
			r.RX = &q.RXDB
		}
		if q.PeerMs != 0 {
			r.Peer = &q.PeerDB
		}
		if q.NoiseMS != 0 {
			r.Noise, r.NoiseAt = &q.NoiseDB, stamp(q.NoiseMS)
			unit := "dB_S9"
			if q.NoiseDBFS {
				unit = "dBFS"
			}
			r.NoiseUnit = &unit
		}
		if q.Dwells != 0 {
			r.Dwells, r.Occupancy, r.ObservedAt = q.Dwells, &q.OccupancyPct, stamp(q.ObservedMS)
		}
		rows = append(rows, r)
	}
	return map[string]any{"to": a.To, "mapped": plan.Mapped, "waveform": plan.Waveform, "channels": rows}, nil
}

func (h handlers) start(args jsontext.Value) error {
	var a struct {
		Mode *string `json:"mode"`
	}
	if err := decode(args, &a); err != nil {
		return err
	}
	if a.Mode == nil {
		return fieldError{"mode", "required"}
	}
	if *a.Mode != "listen" && *a.Mode != "scan" {
		return fieldError{"mode", "listen or scan"}
	}
	return h.r.AleStart(*a.Mode)
}

func (h handlers) exchange(args jsontext.Value) error {
	var a struct {
		To       string         `json:"to"`
		Waveform *string        `json:"waveform"`
		Channels jsontext.Value `json:"channels"`
	}
	if err := decode(args, &a); err != nil {
		return err
	}
	if a.To == "" {
		return fieldError{"to", "required"}
	}
	if !addressRe.MatchString(a.To) {
		return fieldError{"to", "invalid ALE address"}
	}
	wf, err := h.waveformOf(a.Waveform, "4g")
	if err != nil {
		return err
	}
	var selected []uint32
	// Only omission means all. Null and empty lists must never widen a TX request.
	if len(a.Channels) > 0 {
		if api.DecodeArgs(a.Channels, &selected) != nil || len(selected) == 0 || len(selected) > 64 {
			return fieldError{"channels", "expected 1 to 64 frequencies in Hz"}
		}
		seen := map[uint32]bool{}
		for _, hz := range selected {
			if hz == 0 || seen[hz] {
				return fieldError{"channels", "expected unique positive frequencies in Hz"}
			}
			seen[hz] = true
		}
	}
	id, err := h.r.AleLQA(a.To, wf, selected)
	if err == nil && h.r.AleState().Call.ID != id {
		return rad.ErrBusy
	}
	return err
}

func (h handlers) call(args jsontext.Value) error {
	var a struct {
		To         *string `json:"to"`
		Amd        *string `json:"amd"`
		Handoff    *string `json:"handoff"`
		VoiceMode  *string `json:"voice_mode"`
		Generation *string `json:"generation"`
		Waveform   *string `json:"waveform"`
	}
	if err := decode(args, &a); err != nil {
		return err
	}
	if a.To == nil {
		return fieldError{"to", "required"}
	}
	if !addressRe.MatchString(*a.To) {
		return fieldError{"to", "an ALE address: 1 to 15 of A-Z 0-9 @ ?"}
	}
	amd := ""
	if a.Amd != nil {
		amd = *a.Amd
	}
	// What the link is for travels as a token at the front of the AMD
	// (modem/ale_handoff.h): the station called reads it.
	token, err := handoffToken(a.Handoff, a.VoiceMode)
	if err != nil {
		return err
	}
	if token != "" {
		for _, word := range strings.Fields(amd) {
			if word == "^D" || strings.HasPrefix(word, "^V:") {
				return fieldError{"amd", "handoff already specified"}
			}
		}
		amd = strings.TrimSpace(token + " " + amd)
	}
	if amd != "" {
		if len(amd) > amdMax {
			return fieldError{"amd", "at most 90 characters"}
		}
		for i := 0; i < len(amd); i++ {
			if amd[i] < 0x20 || amd[i] > 0x5f {
				return fieldError{"amd", "characters 0x20 (space) to 0x5F (underscore) only: no lower case"}
			}
		}
	}
	gen, err := generationOf(a.Generation, true)
	if err != nil {
		return err
	}
	wf, err := h.waveformOf(a.Waveform, gen)
	if err != nil {
		return err
	}
	id, err := h.r.AleCall(*a.To, amd, gen, wf)
	if err == nil && h.r.AleState().Call.ID != id {
		return rad.ErrBusy
	}
	return err
}

// Only a call has a target for automatic generation selection.
func generationOf(g *string, allowAuto bool) (string, error) {
	if g == nil {
		return "", nil
	}
	if allowAuto && *g == "auto" {
		return *g, nil
	}
	if *g != "2g" && *g != "4g" {
		if allowAuto {
			return "", fieldError{"generation", "2g, 4g or auto"}
		}
		return "", fieldError{"generation", "2g or 4g"}
	}
	return *g, nil
}

// waveformOf is a 4G call's or sounding's waveform: "deep", "fast", "auto" or ""
// (none given) for the station's ale:wale_waveform. Only a 4G one has one:
// gen's, or without it ale:generation's.
func (h handlers) waveformOf(w *string, gen string) (string, error) {
	if w == nil {
		return "", nil
	}
	if *w != "deep" && *w != "fast" && *w != "auto" {
		return "", fieldError{"waveform", "deep, fast or auto"}
	}
	if gen == "" {
		gen = h.r.AleState().CallsGeneration
	}
	if gen != "4g" {
		return "", fieldError{"waveform", "4G only: with generation 4g, or ale:generation 4g"}
	}
	return *w, nil
}

// sound: TIS by default, TWAS ("here, but not taking calls") on request.
func (h handlers) sound(args jsontext.Value) error {
	var a struct {
		Twas       bool    `json:"twas"`
		Generation *string `json:"generation"`
		Waveform   *string `json:"waveform"`
	}
	if err := decode(args, &a); err != nil {
		return err
	}
	gen, err := generationOf(a.Generation, false)
	if err != nil {
		return err
	}
	wf, err := h.waveformOf(a.Waveform, gen)
	if err != nil {
		return err
	}
	return h.r.AleSound(a.Twas, gen, wf)
}

// The tokens a call's AMD carries for its hand-off (modem/ale_handoff.h).
const (
	tokenData      = "^D"
	tokenVoiceSSB  = "^V:SSB"
	tokenVoiceRADE = "^V:RADE"
)

// handoffToken is the token for a call's handoff and voice_mode ("" for
// neither).
func handoffToken(handoff, voiceMode *string) (string, error) {
	if voiceMode != nil && (handoff == nil || *handoff != "voice") {
		return "", fieldError{"voice_mode", "only with handoff voice"}
	}
	if handoff == nil {
		return "", nil
	}
	switch *handoff {
	case "data":
		return tokenData, nil
	case "voice":
		if voiceMode == nil || *voiceMode == "ssb" {
			return tokenVoiceSSB, nil
		}
		if *voiceMode == "rade" {
			return tokenVoiceRADE, nil
		}
		return "", fieldError{"voice_mode", "ssb or rade"}
	}
	return "", fieldError{"handoff", "data or voice"}
}

// errDecode wraps a body that is not the arguments' shape.
type errDecode struct{ cerr *api.CmdError }

func (e errDecode) Error() string { return e.cerr.Message }

func decode(args jsontext.Value, dst any) error {
	if len(args) == 0 {
		args = jsontext.Value("{}")
	}
	if cerr := api.DecodeArgs(args, dst); cerr != nil {
		return errDecode{cerr}
	}
	return nil
}

// ── REST ──

func (h handlers) getState(w http.ResponseWriter, r *http.Request) {
	api.JSON(w, http.StatusOK, stateOf(h.r.AleState()))
}

func (h handlers) getCalls(w http.ResponseWriter, r *http.Request) {
	calls := []*Call{}
	for _, c := range h.r.AleHistory() {
		calls = append(calls, callOf(c))
	}
	api.JSON(w, http.StatusOK, map[string]any{"data": calls})
}

func (h handlers) getEvents(w http.ResponseWriter, r *http.Request) {
	limit, ok := api.Limit(w, r)
	if !ok {
		return
	}
	after, ok := api.DecodeCursor(w, r) // oldest first: events with id > cursor
	if !ok {
		return
	}
	page := api.Page[Event]{Data: []Event{}}
	evs, _, err := h.r.AleEvents(after, eventsMax)
	if err != nil && !errors.Is(err, rad.ErrNotSupported) {
		api.Problem(w, r, http.StatusInternalServerError, "internal", err.Error(), nil)
		return
	}
	for _, e := range evs {
		if len(page.Data) == limit {
			page.NextCursor = api.EncodeCursor(page.Data[len(page.Data)-1].ID)
			break
		}
		page.Data = append(page.Data, eventOf(e))
	}
	api.JSON(w, http.StatusOK, page)
}

// rest runs an action with the request's JSON body (if any) and answers
// with ALE's state, or the problem.
func (h handlers) rest(do func(jsontext.Value) error) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		var body jsontext.Value
		if r.ContentLength != 0 && !api.Decode(w, r, &body) {
			return
		}
		err := do(body)
		var fe fieldError
		var de errDecode
		switch {
		case err == nil:
			api.JSON(w, http.StatusOK, stateOf(h.r.AleState()))
		case errors.As(err, &fe):
			f := api.Fields{}
			f.Add(fe.field, fe.msg)
			api.Invalid(w, r, f)
		case errors.As(err, &de):
			api.Problem(w, r, http.StatusUnprocessableEntity, "invalid", de.Error(), nil)
		case errors.Is(err, rad.ErrBusy):
			api.Problem(w, r, http.StatusConflict, "busy", "ALE's state does not allow it now", nil)
		case errors.Is(err, rad.ErrInvalid):
			api.Problem(w, r, http.StatusUnprocessableEntity, "invalid",
				"no ale:self_address, no channels to scan, or a value ALE does not take", nil)
		case errors.Is(err, rad.ErrNotSupported):
			api.Problem(w, r, http.StatusServiceUnavailable, "not_running", errNotRunning.Error(), nil)
		default:
			api.Problem(w, r, http.StatusInternalServerError, "internal", err.Error(), nil)
		}
	}
}

// ── hermes.v1 ──

func (h handlers) cmd(do func(jsontext.Value) error) api.CommandFunc {
	return func(_ context.Context, _ *api.Conn, args jsontext.Value) (any, *api.CmdError) {
		err := do(args)
		var fe fieldError
		var de errDecode
		switch {
		case err == nil:
			return stateOf(h.r.AleState()), nil
		case errors.As(err, &de):
			return nil, de.cerr
		case errors.As(err, &fe):
			if fe.msg == "required" {
				return nil, api.Errf(api.CodeMissingArg, "%s", fe.field)
			}
			return nil, api.Errf(api.CodeOutOfRange, "%s", fe.Error())
		case errors.Is(err, rad.ErrBusy):
			return nil, api.Errf(api.CodeBusy, "ALE's state does not allow it now")
		case errors.Is(err, rad.ErrInvalid):
			return nil, api.Errf(api.CodeOutOfRange, "no ale:self_address, no channels to scan, or a value ALE does not take")
		case errors.Is(err, rad.ErrNotSupported):
			return nil, api.Errf(api.CodeNotSupported, "%v", errNotRunning)
		default:
			return nil, api.Errf(api.CodeInternal, "%v", err)
		}
	}
}

func (h handlers) topicState() (any, error) {
	st := h.r.AleState()
	if !st.Running {
		return nil, errNotRunning
	}
	return stateOf(st), nil
}

func (h handlers) stream(after uint64) ([]any, uint64, error) {
	evs, last, err := h.r.AleEvents(after, eventsMax)
	if err != nil {
		return nil, after, err
	}
	items := make([]any, 0, len(evs))
	next := after
	for _, e := range evs {
		items = append(items, eventOf(e))
		next = e.Seq
	}
	if len(evs) == 0 && last > after {
		next = last
	}
	return items, next, nil
}
