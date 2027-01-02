package radio_test

import (
	"fmt"
	"reflect"
	"strings"
	"testing"
	"time"

	rad "github.com/Rhizomatica/hermes-radio-daemon/api/cgo/radio"
	"github.com/Rhizomatica/hermes-radio-daemon/api/internal/testapi"
)

func TestGetStateAndProfiles(t *testing.T) {
	e := testapi.New(t)
	j := e.Do("GET", "/radio", "").JSON(t)
	if j["frequency_hz"] != 7100000.0 || j["mode"] != "USB" || j["backend"] != "hamlib" || j["swr"] != nil {
		t.Errorf("state = %v (swr is null while receiving)", j)
	}
	if _, has := j["timeout_s"]; has {
		t.Error("timeout_s is reported (radiod has no transmit timeout)")
	}
	data := e.Do("GET", "/radio/profiles", "").JSON(t)["data"].([]any)
	if len(data) != 2 || data[1].(map[string]any)["frequency_hz"] != 14200000.0 {
		t.Errorf("profiles = %v", data)
	}
	if r := e.Do("GET", "/radio/profiles/7", ""); r.Status != 404 {
		t.Errorf("profile 7 = %d", r.Status)
	}
}

// clock_offset_s: null until the FT8/JS8 decodes give an estimate, then in
// seconds.
func TestClockOffset(t *testing.T) {
	e := testapi.New(t)
	if j := e.Do("GET", "/radio", "").JSON(t); j["clock_offset_s"] != nil {
		t.Errorf("clock_offset_s with no estimate = %v, want null", j["clock_offset_s"])
	}
	e.Radio.SetClockOffset(-1800, true)
	if j := e.Do("GET", "/radio", "").JSON(t); j["clock_offset_s"] != -1.8 {
		t.Errorf("clock_offset_s = %v, want -1.8", j["clock_offset_s"])
	}
}

// The TX power calibration is the sBitx's: started once at a time, refused
// with the protection tripped, stopped without saving; its state and the
// last over's peak are in RadioState, null on a Hamlib rig.
func TestTxCalibration(t *testing.T) {
	e := testapi.New(t)
	if r := e.Do("POST", "/radio/tx-calibration", ""); r.Status != 422 {
		t.Fatalf("Hamlib POST = %d %s, want 422", r.Status, r.Body)
	}
	if j := e.Do("GET", "/radio", "").JSON(t); j["tx_calibration"] != nil || j["tx_peak"] != nil {
		t.Errorf("Hamlib state = %v, want tx_calibration and tx_peak null", j)
	}

	e.Radio.SetTXCal("idle", 0, 0.97, 0)
	e.Radio.SetProtection(true)
	if r := e.Do("POST", "/radio/tx-calibration", ""); r.Status != 409 {
		t.Fatalf("POST with the protection tripped = %d %s, want 409", r.Status, r.Body)
	}
	e.Radio.SetProtection(false)
	r := e.Do("POST", "/radio/tx-calibration", "")
	if r.Status != 202 {
		t.Fatalf("POST = %d %s, want 202", r.Status, r.Body)
	}
	if c := r.JSON(t)["tx_calibration"].(map[string]any); c["status"] != "running" {
		t.Errorf("tx_calibration = %v, want running", c)
	}
	if r := e.Do("POST", "/radio/tx-calibration", ""); r.Status != 409 {
		t.Errorf("second POST = %d, want 409", r.Status)
	}
	if r := e.Do("DELETE", "/radio/tx-calibration", ""); r.Status != 204 {
		t.Fatalf("DELETE = %d %s, want 204", r.Status, r.Body)
	}
	j := e.Do("GET", "/radio", "").JSON(t)
	if c := j["tx_calibration"].(map[string]any); c["status"] != "failed" || c["message"] != "cancelled" {
		t.Errorf("tx_calibration after DELETE = %v", c)
	}
	if j["tx_peak"] != 0.97 || j["tx_clipped"] != 0.0 {
		t.Errorf("tx_peak, tx_clipped = %v, %v", j["tx_peak"], j["tx_clipped"])
	}
}

