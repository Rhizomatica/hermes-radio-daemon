//go:build radiod

package radio

/*
#cgo CFLAGS: -I${SRCDIR}/../..
// The C API's symbols live in radio_daemon, linked after this archive;
// cgo's own check link must not insist on them.
#cgo LDFLAGS: -Wl,--unresolved-symbols=ignore-all
#include <stdlib.h>
#include "radiod_api.h"
*/
import "C"

import (
	"bytes"
	"encoding/json/jsontext"
	"encoding/json/v2"
	"errors"
	"strings"
	"time"
	"unsafe"

	"github.com/Rhizomatica/hermes-radio-daemon/api/cgo/hermeslog"
)

// Default is the cgo binding to the radiod C API.
func Default() Radio { return binding{} }

type binding struct{}

func cstr(b []C.char) string { return C.GoString(&b[0]) }

func (binding) State() State {
	var s C.radiod_api_state
	C.radiod_api_state_get(&s)
	return State{
		ActiveProfile: int(s.active_profile), TX: bool(s.tx), FrequencyHz: uint32(s.frequency_hz),
		Mode: cstr(s.mode[:]), Power: int(s.power),
		Meter: TXMeter{
			BridgeValid: bool(s.bridge_valid), Compensation: uint32(s.compensation),
			FwdRaw: uint16(s.fwd_raw), RefRaw: uint16(s.ref_raw),
			FwdMW: uint64(s.fwd_mw), RefMW: uint64(s.ref_mw),
			TXValid: bool(s.tx_valid), Epoch: uint64(s.tx_epoch), Seq: uint32(s.meter_seq),
			AgeMs: uint64(s.meter_age_ms), Timed: bool(s.meter_timed), Fresh: bool(s.meter_fresh),
			FwdValid: bool(s.fwd_valid), SWRValid: bool(s.swr_valid),
			FwdW: float64(s.fwd_x10) / 10, RefW: float64(s.ref_x10) / 10, SWR: float64(s.swr_x10) / 10,
		},
		SMeterValid: bool(s.s_meter_valid), SMeterDB: float64(s.s_meter_db),
		Protection: bool(s.protection), TxTimedOut: bool(s.tx_timed_out), DigitalVoice: bool(s.digital_voice),
		PowerAlert: bool(s.power_alert), MeterAlert: bool(s.meter_alert),
		NoiseReduction: bool(s.noise_reduction), Backend: cstr(s.backend[:]),
		ClockOffsetValid: bool(s.clock_offset_valid), ClockOffsetMs: int(s.clock_offset_ms),
		TXReportValid: bool(s.tx_report_valid), TXPeak: float64(s.tx_peak), TXClipped: int(s.tx_clipped),
		TXCalValid: bool(s.tx_cal_valid), TXCal: cstr(s.tx_cal[:]), TXCalSteps: int(s.tx_cal_steps),
		TXCalMessage: cstr(s.tx_cal_message[:]),
	}
}

func (binding) ProfileCount() int { return int(C.radiod_api_profile_count()) }

func (binding) Profile(n int) (Profile, error) {
	if n < 0 {
		return Profile{}, ErrNoProfile
	}
	var p C.radiod_api_profile
	if err := codeErr(int(C.radiod_api_profile_get(C.uint32_t(n), &p))); err != nil {
		return Profile{}, err
	}
	return Profile{
		Profile: int(p.profile), FrequencyHz: uint32(p.frequency_hz), Mode: cstr(p.mode[:]),
		Power: int(p.power), Volume: int(p.volume),
		FilterWidthHz: uint32(p.filter_width_hz), DigitalVoice: bool(p.digital_voice),
		NoiseReduction: bool(p.noise_reduction),
	}, nil
}

func prof(n int) C.uint32_t {
	if n < 0 {
		return C.uint32_t(^uint32(0)) // never a profile: ENOENT
	}
	return C.uint32_t(n)
}

func (binding) SelectProfile(n int) error { return codeErr(int(C.radiod_api_select_profile(prof(n)))) }

func (binding) SpectrumSubscribe(conn int64, s Spectrum, on bool) error {
	return codeErr(int(C.radiod_api_spectrum_subscribe(C.long(conn), C.int(s), C.bool(on))))
}

func (binding) RTCOffer(conn int64, sdp string, rx, tx bool) (string, error) {
	cs := C.CString(sdp)
	defer C.free(unsafe.Pointer(cs))
	answer := make([]C.char, C.RADIOD_API_SDP_MAX)
	if err := codeErr(int(C.radiod_api_rtc_offer(C.long(conn), cs, C.bool(rx), C.bool(tx),
		&answer[0], C.size_t(len(answer))))); err != nil {
		return "", err
	}
	return cstr(answer), nil
}

func (binding) RTCClose(conn int64) { C.radiod_api_rtc_close(C.long(conn)) }

