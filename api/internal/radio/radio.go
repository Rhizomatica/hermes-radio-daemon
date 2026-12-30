// Package radio serves the radio's REST operations (api-rest.yaml, tag
// radio) and hermes.v1 commands (radio.set, radio.select_profile,
// radio.reset_protection) through the radiod C API.
package radio

import (
	"context"
	"encoding/json/jsontext"
	"encoding/json/v2"
	"errors"
	"fmt"
	"net/http"
	"strconv"
	"strings"
	"sync"

	rad "github.com/Rhizomatica/hermes-radio-daemon/api/cgo/radio"
	"github.com/Rhizomatica/hermes-radio-daemon/api/internal/api"
	"github.com/Rhizomatica/hermes-radio-daemon/api/spec"
)

// Register adds the radio's operations, commands and topics.
func Register(rt *api.Router) {
	h := handlers{rt.Radio()}
	rt.Op("getRadioState", h.getState)
	rt.Op("listProfiles", h.listProfiles)
	rt.Op("getProfile", h.getProfile)
	rt.Op("updateProfile", h.updateProfile)
	rt.Op("selectProfile", h.selectProfile)
	rt.Op("resetProtection", h.resetProtection)
	rt.Op("startTxCalibration", h.startTxCalibration)
	rt.Op("stopTxCalibration", h.stopTxCalibration)
	rt.Op("getRadioSettings", h.getSettings)
	rt.Op("updateRadioSettings", h.updateSettings)

	rt.Command("radio.set", spec.RoleOperator, h.cmdSet)
	rt.Command("radio.select_profile", spec.RoleOperator, h.cmdSelect)
	rt.Command("radio.reset_protection", spec.RoleOperator, h.cmdResetProtection)
	registerPTT(rt)
	registerRTC(rt)
	registerRecording(rt)

	// The radio's spectrum: binary frames (kinds 3 and 4) that C sends to
	// each subscriber as the spectrum updates.
	rt.Binary("radio.spectrum.rx", spec.RoleReadonly, 3, h.spectrum(rad.SpectrumRX), nil)
	rt.Binary("radio.spectrum.tx", spec.RoleReadonly, 4, h.spectrum(rad.SpectrumTX), nil)

	// The same RadioState as getRadioState, pushed as it changes.
	rt.Topic("radio.state", spec.RoleReadonly, func() (any, error) { return stateOf(h.r.State()), nil }, "tx_meter")

	registerControls(rt)
}

type handlers struct{ r rad.Radio }

// spectrum subscribes a connection to spectrum s in C.
func (h handlers) spectrum(s rad.Spectrum) api.BinaryFunc {
	return func(conn int64, on bool) error { return h.r.SpectrumSubscribe(conn, s, on) }
}

// ── response schemas (api-rest.yaml components) ──

// State is RadioState.
type State struct {
	ActiveProfile  int      `json:"active_profile"`
	TX             bool     `json:"tx"`
	FrequencyHz    uint32   `json:"frequency_hz"`
	Mode           string   `json:"mode"`
	Power          int      `json:"power"`
	TXMeter        TXMeter  `json:"tx_meter"`
	SWR            *float64 `json:"swr"`
	FwdW           *float64 `json:"fwd_w"`
	RefW           *float64 `json:"ref_w"`
	SMeterDB       *float64 `json:"s_meter_db"`
	Protection     bool     `json:"protection"`
	TxTimeout      bool     `json:"tx_timeout"`
	DigitalVoice   bool     `json:"digital_voice"`
	NoiseReduction bool     `json:"noise_reduction"`
	Backend        string   `json:"backend"`
	RigModel       *string  `json:"rig_model"`
	ClockOffsetS   *float64 `json:"clock_offset_s"`
	TXPeak         *float64 `json:"tx_peak"`
	TXClipped      *int     `json:"tx_clipped"`
	TXCalibration  *TXCal   `json:"tx_calibration"`
}

// TXMeter is replaced as a whole in radio.state deltas, including nulls.
type TXMeter struct {
	Bridge   *BridgeReading `json:"bridge,omitempty"`
	TX       bool           `json:"tx"`
	TXValid  bool           `json:"tx_valid"`
	TXEpoch  uint64         `json:"tx_epoch"`
	Seq      uint32         `json:"seq"`
	AgeMs    *uint64        `json:"age_ms"`
	Fresh    bool           `json:"fresh"`
	Valid    bool           `json:"valid"`
	FwdValid bool           `json:"fwd_valid"`
	SWRValid bool           `json:"swr_valid"`
	FwdUnit  string         `json:"fwd_unit"`
	SWRUnit  string         `json:"swr_unit"`
	FwdW     *float64       `json:"fwd_w"`
	SWR      *float64       `json:"swr"`
}