// A patch is validated in full before anything is applied.
func TestUpdateProfile(t *testing.T) {
	e := testapi.New(t)
	r := e.Do("PATCH", "/radio/profiles/1", `{"frequency_hz":14070000,"mode":"lsb","power":30,"filter_width_hz":2400}`)
	if r.Status != 200 {
		t.Fatalf("PATCH = %d %s", r.Status, r.Body)
	}
	j := r.JSON(t)
	if j["frequency_hz"] != 14070000.0 || j["mode"] != "LSB" || j["power"] != 30.0 || j["filter_width_hz"] != 2400.0 {
		t.Errorf("profile = %v", j)
	}
	r = e.Do("PATCH", "/radio/profiles/1", `{"frequency_hz":7000000,"power":300,"timeout_s":10,"name":"x","bogus":1}`)
	if r.Status != 422 {
		t.Fatalf("bad PATCH = %d %s", r.Status, r.Body)
	}
	errs := r.JSON(t)["errors"].(map[string]any)
	for _, f := range []string{"power", "timeout_s", "name", "bogus"} {
		if errs[f] == nil {
			t.Errorf("no error for %s: %v", f, errs)
		}
	}
	if p, _ := e.Radio.Profile(1); p.FrequencyHz != 14070000 {
		t.Errorf("a refused patch changed frequency_hz to %d", p.FrequencyHz)
	}
	if r := e.Do("PATCH", "/radio/profiles/1", `{"filter_width_hz":null}`); r.JSON(t)["filter_width_hz"] != nil {
		t.Errorf("null filter width (the rig's default) = %s", r.Body)
	}
}

// noise_reduction: a profile's, by PATCH and radio.set, and the active
// profile's in the state.
func TestNoiseReduction(t *testing.T) {
	e := testapi.New(t)
	r := e.Do("PATCH", "/radio/profiles/1", `{"noise_reduction":true}`)
	if r.Status != 200 || r.JSON(t)["noise_reduction"] != true {
		t.Fatalf("PATCH noise_reduction = %d %s", r.Status, r.Body)
	}
	if j := e.Do("GET", "/radio", "").JSON(t); j["noise_reduction"] != false {
		t.Errorf("state = %v (profile 0 is active, without it)", j["noise_reduction"])
	}
	if r := e.Do("PATCH", "/radio/profiles/1", `{"noise_reduction":"on"}`); r.Status != 422 {
		t.Errorf("noise_reduction \"on\" = %d %s", r.Status, r.Body)
	}
	if m := e.Cmd("radio.set", `{"noise_reduction":true}`); m["ok"] != true {
		t.Errorf("radio.set noise_reduction = %v", m)
	}
	if j := e.Do("GET", "/radio", "").JSON(t); j["noise_reduction"] != true {
		t.Errorf("state after radio.set = %v", j["noise_reduction"])
	}
}

func TestSelectProfileAndProtection(t *testing.T) {
	e := testapi.New(t)
	if j := e.Do("PUT", "/radio/active-profile", `{"profile":1}`).JSON(t); j["active_profile"] != 1.0 {
		t.Errorf("select = %v", j)
	}
	if r := e.Do("PUT", "/radio/active-profile", `{"profile":9}`); r.Status != 422 {
		t.Errorf("select 9 = %d", r.Status)
	}
	e.Radio.SetTX(true)
	if r := e.Do("PUT", "/radio/active-profile", `{"profile":0}`); r.Status != 409 || r.JSON(t)["code"] != "busy" {
		t.Errorf("select while transmitting = %d %s", r.Status, r.Body)
	}
	e.Radio.SetTX(false)

	e.Radio.TripProtection()
	if r := e.Do("POST", "/radio/protection/reset", ""); r.Status != 204 || len(r.Body) != 0 {
		t.Errorf("reset = %d %q", r.Status, r.Body)
	}
	if e.Radio.State().Protection {
		t.Error("protection still tripped")
	}
}