func (binding) Recording(start bool, stream string) (bool, bool, error) {
	cs := C.CString(stream)
	defer C.free(unsafe.Pointer(cs))
	var rx, tx C.bool
	err := codeErr(int(C.radiod_api_recording(C.bool(start), cs, &rx, &tx)))
	return bool(rx), bool(tx), err
}

func session(c C.station_call) AleSession {
	a := AleSession{ID: uint64(c.id), StartedMs: int64(c.started_ms), LinkedMs: int64(c.linked_ms), EndedMs: int64(c.ended_ms),
		Peer: cstr(c.peer[:]), Generation: AleGenerations[int(c.generation)], Service: AleHandoffs[int(c.service)],
		Reason: cstr(c.reason[:]), FrequencyHz: uint32(c.hz), Incoming: bool(c.incoming)}
	if a.Generation == "4g" {
		if bool(c.lqa) {
			a.Service = "lqa"
		}
		a.WaleWaveform = "deep"
		if bool(c.wale_fast) {
			a.WaleWaveform = "fast"
		}
		a.WaleAttempt, a.WaleChannels = uint8(c.wale_attempt), uint8(c.wale_channels)
		a.WaleRXValid, a.WaleRXDB = bool(c.wale_rx_valid), float32(c.wale_rx_db)
		a.WalePeerValid, a.WalePeerDB = bool(c.wale_peer_valid), int(c.wale_peer_db)
	}
	if a.Service == "voice" {
		a.VoiceMode = "ssb"
		if bool(c.rade) {
			a.VoiceMode = "rade"
		}
	}
	return a
}

func (binding) AleWaleMapped(peer string) bool {
	name := C.CString(peer)
	defer C.free(unsafe.Pointer(name))
	return bool(C.radiod_api_ale_wale_mapped(name))
}

func (binding) AleHistory() []AleSession {
	var buf [C.STATION_CALL_HISTORY]C.station_call
	n := int(C.radiod_api_ale_history(&buf[0], C.size_t(len(buf))))
	out := make([]AleSession, n)
	for i := range out {
		out[i] = session(buf[i])
	}
	return out
}

func (binding) AleState() AleState {
	var c C.radiod_api_ale_state
	C.radiod_api_ale_state_get(&c)
	st := AleState{
		Running:         bool(c.running),
		State:           cstr(c.state[:]),
		Self:            cstr(c.self[:]),
		Peer:            cstr(c.peer[:]),
		FrequencyHz:     uint32(c.frequency_hz),
		USB:             bool(c.usb),
		Transmitting:    bool(c.transmitting),
		LinkSeconds:     uint32(c.link_seconds),
		Votes:           int(c.votes),
		Channels:        int(c.channels),
		AutoRespond:     bool(c.auto_respond),
		SamplesDropped:  uint64(c.samples_dropped),
		Mode:            "monitor",
		Owner:           "none",
		Handoff:         "none",
		Generation:      AleGenerations[int(c.generation)],
		CallsGeneration: AleGenerations[int(c.calls_generation)],
		CallWaiting:     bool(c.call_waiting),
		Call:            session(c.call), VoiceReady: bool(c.voice_ready), Ending: bool(c.ending), ARQActive: bool(c.arq_active),
		RadeSync: bool(c.rade_sync), RadeSNRdB: float32(c.rade_snr_db),
	}
	if int(c.mode) < len(AleModes) {
		st.Mode = AleModes[c.mode]
	}
	if int(c.owner) < len(AleOwners) {
		st.Owner = AleOwners[c.owner]
	}
	if int(c.handoff) < len(AleHandoffs) {
		st.Handoff = AleHandoffs[c.handoff]
	}
	if c.channel_heard_ms > 0 {
		st.ChannelHeard = time.UnixMilli(int64(c.channel_heard_ms))
	}
	return st
}

func (binding) AleEvents(after uint64, max int) ([]AleEvent, uint64, error) {
	if max <= 0 {
		return nil, 0, nil
	}
	buf := make([]C.radiod_api_ale_event, max)
	var last C.uint64_t
	n := int(C.radiod_api_ale_events(C.uint64_t(after), &buf[0], C.int(max), &last))
	if n < 0 {
		return nil, 0, codeErr(n)
	}
	out := make([]AleEvent, 0, n)
	for i := 0; i < n; i++ {
		e := buf[i]
		ev := AleEvent{
			Seq: uint64(e.seq), CallID: uint64(e.call_id),
			TimeMs:      int64(e.time_ms),
			Kind:        AleKinds[int(e.kind)],
			Peer:        cstr(e.peer[:]),
			Text:        cstr(e.text[:]),
			FrequencyHz: uint32(e.frequency_hz),
			Combined:    int(e.combined),
			Unanimous:   int(e.unanimous),
			Generation:  AleGenerations[int(e.generation)],
		}
		if int(e.preamble) < len(AlePreambles) {
			ev.Preamble = AlePreambles[e.preamble]
		}
		out = append(out, ev)
	}
	return out, uint64(last), nil
}