// BridgeReading contains raw sBitx detector counts and estimated milliwatts.
// An invalid compensation suppresses the estimates, preserving the counts.
type BridgeReading struct {
	FwdRaw       uint16  `json:"fwd_raw"`
	RefRaw       uint16  `json:"ref_raw"`
	Compensation uint32  `json:"compensation"`
	FwdMW        *uint64 `json:"fwd_mw"`
	RefMW        *uint64 `json:"ref_mw"`
}

// TXCal is RadioState's tx_calibration.
type TXCal struct {
	Status  string  `json:"status"`
	Steps   int     `json:"steps"`
	Message *string `json:"message"`
}

// msPerS turns the binding's milliseconds into the API's seconds.
const msPerS = 1000

// Profile is RadioProfile. Station-wide values (step, SWR limit, BFO, the
// default profile) are RadioSettings (settings.go).
type Profile struct {
	Profile        int     `json:"profile"`
	FrequencyHz    uint32  `json:"frequency_hz"`
	Mode           string  `json:"mode"`
	Power          int     `json:"power"`
	Volume         int     `json:"volume"`
	FilterWidthHz  *uint32 `json:"filter_width_hz"`
	DigitalVoice   bool    `json:"digital_voice"`
	NoiseReduction bool    `json:"noise_reduction"`
}

func stateOf(s rad.State) State {
	out := State{
		ActiveProfile: s.ActiveProfile, TX: s.TX, FrequencyHz: s.FrequencyHz, Mode: s.Mode,
		Power: s.Power, Protection: s.Protection, TxTimeout: s.TxTimedOut,
		DigitalVoice: s.DigitalVoice, NoiseReduction: s.NoiseReduction, Backend: s.Backend,
	}
	m := s.Meter
	out.TXMeter = TXMeter{
		TX: s.TX, TXValid: m.TXValid, TXEpoch: m.Epoch, Seq: m.Seq, Fresh: m.Fresh,
		FwdValid: m.FwdValid, SWRValid: m.SWRValid, Valid: m.FwdValid && m.SWRValid,
		FwdUnit: "W", SWRUnit: "ratio",
	}
	if s.TX && m.TXValid && m.Fresh && m.BridgeValid {
		b := &BridgeReading{FwdRaw: m.FwdRaw, RefRaw: m.RefRaw, Compensation: m.Compensation}
		if m.Compensation != 0 {
			b.FwdMW, b.RefMW = &m.FwdMW, &m.RefMW
		}
		out.TXMeter.Bridge = b
	}
	if m.Timed {
		out.TXMeter.AgeMs = &m.AgeMs
	}
	if m.FwdValid {
		out.FwdW, out.TXMeter.FwdW = &m.FwdW, &m.FwdW
	}
	if m.SWRValid {
		out.SWR, out.TXMeter.SWR = &m.SWR, &m.SWR
	}
	if out.TXMeter.Valid {
		out.RefW = &m.RefW
	}
	if s.SMeterValid {
		out.SMeterDB = &s.SMeterDB
	}
	if s.ClockOffsetValid {
		c := float64(s.ClockOffsetMs) / msPerS
		out.ClockOffsetS = &c
	}
	if s.TXReportValid {
		out.TXPeak, out.TXClipped = &s.TXPeak, &s.TXClipped
	}
	if s.TXCalValid {
		out.TXCalibration = &TXCal{Status: s.TXCal, Steps: s.TXCalSteps}
		if s.TXCalMessage != "" {
			out.TXCalibration.Message = &s.TXCalMessage
		}
	}
	return out
}

func profileOf(p rad.Profile) Profile {
	out := Profile{
		Profile: p.Profile, FrequencyHz: p.FrequencyHz, Mode: p.Mode, Power: p.Power,
		Volume: p.Volume, DigitalVoice: p.DigitalVoice, NoiseReduction: p.NoiseReduction,
	}
	if p.FilterWidthHz != 0 {
		w := p.FilterWidthHz
		out.FilterWidthHz = &w
	}
	return out
}

// ── REST ──

func (h handlers) getState(w http.ResponseWriter, r *http.Request) {
	api.JSON(w, http.StatusOK, stateOf(h.r.State()))
}