func TestCommands(t *testing.T) {
	e := testapi.New(t)
	r := e.Cmd("radio.set", `{"frequency_hz":7074000,"mode":"USB"}`)
	if r["ok"] != true || r["data"].(map[string]any)["frequency_hz"] != 7074000.0 {
		t.Errorf("radio.set = %v", r)
	}
	r = e.Cmd("radio.set", `{"profile":1,"power":101}`)
	if r["ok"] != false || r["error"].(map[string]any)["code"] != "out_of_range" {
		t.Errorf("radio.set out of range = %v", r)
	}
	if p, _ := e.Radio.Profile(1); p.Power != 100 {
		t.Errorf("a refused radio.set changed power to %d", p.Power)
	}
	if r = e.Cmd("radio.select_profile", `{}`); r["error"].(map[string]any)["code"] != "missing_arg" {
		t.Errorf("select without profile = %v", r)
	}
	if r = e.Cmd("radio.select_profile", `{"profile":1}`); r["ok"] != true {
		t.Errorf("select 1 = %v", r)
	}
	if r = e.Cmd("radio.reset_protection", ""); r["ok"] != true {
		t.Errorf("reset_protection = %v", r)
	}
}

func radioState(m map[string]any) bool { return m["type"] == "event" && m["topic"] == "radio.state" }

// radio.state carries getRadioState's data: the whole of it on subscribe,
// then what changed, whether the change came from a command on this
// connection or from elsewhere in the daemon (CAT, rigctl, the front panel).
func TestRadioStateTopic(t *testing.T) {
	e := testapi.New(t)
	w := e.Open()
	if h := w.Next(testapi.Type("hello"), time.Second); !contains(h["topics"], "radio.state") {
		t.Fatalf("hello topics = %v", h["topics"])
	}
	w.Send(`{"type":"subscribe","id":"s","topics":["radio.state"]}`)
	snap := w.Next(radioState, time.Second)
	rest := e.Do("GET", "/radio", "").JSON(t)
	data := snap["data"].(map[string]any)
	for k, v := range rest {
		if !reflect.DeepEqual(data[k], v) {
			t.Errorf("snapshot %s = %v, GET /radio says %v", k, data[k], v)
		}
	}

	w.Send(`{"type":"cmd","id":"c","cmd":"radio.set","args":{"frequency_hz":7074000}}`)
	if r := w.Next(testapi.Type("reply"), time.Second); r["ok"] != true {
		t.Fatalf("radio.set = %v", r)
	}
	ev := w.Next(radioState, time.Second)
	if d := ev["data"].(map[string]any); d["frequency_hz"] != 7074000.0 || len(d) != 1 || ev["seq"] != 1.0 {
		t.Errorf("after radio.set: %v, want seq 1 with frequency_hz only", ev)
	}

	e.Radio.SetTX(true) // a change from elsewhere in the daemon
	ev = w.Next(radioState, time.Second)
	if d := ev["data"].(map[string]any); d["tx"] != true || ev["seq"] != 2.0 {
		t.Errorf("after keying: %v", ev)
	}
}