func (binding) AleStart(mode string) error {
	cs := C.CString(mode)
	defer C.free(unsafe.Pointer(cs))
	return codeErr(int(C.radiod_api_ale_start(cs)))
}
func (binding) AleStop() error { return codeErr(int(C.radiod_api_ale_stop())) }
func (binding) AleAccept(id uint64) error {
	return codeErr(int(C.radiod_api_ale_accept(C.uint64_t(id))))
}
func (binding) AleReject(id uint64) error {
	return codeErr(int(C.radiod_api_ale_reject(C.uint64_t(id))))
}
func (binding) AleTerminate(id uint64) error {
	return codeErr(int(C.radiod_api_ale_terminate(C.uint64_t(id))))
}
func (binding) AleSound(twas bool, generation, waveform string) error {
	cg := C.CString(generation)
	defer C.free(unsafe.Pointer(cg))
	cw := C.CString(waveform)
	defer C.free(unsafe.Pointer(cw))
	return codeErr(int(C.radiod_api_ale_sound(C.bool(twas), cg, cw)))
}

func (binding) AleRank(peer, waveform string) (WalePlan, error) {
	ct := C.CString(peer)
	defer C.free(unsafe.Pointer(ct))
	cw := C.CString(waveform)
	defer C.free(unsafe.Pointer(cw))
	var p C.wale_plan
	if err := codeErr(int(C.radiod_api_ale_rank(ct, cw, &p))); err != nil {
		return WalePlan{}, err
	}
	out := WalePlan{Mapped: bool(p.mapped), Waveform: "deep"}
	if bool(p.auto_waveform) {
		out.Waveform = "auto"
	} else if bool(p.fast) {
		out.Waveform = "fast"
	}
	labels := [...]string{C.WALE_GOOD: "good", C.WALE_UNKNOWN: "unknown", C.WALE_WEAK: "weak", C.WALE_MISSED: "unanswered", C.WALE_NOISY: "noisy"}
	for _, q := range p.channels[:p.count] {
		wf := "deep"
		if bool(q.fast) {
			wf = "fast"
		}
		out.Channels = append(out.Channels, WaleChannel{
			Waveform: wf,
			Hz:       uint32(q.hz), USB: bool(q.usb), Quality: labels[q.quality],
			RXDB: float32(q.rx_db), PeerDB: float32(q.peer_db),
			RXMs: int64(q.rx_ms), PeerMs: int64(q.peer_ms), MissedMs: int64(q.missed_ms),
			NoiseDB: float32(q.survey.noise_db), NoiseDBFS: bool(p.noise_dbfs), NoiseMS: int64(q.survey.noise_ms),
			Dwells: uint8(q.survey.dwells), OccupancyPct: uint8(q.survey.occupancy_pct), ObservedMS: int64(q.survey.observed_ms),
		})
	}
	return out, nil
}

func (binding) AleLQA(to, waveform string, channels []uint32) (uint64, error) {
	var selected C.wale_selection
	if len(channels) > len(selected.hz) {
		return 0, ErrInvalid
	}
	selected.count = C.uint(len(channels))
	for i, hz := range channels {
		selected.hz[i] = C.uint32_t(hz)
	}
	ct := C.CString(to)
	defer C.free(unsafe.Pointer(ct))
	cw := C.CString(waveform)
	defer C.free(unsafe.Pointer(cw))
	var id C.uint64_t
	err := codeErr(int(C.radiod_api_ale_lqa(ct, cw, &selected, &id)))
	return uint64(id), err
}

func (binding) AleCall(to, amd, generation, waveform string) (uint64, error) {
	ct := C.CString(to)
	defer C.free(unsafe.Pointer(ct))
	ca := C.CString(amd)
	defer C.free(unsafe.Pointer(ca))
	cg := C.CString(generation)
	defer C.free(unsafe.Pointer(cg))
	cw := C.CString(waveform)
	defer C.free(unsafe.Pointer(cw))
	var id C.uint64_t
	err := codeErr(int(C.radiod_api_ale_call(ct, ca, cg, cw, &id)))
	return uint64(id), err
}

func (binding) DigiSend(text string) error {
	ct := C.CString(text)
	defer C.free(unsafe.Pointer(ct))
	return codeErr(int(C.radiod_api_digi_send(ct)))
}

func (binding) ReleasePTT(conn int64) {
	C.radiod_api_release_ptt(C.long(conn))
}