func (h handlers) listProfiles(w http.ResponseWriter, r *http.Request) {
	out := api.Page[Profile]{Data: []Profile{}}
	for i := 0; i < h.r.ProfileCount(); i++ {
		if p, err := h.r.Profile(i); err == nil {
			out.Data = append(out.Data, profileOf(p))
		}
	}
	api.JSON(w, http.StatusOK, out)
}

// profileParam reads {profile}; false after answering 404.
func (h handlers) profileParam(w http.ResponseWriter, r *http.Request) (int, bool) {
	n, err := strconv.Atoi(r.PathValue("profile"))
	if err != nil || n < 0 || n >= h.r.ProfileCount() {
		api.Problem(w, r, http.StatusNotFound, "not_found", "no profile "+r.PathValue("profile"), nil)
		return 0, false
	}
	return n, true
}

func (h handlers) getProfile(w http.ResponseWriter, r *http.Request) {
	n, ok := h.profileParam(w, r)
	if !ok {
		return
	}
	p, err := h.r.Profile(n)
	if err != nil {
		api.Problem(w, r, http.StatusNotFound, "not_found", err.Error(), nil)
		return
	}
	api.JSON(w, http.StatusOK, profileOf(p))
}

func (h handlers) updateProfile(w http.ResponseWriter, r *http.Request) {
	n, ok := h.profileParam(w, r)
	if !ok {
		return
	}
	var raw map[string]jsontext.Value
	if !api.Decode(w, r, &raw) {
		return
	}
	patch, fields := parsePatch(raw, false)
	if !fields.OK() {
		api.Invalid(w, r, fields)
		return
	}
	if err := h.apply(n, patch); err != nil {
		h.problemFor(w, r, err)
		return
	}
	p, _ := h.r.Profile(n)
	api.JSON(w, http.StatusOK, profileOf(p))
}

func (h handlers) selectProfile(w http.ResponseWriter, r *http.Request) {
	var body struct {
		Profile *int `json:"profile"`
	}
	if !api.Decode(w, r, &body) {
		return
	}
	if body.Profile == nil || *body.Profile < 0 || *body.Profile >= h.r.ProfileCount() {
		api.Invalid(w, r, api.Fields{"profile": {fmt.Sprintf("a profile from 0 to %d", h.r.ProfileCount()-1)}})
		return
	}
	if err := h.r.SelectProfile(*body.Profile); err != nil {
		h.problemFor(w, r, err)
		return
	}
	api.JSON(w, http.StatusOK, stateOf(h.r.State()))
}

func (h handlers) resetProtection(w http.ResponseWriter, r *http.Request) {
	h.r.ResetProtection()
	if h.r.State().Protection {
		api.Problem(w, r, http.StatusConflict, "protection", "TX protection remains active", nil)
		return
	}
	api.JSON(w, http.StatusNoContent, nil)
}

func (h handlers) startTxCalibration(w http.ResponseWriter, r *http.Request) {
	switch err := h.r.TxCalibrate(true); {
	case errors.Is(err, rad.ErrNotSupported):
		api.Problem(w, r, http.StatusUnprocessableEntity, "not_supported", "the TX power calibration is the sBitx's", nil)
	case errors.Is(err, rad.ErrProtection):
		api.Problem(w, r, http.StatusConflict, "protection", "the SWR protection has tripped: check the load, then reset it", nil)
	case errors.Is(err, rad.ErrBusy):
		api.Problem(w, r, http.StatusConflict, "busy", "a calibration is running or the radio is transmitting", nil)
	case err != nil:
		h.problemFor(w, r, err)
	default:
		api.JSON(w, http.StatusAccepted, stateOf(h.r.State()))
	}
}

func (h handlers) stopTxCalibration(w http.ResponseWriter, r *http.Request) {
	if err := h.r.TxCalibrate(false); err != nil {
		h.problemFor(w, r, err)
		return
	}
	api.JSON(w, http.StatusNoContent, nil)
}

func (h handlers) problemFor(w http.ResponseWriter, r *http.Request, err error) {
	switch {
	case errors.Is(err, rad.ErrBusy):
		api.Problem(w, r, http.StatusConflict, "busy", "refused while transmitting", nil)
	case errors.Is(err, rad.ErrNoProfile):
		api.Problem(w, r, http.StatusNotFound, "not_found", err.Error(), nil)
	case errors.Is(err, rad.ErrInvalid), errors.Is(err, rad.ErrNotSupported):
		api.Problem(w, r, http.StatusUnprocessableEntity, "invalid", err.Error(), nil)
	default:
		api.Problem(w, r, http.StatusInternalServerError, "internal", err.Error(), nil)
	}
}