func TestTXMeterRestAndTopic(t *testing.T) {
	e := testapi.New(t)
	w := e.Open()
	w.Next(testapi.Type("hello"), time.Second)
	w.Send(`{"type":"subscribe","id":"s","topics":["radio.state"]}`)
	check := func(tx bool, m rad.TXMeter, age, watts, swr, reflected any) {
		t.Helper()
		data := w.Next(radioState, time.Second)["data"].(map[string]any)
		rest := e.Do("GET", "/radio", "").JSON(t)
		want := map[string]any{
			"tx": tx, "tx_valid": m.TXValid, "tx_epoch": float64(m.Epoch), "seq": float64(m.Seq),
			"age_ms": age, "fresh": m.Fresh, "valid": watts != nil && swr != nil,
			"fwd_valid": watts != nil, "swr_valid": swr != nil,
			"fwd_unit": "W", "swr_unit": "ratio", "fwd_w": watts, "swr": swr,
		}
		if tx && m.TXValid && m.Fresh && m.BridgeValid {
			b := map[string]any{"fwd_raw": 25.0, "ref_raw": 5.0, "compensation": float64(m.Compensation), "fwd_mw": nil, "ref_mw": nil}
			if m.Compensation != 0 {
				b["fwd_mw"], b["ref_mw"] = 25.0, 1.0
			}
			want["bridge"] = b
		}
		if !reflect.DeepEqual(data["tx_meter"], want) || !reflect.DeepEqual(rest["tx_meter"], want) {
			t.Fatalf("want %v, got WebSocket %v, REST %v", want, data, rest)
		}
		if rest["tx"] != tx || rest["swr"] != swr || rest["fwd_w"] != watts || rest["ref_w"] != reflected {
			t.Fatalf("inconsistent top-level readings %v", rest)
		}
	}
	check(false, rad.TXMeter{TXValid: true}, nil, nil, nil, nil)
	m := rad.TXMeter{TXValid: true, Epoch: 1 << 34, Seq: 1}
	e.Radio.SetTXMeter(true, m)
	check(true, m, nil, nil, nil, nil)
	m.Seq++
	m.Timed, m.Fresh, m.FwdValid, m.SWRValid = true, true, true, true
	m.FwdW, m.SWR, m.RefW = 10, 1.5, 0.4
	e.Radio.SetTXMeter(true, m)
	check(true, m, 0.0, 10.0, 1.5, 0.4)
	m.Seq++
	m.SWRValid, m.FwdW = false, 0
	m.BridgeValid, m.FwdRaw, m.RefRaw, m.Compensation = true, 25, 5, 100
	m.FwdMW, m.RefMW = 25, 1
	e.Radio.SetTXMeter(true, m)
	check(true, m, 0.0, 0.0, nil, nil)
	m.Seq++
	m.Compensation, m.FwdValid = 0, false
	e.Radio.SetTXMeter(true, m)
	check(true, m, 0.0, nil, nil, nil)
	// Same sequence ages out even when no new poll arrives.
	m.AgeMs, m.Fresh, m.FwdValid, m.SWRValid = 300, false, false, false
	e.Radio.SetTXMeter(true, m)
	check(true, m, 300.0, nil, nil, nil)
	m.Seq++
	m.BridgeValid = false
	m.AgeMs, m.Fresh, m.SWRValid = 10, true, true
	e.Radio.SetTXMeter(true, m)
	check(true, m, 10.0, nil, 1.5, nil)
	m.Seq++
	m.SWRValid = false
	e.Radio.SetTXMeter(true, m)
	check(true, m, 10.0, nil, nil, nil)
	m = rad.TXMeter{Epoch: m.Epoch, Seq: m.Seq + 1}
	e.Radio.SetTXMeter(true, m)
	check(true, m, nil, nil, nil, nil)
	m.Seq++
	m.TXValid = true
	m.Epoch++
	e.Radio.SetTXMeter(true, m)
	check(true, m, nil, nil, nil, nil)
}

func contains(list any, s string) bool {
	l, _ := list.([]any)
	for _, v := range l {
		if v == s {
			return true
		}
	}
	return false
}

// /radio/settings: what radiod keeps once for the station. On a Hamlib radio
// there is no BFO (null, and refused).
func TestRadioSettings(t *testing.T) {
	e := testapi.New(t)
	r := e.Do("GET", "/radio/settings", "")
	j := r.JSON(t)
	if r.Status != 200 || j["default_profile"] != 0.0 || j["default_profile_fallback_s"] != nil ||
		j["step_hz"] != 100.0 || j["swr_limit"] != 2.5 || j["bfo_hz"] != nil || j["tx_timeout_s"] != 300.0 {
		t.Fatalf("GET /radio/settings = %d %s", r.Status, r.Body)
	}
	for _, k := range []string{"default_profile", "default_profile_fallback_s", "step_hz", "swr_limit", "bfo_hz", "tx_timeout_s"} {
		if _, ok := j[k]; !ok {
			t.Errorf("settings have no %s: %s", k, r.Body)
		}
	}

	r = e.Do("PATCH", "/radio/settings", `{"default_profile":1,"default_profile_fallback_s":300,"step_hz":500,"swr_limit":3.0}`)
	j = r.JSON(t)
	if r.Status != 200 || j["default_profile"] != 1.0 || j["default_profile_fallback_s"] != 300.0 ||
		j["step_hz"] != 500.0 || j["swr_limit"] != 3.0 {
		t.Fatalf("PATCH = %d %s", r.Status, r.Body)
	}
	if s := e.Radio.Settings(); s.SWRLimitX10 != 30 || s.DefaultProfileFallback != 300 {
		t.Errorf("the radio got %+v", s)
	}
	if j = e.Do("PATCH", "/radio/settings", `{"default_profile_fallback_s":null}`).JSON(t); j["default_profile_fallback_s"] != nil {
		t.Errorf("null fallback: %v", j)
	}
	if s := e.Radio.Settings(); s.DefaultProfileFallback != -1 {
		t.Errorf("null fallback reached the radio as %d, want -1", s.DefaultProfileFallback)
	}
}