func (binding) PTT(conn int64, on bool) error {
	return codeErr(int(C.radiod_api_ptt(C.long(conn), C.bool(on))))
}
func (binding) SetFrequency(n int, hz uint32) error {
	return codeErr(int(C.radiod_api_set_frequency(prof(n), C.uint32_t(hz))))
}
func (binding) SetMode(n int, mode string) error {
	cs := C.CString(mode)
	defer C.free(unsafe.Pointer(cs))
	return codeErr(int(C.radiod_api_set_mode(prof(n), cs)))
}
func (binding) SetPower(n int, v int) error {
	return codeErr(int(C.radiod_api_set_power(prof(n), C.int(v))))
}
func (binding) SetVolume(n int, v int) error {
	return codeErr(int(C.radiod_api_set_volume(prof(n), C.int(v))))
}
func (binding) SetFilterWidth(n int, hz uint32) error {
	return codeErr(int(C.radiod_api_set_filter_width(prof(n), C.uint32_t(hz))))
}
func (binding) SetDigitalVoice(n int, on bool) error {
	return codeErr(int(C.radiod_api_set_digital_voice(prof(n), C.bool(on))))
}
func (binding) SetNoiseReduction(n int, on bool) error {
	return codeErr(int(C.radiod_api_set_noise_reduction(prof(n), C.bool(on))))
}
func (binding) ResetProtection() { C.radiod_api_reset_protection() }
func (binding) TxCalibrate(start bool) error {
	return codeErr(int(C.radiod_api_tx_calibrate(C.bool(start))))
}

func (binding) Controls() []Control {
	var cs [192]C.radiod_api_control
	n := int(C.radiod_api_controls(&cs[0], C.int(len(cs))))
	out := make([]Control, 0, n)
	for _, c := range cs[:n] {
		out = append(out, Control{
			Name: cstr(c.name[:]), Kind: ControlKind(c.kind), Float: bool(c.is_float),
			CanGet: bool(c.can_get), CanSet: bool(c.can_set),
			Min: float64(c.min), Max: float64(c.max), Step: float64(c.step),
		})
	}
	return out
}

func (binding) GetControl(name string) (ControlKind, float64, error) {
	cs := C.CString(name)
	defer C.free(unsafe.Pointer(cs))
	var kind C.int
	var v C.double
	if err := codeErr(int(C.radiod_api_control_get(cs, &kind, &v))); err != nil {
		return 0, 0, err
	}
	return ControlKind(kind), float64(v), nil
}

func (binding) SetControl(name string, value float64) error {
	cs := C.CString(name)
	defer C.free(unsafe.Pointer(cs))
	return codeErr(int(C.radiod_api_control_set(cs, C.double(value))))
}

func (binding) Settings() Settings {
	var s C.radiod_api_settings
	C.radiod_api_settings_get(&s)
	return Settings{
		DefaultProfile: int(s.default_profile), DefaultProfileFallback: int(s.default_profile_fallback_s),
		StepHz: uint32(s.step_hz), SWRLimitX10: uint32(s.swr_limit_x10),
		HasBfo: bool(s.has_bfo), BfoHz: uint32(s.bfo_hz), TxTimeoutS: uint32(s.tx_timeout_s),
		TxPowerAlertW: uint32(s.tx_power_alert_w),
	}
}

// TxTimeoutMinS must be the C API's minimum: this fails to compile otherwise.
var _ = [1]struct{}{}[TxTimeoutMinS-C.RADIOD_API_TX_TIMEOUT_MIN_S]

func (binding) SetTxTimeout(s uint32) error {
	return codeErr(int(C.radiod_api_set_tx_timeout(C.uint32_t(s))))
}

// TxPowerAlertMaxW must be the C API's maximum, checked the same way.
var _ = [1]struct{}{}[TxPowerAlertMaxW-C.RADIOD_API_TX_POWER_ALERT_MAX_W]

func (binding) SetTxPowerAlert(w uint32) error {
	return codeErr(int(C.radiod_api_set_tx_power_alert(C.uint32_t(w))))
}

func (binding) SetDefaultProfile(n int) error {
	return codeErr(int(C.radiod_api_set_default_profile(prof(n))))
}
func (binding) SetDefaultProfileFallback(s int) error {
	return codeErr(int(C.radiod_api_set_default_profile_fallback(C.int32_t(s))))
}
func (binding) SetStep(hz uint32) error { return codeErr(int(C.radiod_api_set_step(C.uint32_t(hz)))) }
func (binding) SetSWRLimit(v uint32) error {
	return codeErr(int(C.radiod_api_set_swr_limit(C.uint32_t(v))))
}
func (binding) SetBfo(hz uint32) error { return codeErr(int(C.radiod_api_set_bfo(C.uint32_t(hz)))) }