// ── one validator for PATCH and radio.set ──

type patch struct {
	profile        *int
	frequency      *uint32
	mode           *string
	power, volume  *int
	filterWidth    *uint32
	digitalVoice   *bool
	noiseReduction *bool
}

var modes = map[string]bool{"LSB": true, "USB": true, "CW": true, "FM": true, "AM": true,
	"DRM": true, "FT8": true, "JS8": true, "RTTY": true, "DSTAR": true}

// parsePatch checks every field before anything is applied. withProfile
// allows the "profile" key (radio.set). Unknown keys fail.
func parsePatch(raw map[string]jsontext.Value, withProfile bool) (patch, api.Fields) {
	var p patch
	f := api.Fields{}
	intIn := func(key string, lo, hi int64) *int64 {
		var v int64
		if err := json.Unmarshal(raw[key], &v); err != nil {
			f.Add(key, "an integer")
			return nil
		}
		if v < lo || v > hi {
			f.Add(key, fmt.Sprintf("from %d to %d", lo, hi))
			return nil
		}
		return &v
	}
	null := func(key string) bool { return strings.TrimSpace(string(raw[key])) == "null" }
	if raw == nil {
		f.Add("profile", "an object")
	}
	for key := range raw {
		// Unmarshalling JSON null into an integer or bool succeeds and
		// clears it. Only filter width has an explicit reset operation.
		if null(key) && key != "filter_width_hz" {
			f.Add(key, "cannot be null")
			continue
		}
		switch key {
		case "profile":
			if !withProfile {
				f.Add(key, "not a field of a profile")
			} else if v := intIn(key, 0, 1<<16); v != nil {
				n := int(*v)
				p.profile = &n
			}
		case "frequency_hz":
			if v := intIn(key, 0, 1<<32-1); v != nil {
				hz := uint32(*v)
				p.frequency = &hz
			}
		case "mode":
			var m string
			if json.Unmarshal(raw[key], &m) != nil || !modes[strings.ToUpper(m)] {
				f.Add(key, "one of LSB, USB, CW, FM, AM, DRM, FT8, JS8, RTTY, DSTAR")
			} else {
				m = strings.ToUpper(m)
				p.mode = &m
			}
		case "power", "volume":
			if v := intIn(key, 0, 100); v != nil {
				n := int(*v)
				if key == "power" {
					p.power = &n
				} else {
					p.volume = &n
				}
			}
		case "step_hz", "bfo_hz", "swr_limit", "ref_threshold", "timeout_s", "tx_timeout_s":
			f.Add(key, "a station-wide setting, not a profile's: see /radio/settings")
		case "filter_width_hz":
			var n uint32 // null: the rig's default
			if !null(key) {
				v := intIn(key, 0, 1<<32-1)
				if v == nil {
					continue
				}
				n = uint32(*v)
			}
			p.filterWidth = &n
		case "digital_voice":
			var b bool
			if json.Unmarshal(raw[key], &b) != nil {
				f.Add(key, "true or false")
			} else {
				p.digitalVoice = &b
			}
		case "noise_reduction":
			var b bool
			if json.Unmarshal(raw[key], &b) != nil {
				f.Add(key, "true or false")
			} else {
				p.noiseReduction = &b
			}
		default:
			f.Add(key, "unknown field")
		}
	}
	return p, f
}

// REST and radio.set share one radio. Keep another patch from interleaving
// with the snapshot, writes and recovery of this one.
var profileMu sync.Mutex
var errRestore = errors.New("profile update failed and could not be fully restored, read the profile again")

type profileChange struct {
	write, restore func() error
}

func change[T any](steps []profileChange, n int, set func(int, T) error, value *T, old T) []profileChange {
	if value == nil {
		return steps
	}
	return append(steps, profileChange{
		write:   func() error { return set(n, *value) },
		restore: func() error { return set(n, old) },
	})
}