// Every field is checked before any is applied; a refused PATCH changes nothing.
func TestRadioSettingsRefused(t *testing.T) {
	e := testapi.New(t)
	cases := map[string]string{
		`{"step_hz":250,"swr_limit":2.55}`:   "swr_limit",
		`{"step_hz":250,"swr_limit":0.9}`:    "swr_limit",
		`{"step_hz":0}`:                      "step_hz",
		`{"default_profile":2}`:              "default_profile",
		`{"default_profile_fallback_s":0}`:   "default_profile_fallback_s",
		`{"bfo_hz":40036000}`:                "bfo_hz",
		`{"tx_timeout_s":9}`:                 "tx_timeout_s",
		`{"tx_timeout_s":-1}`:                "tx_timeout_s",
		`{"tx_timeout_s":null}`:              "tx_timeout_s",
		`{"tx_power_alert_w":-1}`:            "tx_power_alert_w",
		`{"tx_power_alert_w":10001}`:         "tx_power_alert_w",
		`{"tx_power_alert_w":null}`:          "tx_power_alert_w",
		`{"default_profile":null}`:           "default_profile",
		`{"swr_limit":null}`:                 "swr_limit",
		`{"step_hz":250,"ref_threshold":25}`: "ref_threshold",
	}
	for body, field := range cases {
		r := e.Do("PATCH", "/radio/settings", body)
		j := r.JSON(t)
		errs, _ := j["errors"].(map[string]any)
		if r.Status != 422 || j["code"] != "invalid" || errs[field] == nil {
			t.Errorf("PATCH %s = %d %s, want 422 on %s", body, r.Status, r.Body, field)
		}
	}
	if s := e.Radio.Settings(); s.StepHz != 100 {
		t.Errorf("a refused PATCH changed the step to %d", s.StepHz)
	}
}

// The transmit timeout: 0 (none) or at least 10 s; the radio gets it, and
// the radio state reports a transmission it cut.
func TestRadioSettingsTxTimeout(t *testing.T) {
	e := testapi.New(t)
	for body, want := range map[string]uint32{`{"tx_timeout_s":60}`: 60, `{"tx_timeout_s":0}`: 0, `{"tx_timeout_s":10}`: 10} {
		r := e.Do("PATCH", "/radio/settings", body)
		if r.Status != 200 || r.JSON(t)["tx_timeout_s"] != float64(want) {
			t.Errorf("PATCH %s = %d %s", body, r.Status, r.Body)
		}
		if s := e.Radio.Settings(); s.TxTimeoutS != want {
			t.Errorf("PATCH %s reached the radio as %d", body, s.TxTimeoutS)
		}
	}
	if j := e.Do("GET", "/radio", "").JSON(t); j["tx_timeout"] != false {
		t.Errorf("tx_timeout before a cut = %v", j["tx_timeout"])
	}
	e.Radio.SetTxTimedOut(true)
	if j := e.Do("GET", "/radio", "").JSON(t); j["tx_timeout"] != true {
		t.Errorf("tx_timeout after a cut = %v", j["tx_timeout"])
	}
}