func (binding) DigiSettings() DigiSettings {
	var d C.radiod_api_digi_settings
	C.radiod_api_digi_settings_get(&d)
	return DigiSettings{
		CWWPM: int(d.cw_wpm), CWPitchHz: int(d.cw_pitch_hz), RTTYBaud: int(d.rtty_baud),
		RTTYShiftHz: int(d.rtty_shift_hz), RTTYMarkHz: int(d.rtty_mark_hz),
		DstarMycall: cstr(d.dstar_mycall[:]), DstarEncrypt: bool(d.dstar_encrypt),
		RadeEncrypt:  bool(d.rade_encrypt),
		DstarDenoise: bool(d.dstar_denoise), DstarVerbose: bool(d.dstar_verbose),
		VoiceCodec: cstr(d.voice_codec[:]),
	}
}

func (binding) SetDigi(key string, v int) error {
	cs := C.CString(key)
	defer C.free(unsafe.Pointer(cs))
	return codeErr(int(C.radiod_api_digi_set(cs, C.long(v))))
}

func (binding) SetVoiceCodec(name string) error {
	cs := C.CString(name)
	defer C.free(unsafe.Pointer(cs))
	return codeErr(int(C.radiod_api_set_voice_codec(cs)))
}

func (binding) DigiLogFiles() []string {
	var buf [1024]C.char
	if !C.radiod_api_digi_log_files(&buf[0], C.size_t(len(buf))) {
		return nil
	}
	return strings.Split(C.GoString(&buf[0]), "\n")
}

// The track can hold years of files: the list's buffer grows until it
// fits, up to RADIOD_API_GPS_TRACK_LIST_MAX, which the longest list does.
const gpsTrackListFirst = 64 << 10

// errTrackList: the track's directory could not be read.
var errTrackList = errors.New("the track's directory cannot be read")

func (binding) GpsTrackFiles() ([]string, error) {
	for size := C.size_t(gpsTrackListFirst); ; size *= 4 {
		if size > C.RADIOD_API_GPS_TRACK_LIST_MAX {
			size = C.RADIOD_API_GPS_TRACK_LIST_MAX
		}
		buf := C.malloc(size)
		ok := C.radiod_api_gps_track_files((*C.char)(buf), size)
		s := C.GoString((*C.char)(buf))
		C.free(buf)
		if ok {
			return strings.FieldsFunc(s, func(r rune) bool { return r == '\n' }), nil
		}
		if size == C.RADIOD_API_GPS_TRACK_LIST_MAX {
			return nil, errTrackList // it fits there: the directory itself failed
		}
	}
}

func (binding) GpsTrack(station string, sinceMs, untilMs int64, max int) ([]GpsPoint, error) {
	if max <= 0 {
		return nil, nil
	}
	cs := C.CString(station)
	defer C.free(unsafe.Pointer(cs))
	pts := make([]C.radiod_api_gps_point, max)
	n := int(C.radiod_api_gps_track_read(cs, C.int64_t(sinceMs), C.int64_t(untilMs), &pts[0], C.int(max)))
	if n < 0 {
		return nil, codeErr(n)
	}
	out := make([]GpsPoint, n)
	for i, p := range pts[:n] {
		out[i] = GpsPoint{
			AtMs: int64(p.at_ms), LatE7: int32(p.lat_e7), LonE7: int32(p.lon_e7),
			AltDm: int32(p.alt_dm), AccuracyDm: uint16(p.accuracy_dm),
			Fix: uint8(p.fix), Emergency: uint8(p.emergency),
		}
	}
	return out, nil
}

func (binding) GpsTrackCount(station string, sinceMs, untilMs int64) (int, error) {
	cs := C.CString(station)
	defer C.free(unsafe.Pointer(cs))
	n := int(C.radiod_api_gps_track_count(cs, C.int64_t(sinceMs), C.int64_t(untilMs)))
	if n < 0 {
		return 0, codeErr(n)
	}
	return n, nil
}

func (binding) GpsTrackCounts(station string, sinceMs, untilMs []int64) ([]int, error) {
	n := len(sinceMs)
	if n != len(untilMs) {
		return nil, ErrInvalid
	}
	if n == 0 {
		return []int{}, nil
	}
	cs := C.CString(station)
	defer C.free(unsafe.Pointer(cs))
	since := make([]C.int64_t, n)
	until := make([]C.int64_t, n)
	for i := range sinceMs {
		since[i], until[i] = C.int64_t(sinceMs[i]), C.int64_t(untilMs[i])
	}
	got := make([]C.long, n)
	if rc := int(C.radiod_api_gps_track_counts(cs, C.int(n), &since[0], &until[0], &got[0])); rc < 0 {
		return nil, codeErr(rc)
	}
	out := make([]int, n)
	for i, v := range got {
		out[i] = int(v)
	}
	return out, nil
}