func (h handlers) apply(n int, p patch) error {
	profileMu.Lock()
	defer profileMu.Unlock()
	state := h.r.State()
	if p.digitalVoice != nil && state.TX {
		return rad.ErrBusy
	}
	// The active sBitx DSP filter has these limits (sb_set_width).
	if w := p.filterWidth; w != nil && state.Backend == "sbitx" && n == state.ActiveProfile && (*w < 100 || *w > 20000) {
		return rad.ErrInvalid
	}
	old, err := h.r.Profile(n)
	if err != nil {
		return err
	}

	// A mode change may select a new passband. Apply the requested width
	// afterwards, before changing power or volume. The rig can still refuse
	// a valid request (for example if ALE takes ownership mid-update).
	// The width comes after everything else that can be refused: an sBitx
	// profile without a saved width (0) has none to go back to.
	var steps []profileChange
	steps = change(steps, n, h.r.SetMode, p.mode, old.Mode)
	steps = change(steps, n, h.r.SetFrequency, p.frequency, old.FrequencyHz)
	steps = change(steps, n, h.r.SetDigitalVoice, p.digitalVoice, old.DigitalVoice)
	steps = change(steps, n, h.r.SetNoiseReduction, p.noiseReduction, old.NoiseReduction)
	steps = change(steps, n, h.r.SetFilterWidth, p.filterWidth, old.FilterWidthHz)
	steps = change(steps, n, h.r.SetPower, p.power, old.Power)
	steps = change(steps, n, h.r.SetVolume, p.volume, old.Volume)
	for i, step := range steps {
		if err := step.write(); err != nil {
			for j := i - 1; j >= 0; j-- {
				if steps[j].restore() != nil {
					err = errRestore
				}
			}
			return err
		}
	}
	return nil
}

// ── hermes.v1 ──

func cmdErr(err error) *api.CmdError {
	switch {
	case errors.Is(err, errRestore):
		return api.Errf(api.CodeInternal, "%v", err)
	case errors.Is(err, rad.ErrBusy):
		return api.Errf(api.CodeBusy, "refused while transmitting")
	case errors.Is(err, rad.ErrNoProfile):
		return api.Errf(api.CodeOutOfRange, "no such profile")
	case errors.Is(err, rad.ErrNotSupported):
		return api.Errf(api.CodeNotSupported, "%v", err)
	default:
		return api.Errf(api.CodeOutOfRange, "%v", err)
	}
}

func fieldsErr(f api.Fields) *api.CmdError {
	for k, v := range f {
		return api.Errf(api.CodeOutOfRange, "%s: %s", k, strings.Join(v, "; "))
	}
	return nil
}

// radio.set: any profile fields in one call, all checked first; without
// "profile", the active profile. Replies with the profile.
func (h handlers) cmdSet(_ context.Context, _ *api.Conn, args jsontext.Value) (any, *api.CmdError) {
	var raw map[string]jsontext.Value
	if cerr := api.DecodeArgs(args, &raw); cerr != nil {
		return nil, cerr
	}
	p, f := parsePatch(raw, true)
	if !f.OK() {
		return nil, fieldsErr(f)
	}
	n := h.r.State().ActiveProfile
	if p.profile != nil {
		n = *p.profile
	}
	if n >= h.r.ProfileCount() {
		return nil, api.Errf(api.CodeOutOfRange, "profile: from 0 to %d", h.r.ProfileCount()-1)
	}
	if err := h.apply(n, p); err != nil {
		return nil, cmdErr(err)
	}
	prof, _ := h.r.Profile(n)
	return profileOf(prof), nil
}

func (h handlers) cmdSelect(_ context.Context, _ *api.Conn, args jsontext.Value) (any, *api.CmdError) {
	var a struct {
		Profile *int `json:"profile"`
	}
	if cerr := api.DecodeArgs(args, &a); cerr != nil {
		return nil, cerr
	}
	if a.Profile == nil {
		return nil, api.Errf(api.CodeMissingArg, "profile")
	}
	if *a.Profile < 0 || *a.Profile >= h.r.ProfileCount() {
		return nil, api.Errf(api.CodeOutOfRange, "profile: from 0 to %d", h.r.ProfileCount()-1)
	}
	if err := h.r.SelectProfile(*a.Profile); err != nil {
		return nil, cmdErr(err)
	}
	return stateOf(h.r.State()), nil
}

func (h handlers) cmdResetProtection(_ context.Context, _ *api.Conn, args jsontext.Value) (any, *api.CmdError) {
	var a struct{}
	if cerr := api.DecodeArgs(args, &a); cerr != nil {
		return nil, cerr
	}
	h.r.ResetProtection()
	if h.r.State().Protection {
		return nil, api.Errf(api.CodeBusy, "TX protection remains active")
	}
	return nil, nil
}