// The power alert's limit reaches the radio, and the state reports each alert.
func TestRadioTxAlerts(t *testing.T) {
	e := testapi.New(t)
	if j := e.Do("GET", "/radio/settings", "").JSON(t); j["tx_power_alert_w"] != 0.0 {
		t.Errorf("tx_power_alert_w = %v by default, want 0", j["tx_power_alert_w"])
	}
	for _, want := range []uint32{10, rad.TxPowerAlertMaxW, 0} {
		r := e.Do("PATCH", "/radio/settings", fmt.Sprintf(`{"tx_power_alert_w":%d}`, want))
		if r.Status != 200 || r.JSON(t)["tx_power_alert_w"] != float64(want) || e.Radio.Settings().TxPowerAlertW != want {
			t.Errorf("PATCH tx_power_alert_w %d = %d %s", want, r.Status, r.Body)
		}
	}
	for _, c := range []struct{ power, meter bool }{{false, false}, {true, false}, {false, true}} {
		e.Radio.SetTxAlerts(c.power, c.meter)
		if j := e.Do("GET", "/radio", "").JSON(t); j["power_alert"] != c.power || j["meter_alert"] != c.meter {
			t.Errorf("alerts %+v reported as %v, %v", c, j["power_alert"], j["meter_alert"])
		}
	}
}

// On an sBitx the BFO is reported and can be set.
func TestRadioSettingsBfo(t *testing.T) {
	e := testapi.New(t)
	e.Radio.UseSBitx()
	if j := e.Do("GET", "/radio/settings", "").JSON(t); j["bfo_hz"] != 40035000.0 {
		t.Fatalf("sBitx BFO = %v", j["bfo_hz"])
	}
	r := e.Do("PATCH", "/radio/settings", `{"bfo_hz":40036000}`)
	if r.Status != 200 || r.JSON(t)["bfo_hz"] != 40036000.0 {
		t.Errorf("PATCH bfo_hz = %d %s", r.Status, r.Body)
	}
}

// Profiles no longer carry station-wide values, and refuse them with a
// pointer to /radio/settings (PATCH and radio.set alike).
func TestProfilesWithoutStationSettings(t *testing.T) {
	e := testapi.New(t)
	p := e.Do("GET", "/radio/profiles/0", "").JSON(t)
	for _, k := range []string{"step_hz", "bfo_hz", "ref_threshold", "timeout_s", "name", "tone_hz"} {
		if _, has := p[k]; has {
			t.Errorf("profile has %s: %v", k, p)
		}
	}
	r := e.Do("PATCH", "/radio/profiles/0", `{"power":20,"step_hz":500}`)
	j := r.JSON(t)
	errs, _ := j["errors"].(map[string]any)
	if r.Status != 422 || !strings.Contains(fmt.Sprint(errs["step_hz"]), "/radio/settings") {
		t.Errorf("PATCH profile step_hz = %d %s", r.Status, r.Body)
	}
	if prof := e.Do("GET", "/radio/profiles/0", "").JSON(t); prof["power"] != 10.0 {
		t.Errorf("a refused PATCH changed power to %v", prof["power"])
	}
	if rep := e.Cmd("radio.set", `{"bfo_hz":40036000}`); rep["ok"] != false {
		t.Errorf("radio.set bfo_hz = %v", rep)
	}
}

func TestProfileNullRejectedBeforeWriting(t *testing.T) {
	e := testapi.New(t)
	old, _ := e.Radio.Profile(0)
	for _, field := range []string{"frequency_hz", "mode", "power", "volume", "digital_voice", "noise_reduction", "profile"} {
		raw := fmt.Sprintf(`{"filter_width_hz":2400,"%s":null}`, field)
		if r := e.Do("PATCH", "/radio/profiles/0", raw); r.Status != 422 {
			t.Errorf("%s returned %d", field, r.Status)
		}
		if m := e.Cmd("radio.set", raw); m["ok"] != false {
			t.Errorf("radio.set %s = %v", field, m)
		}
		if got, _ := e.Radio.Profile(0); got != old {
			t.Fatalf("%s changed profile to %+v", field, got)
		}
	}
}