func (binding) GpsTrackDelete(name string) error {
	cs := C.CString(name)
	defer C.free(unsafe.Pointer(cs))
	if rc := int(C.radiod_api_gps_track_delete(cs)); rc == C.RADIOD_API_ENOENT {
		return ErrNotFound
	} else {
		return codeErr(rc)
	}
}

func (binding) DigiLog(after uint64, max int) []jsontext.Value {
	if max <= 0 {
		return nil
	}
	size := max*1600 + 1
	buf := C.malloc(C.size_t(size))
	defer C.free(buf)
	n := int(C.radiod_api_digi_log(C.uint64_t(after), C.int(max), (*C.char)(buf), C.size_t(size)))
	out := make([]jsontext.Value, 0, n)
	for _, line := range bytes.Split([]byte(C.GoString((*C.char)(buf))), []byte{'\n'}) {
		if len(line) > 0 {
			out = append(out, jsontext.Value(line))
		}
	}
	return out
}

func (binding) ModemStatus() (jsontext.Value, bool) {
	buf := C.malloc(4096)
	defer C.free(buf)
	if !bool(C.radiod_api_modem_status((*C.char)(buf), 4096)) {
		return nil, false
	}
	return jsontext.Value(C.GoString((*C.char)(buf))), true
}

// isoTime turns gpsd's unix seconds into the API's ISO 8601 UTC timestamp.
func isoTime(sec float64) string {
	nsec := int64((sec - float64(int64(sec))) * 1e9)
	return time.Unix(int64(sec), nsec).UTC().Format(time.RFC3339)
}

func (binding) GpsClockMs() int64 { return int64(C.radiod_api_gps_clock_ms()) }

func (binding) Gps() Gps {
	var g C.radiod_api_gps
	C.radiod_api_gps_get(&g)
	out := Gps{Settings: GpsSettings{
		Logging:         bool(g.settings.logging),
		SampleIntervalS: int(g.settings.sample_interval_s),
		FilePeriodS:     int(g.settings.file_period_s),
	}}
	switch g.fix.fix {
	case 2:
		out.Fix = "2d"
	case 3:
		out.Fix = "3d"
	default:
		out.Fix = "none"
	}
	if bool(g.fix.has_position) {
		lat, lon := float64(g.fix.latitude), float64(g.fix.longitude)
		out.Latitude, out.Longitude = &lat, &lon
	}
	if bool(g.fix.has_altitude) {
		a := float64(g.fix.altitude_m)
		out.AltitudeM = &a
	}
	if bool(g.fix.has_time) {
		t := isoTime(float64(g.fix.time))
		out.At = &t
	}
	if bool(g.settings.has_email) {
		e := cstr(g.settings.email[:])
		out.Settings.Email = &e
	}
	return out
}

func (binding) SetGpsSettings(s GpsSettings) error {
	var cs C.radiod_api_gps_settings
	cs.logging = C.bool(s.Logging)
	cs.sample_interval_s = C.int32_t(s.SampleIntervalS)
	cs.file_period_s = C.int32_t(s.FilePeriodS)
	if s.Email != nil {
		cs.has_email = true
		// cs is zero-initialised, so the rest of the buffer stays NUL.
		for i := 0; i < len(cs.email)-1 && i < len(*s.Email); i++ {
			cs.email[i] = C.char((*s.Email)[i])
		}
	}
	return codeErr(int(C.radiod_api_gps_settings_set(&cs)))
}

func (binding) ListenMode() (string, error) {
	var buf [32]C.char
	if err := codeErr(int(C.radiod_api_modem_listen_mode(&buf[0], C.size_t(len(buf))))); err != nil {
		return "", err
	}
	return C.GoString(&buf[0]), nil
}

func (binding) SetListenMode(name string) error {
	cs := C.CString(name)
	defer C.free(unsafe.Pointer(cs))
	return codeErr(int(C.radiod_api_modem_set_listen_mode(cs)))
}

func (binding) ModemBusy() (string, error) {
	var buf [32]C.char
	if err := codeErr(int(C.radiod_api_modem_busy(&buf[0], C.size_t(len(buf))))); err != nil {
		return "", err
	}
	return C.GoString(&buf[0]), nil
}

func (binding) SetModemTxGain(db float64) error {
	return codeErr(int(C.radiod_api_modem_set_tx_gain(C.double(db))))
}

func (binding) SetModemWaterfall(on bool) error {
	return codeErr(int(C.radiod_api_modem_set_waterfall(C.bool(on))))
}

// chatBuf holds a few whole lines at least (mercury's longest is 8 KB).
const chatBuf = 64 << 10

func (binding) ChatSince(after uint64) ([]ChatLine, uint64, error) {
	buf := C.malloc(chatBuf)
	defer C.free(buf)
	var lines []ChatLine
	for {
		var last C.uint64_t
		n := C.radiod_api_modem_chat_since(C.uint64_t(after), (*C.char)(buf), chatBuf, &last)
		if n < 0 {
			return nil, after, codeErr(int(n))
		}
		if n == 0 || uint64(last) == after {
			return lines, after, nil
		}
		for _, l := range strings.Split(strings.TrimRight(C.GoStringN((*C.char)(buf), C.int(n)), "\n"), "\n") {
			var cl ChatLine
			if json.Unmarshal([]byte(l), &cl, FromC) == nil {
				lines = append(lines, cl)
			}
		}
		after = uint64(last)
	}
}

func (binding) ChatSend(plane, text string) error {
	cp, ct := C.CString(plane), C.CString(text)
	defer C.free(unsafe.Pointer(cp))
	defer C.free(unsafe.Pointer(ct))
	return codeErr(int(C.radiod_api_modem_chat_send(cp, ct)))
}

func (binding) WSSend(conn int64, f []byte) error {
	if len(f) == 0 {
		return nil
	}
	cs := C.CBytes(f)
	defer C.free(cs)
	if C.radiod_api_ws_send(C.long(conn), (*C.char)(cs), C.size_t(len(f))) != 0 {
		return ErrNotSupported
	}
	return nil
}

func (binding) WSClose(conn int64, code int, reason string) error {
	cr := C.CString(reason)
	defer C.free(unsafe.Pointer(cr))
	if C.radiod_api_ws_close(C.long(conn), C.int(code), cr) != 0 {
		return ErrNotSupported
	}
	return nil
}

func (binding) WSBroadcast(f []byte) error {
	if len(f) == 0 {
		return nil
	}
	cs := C.CBytes(f)
	defer C.free(cs)
	if C.radiod_api_ws_broadcast((*C.char)(cs), C.size_t(len(f))) != 0 {
		return ErrNotSupported
	}
	return nil
}

func (binding) Version() string { return C.GoString(C.radiod_api_version()) }

func (binding) CORSOrigins() string { return C.GoString(C.radiod_api_cors_origins()) }

// Log goes to radiod's logger through the hermes_log binding.
func (binding) Log(level LogLevel, component, message string) {
	hermeslog.Log(hermeslog.Level(level), component, message)
}

// ── the broadcast plane and beacons ──

func (binding) Broadcast() (Broadcast, error) {
	var b C.radiod_api_broadcast
	if err := codeErr(int(C.radiod_api_broadcast_get(&b))); err != nil {
		return Broadcast{}, err
	}
	return Broadcast{
		Running: bool(b.running), Connected: bool(b.connected), ALEHold: bool(b.ale_hold),
		Mode: int(b.mode), ModeName: cstr(b.mode_name[:]),
		TxDir: cstr(b.tx_dir[:]), RxDir: cstr(b.rx_dir[:]),
		State: BroadcastState(b.state), Path: cstr(b.path[:]), Name: cstr(b.name[:]),
		Bytes: uint64(b.bytes), Pass: int(b.pass), Passes: int(b.passes),
		FramesPerPass: int64(b.frames_per_pass), FramesLimit: int64(b.frames_limit),
		FramesSent: uint64(b.frames_sent),
	}, nil
}

func (binding) BroadcastFramesPerPass(name string, n uint64) int64 {
	cs := C.CString(name)
	defer C.free(unsafe.Pointer(cs))
	return int64(C.radiod_api_broadcast_frames_per_pass(cs, C.uint64_t(n)))
}

func (binding) Beacon() Beacon {
	var b C.radiod_api_beacon
	C.radiod_api_beacon_get(&b)
	out := Beacon{
		Enabled: bool(b.enabled), IntervalS: int(b.interval_s),
		Callsign: cstr(b.callsign[:]), EmergencyIntervalS: int(b.emergency_interval_s),
		Emergency: int(b.emergency), Running: bool(b.running),
		SosRecipients: strings.FieldsFunc(cstr(b.sos_recipients[:]), isListSep),
	}
	if bool(b.has_station_position) {
		lat, lon := float64(b.station_latitude), float64(b.station_longitude)
		out.StationLatitude, out.StationLongitude = &lat, &lon
	}
	return out
}

func (binding) SetBeacon(in Beacon) error {
	var b C.radiod_api_beacon
	if len(in.Callsign) >= len(b.callsign) {
		return ErrInvalid
	}
	// b is zero-initialised, so the rest of the buffer stays NUL.
	for i := 0; i < len(in.Callsign); i++ {
		b.callsign[i] = C.char(in.Callsign[i])
	}
	if in.StationLatitude != nil && in.StationLongitude != nil {
		b.has_station_position = true
		b.station_latitude = C.double(*in.StationLatitude)
		b.station_longitude = C.double(*in.StationLongitude)
	}
	b.enabled = C.bool(in.Enabled)
	b.interval_s = C.int(in.IntervalS)
	b.emergency_interval_s = C.int(in.EmergencyIntervalS)
	list := strings.Join(in.SosRecipients, ",")
	if len(list) >= len(b.sos_recipients) {
		return ErrInvalid
	}
	for i := 0; i < len(list); i++ {
		b.sos_recipients[i] = C.char(list[i])
	}
	return codeErr(int(C.radiod_api_beacon_set(&b)))
}

func (binding) BeaconFrame(code int) ([]byte, error) {
	var buf [C.RADIOD_API_BEACON_FRAME_MAX]C.uint8_t
	var n C.size_t
	switch rc := int(C.radiod_api_beacon_frame(C.int(code), &buf[0], C.size_t(len(buf)), &n)); rc {
	case C.RADIOD_API_OK:
		return C.GoBytes(unsafe.Pointer(&buf[0]), C.int(n)), nil
	case C.RADIOD_API_ENOENT:
		return nil, ErrNoPosition
	default:
		return nil, codeErr(rc)
	}
}

func (binding) SetBeaconEmergency(code int) error {
	return codeErr(int(C.radiod_api_beacon_set_emergency(C.int(code))))
}

func (binding) BeaconSendNow() error {
	return codeErr(int(C.radiod_api_beacon_send_now()))
}

// beaconStationsMax is BEACON_STATIONS_MAX (modem/beacon_tx.h).
const beaconStationsMax = 256

func (binding) Transport() TransportSettings {
	var t C.radiod_api_transport
	C.radiod_api_transport_get(&t)
	return TransportSettings{
		Prefer:           cstr(t.prefer[:]),
		UucicoAirOptions: strings.Fields(cstr(t.uucico_air_options[:])),
		UucicoTCPSystems: strings.FieldsFunc(cstr(t.uucico_tcp_systems[:]), isListSep),
		Caller: CallerSettings{
			Enable:          bool(t.caller_enable),
			CentralInterval: time.Duration(t.caller_central_interval_s) * time.Second,
			Poll:            time.Duration(t.caller_poll_s) * time.Second,
			Retries:         int(t.caller_retries),
			RetryInterval:   time.Duration(t.caller_retry_interval_s) * time.Second,
			BusyHold:        time.Duration(t.caller_busy_hold_s) * time.Second,
		},
	}
}

// isListSep separates a core.ini list's entries: commas or spaces.
func isListSep(r rune) bool { return r == ',' || r == ' ' || r == '\t' }

func (binding) BeaconStations() []BeaconStation {
	var st [beaconStationsMax]C.radiod_api_beacon_station
	n := int(C.radiod_api_beacon_stations(&st[0], C.int(len(st))))
	out := make([]BeaconStation, 0, n)
	for i := 0; i < n; i++ {
		s := st[i]
		b := BeaconStation{
			Callsign: cstr(s.callsign[:]), Latitude: float64(s.latitude), Longitude: float64(s.longitude),
			Emergency: int(s.emergency), Fix: int(s.fix), HeardAt: isoTime(float64(s.heard_at)),
		}
		if bool(s.has_altitude) {
			a := int(s.altitude_m)
			b.AltitudeM = &a
		}
		out = append(out, b)
	}
	return out
}

// beaconGatewaysMax is BEACON_GATEWAYS_MAX (modem/beacon_tx.h).
const beaconGatewaysMax = 128

// beaconServiceMax is BEACON_SERVICE_MAX (modem/beacon.h).
const beaconServiceMax = 63

func (binding) BeaconGateways() []BeaconGateway {
	var gw [beaconGatewaysMax]C.radiod_api_beacon_gateway
	n := int(C.radiod_api_beacon_gateways(&gw[0], C.int(len(gw))))
	out := make([]BeaconGateway, 0, n)
	for i := 0; i < n; i++ {
		g := gw[i]
		svc := []int{}
		for c := 1; c <= beaconServiceMax; c++ {
			if uint64(g.services)&(1<<uint(c)) != 0 {
				svc = append(svc, c)
			}
		}
		out = append(out, BeaconGateway{
			Callsign: cstr(g.callsign[:]), FrequencyHz: uint32(g.frequency_hz), Grid: cstr(g.grid[:]),
			BandwidthHz: int(g.bandwidth_hz), Services: svc, HeardAt: isoTime(float64(g.heard_at)),
		})
	}
	return out
}

// broadcastNameMax is bcast_spool's name buffer.
const broadcastNameMax = 256

func (binding) BroadcastFileInfo(file string) (string, int64) {
	cs := C.CString(file)
	defer C.free(unsafe.Pointer(cs))
	var name [broadcastNameMax]C.char
	var limit C.int64_t
	C.radiod_api_broadcast_file_info(cs, &name[0], C.size_t(len(name)), &limit)
	return cstr(name[:]), int64(limit)
}
