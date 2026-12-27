package ale_test

import (
	"math"
	"testing"
	"time"

	rad "github.com/Rhizomatica/hermes-radio-daemon/api/cgo/radio"
	"github.com/Rhizomatica/hermes-radio-daemon/api/internal/testapi"
)

func running(e *testapi.Env) {
	e.Radio.SetAle(rad.AleState{Running: true, Mode: "monitor", State: "OFF", Self: "BOB",
		FrequencyHz: 7050000, USB: true, Channels: 2, Owner: "none"})
}

func errCode(r map[string]any) any {
	if e, ok := r["error"].(map[string]any); ok {
		return e["code"]
	}
	return nil
}

// Without ALE in radiod: the state says so, the actions are not_running.
func TestNotRunning(t *testing.T) {
	e := testapi.New(t)
	r := e.Do("GET", "/ale", "")
	if r.Status != 200 || r.JSON(t)["running"] != false || r.JSON(t)["state"] != "OFF" {
		t.Fatalf("GET /ale = %d %s", r.Status, r.Body)
	}
	if r := e.Do("POST", "/ale/start", `{"mode":"listen"}`); r.Status != 503 {
		t.Fatalf("start = %d %s, want 503", r.Status, r.Body)
	}
	if r := e.Cmd("ale.call", `{"to":"SAM"}`); errCode(r) != "not_supported" {
		t.Fatalf("ale.call = %v", r)
	}
	if r := e.Do("GET", "/ale/events", ""); r.Status != 200 {
		t.Fatalf("events = %d %s", r.Status, r.Body)
	}
}

func TestStartCallStop(t *testing.T) {
	e := testapi.New(t)
	running(e)
	if r := e.Do("POST", "/ale/call", `{"to":"SAM"}`); r.Status != 503 {
		t.Fatalf("call in monitor mode = %d %s, want 503", r.Status, r.Body)
	}
	r := e.Do("POST", "/ale/start", `{"mode":"scan"}`)
	if r.Status != 200 || r.JSON(t)["state"] != "SCANNING" || r.JSON(t)["owner"] != "ale" {
		t.Fatalf("start = %d %s", r.Status, r.Body)
	}
	if r := e.Cmd("ale.call", `{"to":"SAM","amd":"QSY 7102"}`); r["ok"] != true {
		t.Fatalf("ale.call = %v", r)
	}
	if r := e.Cmd("ale.call", `{"to":"SAM"}`); errCode(r) != "busy" {
		t.Fatalf("second call = %v, want busy", r)
	}
	if r := e.Do("POST", "/ale/terminate", ""); r.Status != 200 || r.JSON(t)["state"] != "SCANNING" {
		t.Fatalf("cancel outgoing call = %d %s", r.Status, r.Body)
	}
	if r := e.Do("POST", "/ale/terminate", ""); r.Status != 409 {
		t.Fatalf("terminate while idle = %d, want 409", r.Status)
	}
	r = e.Do("POST", "/ale/stop", "")
	if r.Status != 200 || r.JSON(t)["mode"] != "monitor" || r.JSON(t)["owner"] != "none" {
		t.Fatalf("stop = %d %s", r.Status, r.Body)
	}
}

// Validated in full before anything reaches radiod.
func TestValidation(t *testing.T) {
	e := testapi.New(t)
	running(e)
	for _, c := range []struct{ path, body string }{
		{"/ale/start", `{"mode":"sweep"}`},
		{"/ale/start", `{}`},
		{"/ale/call", `{"to":"sam"}`},
		{"/ale/call", `{"to":"ABCDEFGHIJKLMNOP"}`},
		{"/ale/call", `{"to":"SAM","amd":"lower case"}`},
		{"/ale/call", `{"to":"SAM","extra":1}`},
	} {
		if r := e.Do("POST", c.path, c.body); r.Status != 422 && r.Status != 400 {
			t.Errorf("POST %s %s = %d %s, want 422", c.path, c.body, r.Status, r.Body)
		}
	}
	if r := e.Cmd("ale.start", `{"mode":"sweep"}`); errCode(r) != "out_of_range" {
		t.Errorf("ale.start sweep = %v", r)
	}
	if r := e.Cmd("ale.call", `{}`); errCode(r) != "missing_arg" {
		t.Errorf("ale.call {} = %v", r)
	}
	if st := e.Radio.AleState(); st.Mode != "monitor" {
		t.Errorf("a refused action changed the state: %+v", st)
	}
}

func TestEventsAndTopics(t *testing.T) {
	e := testapi.New(t)
	running(e)
	e.Radio.AddAleEvent(rad.AleEvent{Kind: "word", Peer: "SAM", Combined: 4, Preamble: "TO", Unanimous: 41})
	e.Radio.AddAleEvent(rad.AleEvent{Kind: "linked", Peer: "SAM"})

	r := e.Do("GET", "/ale/events?limit=1", "")
	page := r.JSON(t)
	data, _ := page["data"].([]any)
	if r.Status != 200 || len(data) != 1 || page["next_cursor"] == nil {
		t.Fatalf("events page = %d %s", r.Status, r.Body)
	}
	first := data[0].(map[string]any)
	if first["kind"] != "word" || first["receiver"] != "combining" || first["combined"] != 4.0 || first["preamble"] != "TO" {
		t.Fatalf("word event = %v", first)
	}

	w := e.Open()
	w.Send(`{"type":"subscribe","id":"s","topics":["ale.state","ale.events"]}`)
	isState := func(m map[string]any) bool { return m["type"] == "event" && m["topic"] == "ale.state" }
	isEv := func(m map[string]any) bool { return m["type"] == "event" && m["topic"] == "ale.events" }
	if s := w.Next(isState, time.Second); s["data"].(map[string]any)["self"] != "BOB" {
		t.Fatalf("ale.state snapshot = %v", s)
	}
	w.Next(isEv, time.Second)
	w.Next(isEv, time.Second)
	e.Radio.AddAleEvent(rad.AleEvent{Kind: "amd", Peer: "SAM", Text: "HELLO"})
	if ev := w.Next(isEv, 2*time.Second); ev["data"].(map[string]any)["text"] != "HELLO" {
		t.Fatalf("live event = %v", ev)
	}
}

// A call waiting for the operator is call_waiting in the state, whichever
// generation it is (2G waits in HANDSHAKE, which is not only for that), and
// the topic carries it.
func TestCallWaiting(t *testing.T) {
	e := testapi.New(t)
	running(e)
	if st := e.Do("GET", "/ale", "").JSON(t); st["call_waiting"] != false {
		t.Fatalf("no call: call_waiting = %v", st["call_waiting"])
	}
	w := e.Open()
	w.Send(`{"type":"subscribe","id":"s","topics":["ale.state"]}`)
	isState := func(m map[string]any) bool { return m["type"] == "event" && m["topic"] == "ale.state" }
	w.Next(isState, time.Second)
	e.Radio.SetAle(rad.AleState{Running: true, Mode: "scan", State: "HANDSHAKE", Self: "BOB", Peer: "SAM",
		FrequencyHz: 7050000, USB: true, Channels: 2, Owner: "ale", CallWaiting: true})
	if ev := w.Next(isState, 2*time.Second); ev["data"].(map[string]any)["call_waiting"] != true {
		t.Fatalf("ale.state with a call = %v", ev)
	}
	r := e.Cmd("ale.accept", "")
	if d, ok := r["data"].(map[string]any); !ok || d["call_waiting"] != false || d["state"] != "LINKED" {
		t.Fatalf("ale.accept = %v", r)
	}
}

// A sounding is TIS unless asked for TWAS ("here, but not taking calls");
// another station's sounding is an event with its votes.
func TestSoundingTisAndTwas(t *testing.T) {
	e := testapi.New(t)
	running(e)
	if r := e.Do("POST", "/ale/start", `{"mode":"listen"}`); r.Status != 200 {
		t.Fatalf("start = %d %s", r.Status, r.Body)
	}
	if r := e.Do("POST", "/ale/sound", ""); r.Status != 200 {
		t.Fatalf("sound = %d %s", r.Status, r.Body)
	}
	if r := e.Do("POST", "/ale/sound", `{"twas":true}`); r.Status != 200 {
		t.Fatalf("sound twas = %d %s", r.Status, r.Body)
	}
	if r := e.Cmd("ale.sound", `{"twas":true}`); r["ok"] != true {
		t.Fatalf("ale.sound = %v", r)
	}
	if r := e.Do("POST", "/ale/sound", `{"twas":"yes"}`); r.Status != 422 {
		t.Fatalf("sound with a bad twas = %d, want 422", r.Status)
	}
	if got := e.Radio.AleSounds(); len(got) != 3 || got[0] || !got[1] || !got[2] {
		t.Fatalf("soundings = %v, want TIS, TWAS, TWAS", got)
	}

	e.Radio.AddAleEvent(rad.AleEvent{Kind: "sounding", Peer: "B0AH", Text: "TWAS", FrequencyHz: 7050000, Unanimous: 47})
	r := e.Do("GET", "/ale/events", "")
	data, _ := r.JSON(t)["data"].([]any)
	if len(data) != 1 {
		t.Fatalf("events = %s", r.Body)
	}
	ev := data[0].(map[string]any)
	if ev["kind"] != "sounding" || ev["peer"] != "B0AH" || ev["text"] != "TWAS" || ev["unanimous"] != 47.0 ||
		ev["frequency_hz"] != 7050000.0 || ev["receiver"] != nil {
		t.Fatalf("sounding event = %v", ev)
	}
}

// A call's handoff becomes a token at the front of its AMD.
func TestCallHandoffTokens(t *testing.T) {
	e := testapi.New(t)
	running(e)
	for _, c := range []struct{ body, amd string }{
		{`{"to":"SAM","handoff":"data"}`, "^D"},
		{`{"to":"SAM","handoff":"voice"}`, "^V:SSB"},
		{`{"to":"SAM","handoff":"voice","voice_mode":"rade","amd":"QSY 7102"}`, "^V:RADE QSY 7102"},
		{`{"to":"SAM","amd":"HELLO"}`, "HELLO"},
	} {
		if r := e.Do("POST", "/ale/start", `{"mode":"listen"}`); r.Status != 200 {
			t.Fatalf("start = %d %s", r.Status, r.Body)
		}
		if r := e.Do("POST", "/ale/call", c.body); r.Status != 200 {
			t.Fatalf("call %s = %d %s", c.body, r.Status, r.Body)
		}
		if got := e.Radio.AleLastAmd(); got != c.amd {
			t.Errorf("call %s sent AMD %q, want %q", c.body, got, c.amd)
		}
		if r := e.Do("POST", "/ale/stop", ""); r.Status != 200 {
			t.Fatalf("stop = %d %s", r.Status, r.Body)
		}
	}
	for _, body := range []string{
		`{"to":"SAM","handoff":"fax"}`,
		`{"to":"SAM","handoff":"voice","voice_mode":"am"}`,
		`{"to":"SAM","handoff":"voice","amd":"^D"}`,
		`{"to":"SAM","handoff":"data","amd":"^V:RADE"}`,
		`{"to":"SAM","voice_mode":"rade"}`,
	} {
		if r := e.Do("POST", "/ale/call", body); r.Status != 422 {
			t.Errorf("call %s = %d, want 422", body, r.Status)
		}
	}
}

// A call or a sounding says its generation, or leaves it to the station's
// ale:generation; the state and events say theirs.
func TestGeneration(t *testing.T) {
	e := testapi.New(t)
	running(e)
	for _, c := range []struct{ body, gen string }{
		{`{"to":"SAM","handoff":"data","generation":"4g"}`, "4g"},
		{`{"to":"SAM","generation":"2g"}`, "2g"},
		{`{"to":"SAM"}`, ""},
	} {
		if r := e.Do("POST", "/ale/start", `{"mode":"listen"}`); r.Status != 200 {
			t.Fatalf("start = %d %s", r.Status, r.Body)
		}
		if r := e.Do("POST", "/ale/call", c.body); r.Status != 200 {
			t.Fatalf("call %s = %d %s", c.body, r.Status, r.Body)
		}
		if got := e.Radio.AleLastGeneration(); got != c.gen {
			t.Errorf("call %s asked for %q, want %q", c.body, got, c.gen)
		}
		if r := e.Do("POST", "/ale/stop", ""); r.Status != 200 {
			t.Fatalf("stop = %d %s", r.Status, r.Body)
		}
	}
	for _, body := range []string{`{"to":"SAM","generation":"3g"}`, `{"to":"SAM","generation":4}`} {
		if r := e.Do("POST", "/ale/call", body); r.Status != 422 {
			t.Errorf("call %s = %d, want 422", body, r.Status)
		}
	}
	if r := e.Do("POST", "/ale/start", `{"mode":"listen"}`); r.Status != 200 {
		t.Fatalf("start = %d %s", r.Status, r.Body)
	}
	if r := e.Cmd("ale.sound", `{"generation":"4g"}`); r["ok"] != true {
		t.Fatalf("ale.sound 4g = %v", r)
	}
	if r := e.Do("POST", "/ale/sound", `{"generation":"5g"}`); r.Status != 422 {
		t.Errorf("sound 5g = %d, want 422", r.Status)
	}
	r := e.Do("GET", "/ale", "")
	if st := r.JSON(t); r.Status != 200 || st["generation"] != "2g" || st["calls_generation"] != "2g" {
		t.Errorf("state = %d %s", r.Status, r.Body)
	}
}

// A 4G call or sounding may say its waveform, or leave it to the station's
// ale:wale_waveform; a 2G one has none.
func TestWaveform(t *testing.T) {
	e := testapi.New(t)
	running(e)
	for _, c := range []struct{ body, wf string }{
		{`{"to":"SAM","generation":"4g","waveform":"fast"}`, "fast"},
		{`{"to":"SAM","generation":"4g","waveform":"deep"}`, "deep"},
		{`{"to":"SAM","generation":"4g","waveform":"auto"}`, "auto"},
		{`{"to":"SAM","generation":"4g"}`, ""},
	} {
		if r := e.Do("POST", "/ale/start", `{"mode":"listen"}`); r.Status != 200 {
			t.Fatalf("start = %d %s", r.Status, r.Body)
		}
		if r := e.Do("POST", "/ale/call", c.body); r.Status != 200 {
			t.Fatalf("call %s = %d %s", c.body, r.Status, r.Body)
		}
		if got := e.Radio.AleLastWaveform(); got != c.wf {
			t.Errorf("call %s asked for %q, want %q", c.body, got, c.wf)
		}
		if r := e.Do("POST", "/ale/stop", ""); r.Status != 200 {
			t.Fatalf("stop = %d %s", r.Status, r.Body)
		}
	}
	// not a waveform; a waveform for a 2G call, said or ale:generation's
	for _, body := range []string{
		`{"to":"SAM","generation":"4g","waveform":"slow"}`,
		`{"to":"SAM","generation":"2g","waveform":"fast"}`,
		`{"to":"SAM","waveform":"fast"}`,
	} {
		if r := e.Do("POST", "/ale/call", body); r.Status != 422 {
			t.Errorf("call %s = %d, want 422", body, r.Status)
		}
	}
	if r := e.Do("POST", "/ale/sound", `{"waveform":"fast"}`); r.Status != 422 {
		t.Errorf("2G sound with a waveform = %d, want 422", r.Status)
	}
	// with ale:generation 4g, a call that does not say is 4G: its waveform goes
	e.Radio.SetAle(rad.AleState{Running: true, Mode: "listen", State: "IDLE", Self: "BOB",
		FrequencyHz: 7050000, USB: true, Channels: 2, Owner: "ale", CallsGeneration: "4g"})
	if r := e.Cmd("ale.sound", `{"waveform":"fast"}`); r["ok"] != true {
		t.Fatalf("ale.sound fast = %v", r)
	}
	if got := e.Radio.AleLastWaveform(); got != "fast" {
		t.Errorf("sound asked for %q, want fast", got)
	}
	if r := e.Do("POST", "/ale/call", `{"to":"SAM","waveform":"deep"}`); r.Status != 200 {
		t.Fatalf("call = %d %s", r.Status, r.Body)
	}
	if got := e.Radio.AleLastWaveform(); got != "deep" {
		t.Errorf("call asked for %q, want deep", got)
	}
}

func TestSessionGuardsAndReadiness(t *testing.T) {
	e := testapi.New(t)
	st := rad.AleState{Running: true, Mode: "listen", State: "HANDSHAKE", Peer: "SAM", CallWaiting: true,
		Call: rad.AleSession{ID: 91, Incoming: true, Peer: "SAM", Generation: "2g", Service: "voice", VoiceMode: "rade", StartedMs: 1000}}
	e.Radio.SetAle(st)
	s := e.Do("GET", "/ale", "").JSON(t)
	if c := s["call"].(map[string]any); c["phase"] != "ringing" || c["id"] != "91" || s["voice_ready"] != false || s["rade_snr_db"] != nil {
		t.Fatalf("incoming %v", s)
	}
	for _, x := range []string{"null", `"0"`, `""`, `"091"`, "91"} {
		if r := e.Do("POST", "/ale/accept", `{"call_id":`+x+`}`); r.Status != 422 {
			t.Fatalf("invalid ID %s: %d %s", x, r.Status, r.Body)
		}
	}
	if r := e.Do("POST", "/ale/reject", `{"call_id":"90"}`); r.Status != 409 {
		t.Fatalf("stale reject: %d %s", r.Status, r.Body)
	}
	if r := e.Cmd("ale.accept", `{"call_id":"91"}`); r["ok"] != true {
		t.Fatalf("accept: %v", r)
	}
	st.State, st.CallWaiting, st.VoiceReady, st.Call.LinkedMs = "LINKED", false, true, 2000
	e.Radio.SetAle(st)
	s = e.Do("GET", "/ale", "").JSON(t)
	if s["voice_ready"] != true || s["rade_sync"] != false || s["rade_snr_db"] != nil {
		t.Fatalf("ready without sync %v", s)
	}
	st.RadeSync, st.RadeSNRdB = true, -1.5
	e.Radio.SetAle(st)
	s = e.Do("GET", "/ale", "").JSON(t)
	if s["rade_snr_db"] != -1.5 || s["rade_sync"] != true {
		t.Fatalf("SNR %v", s)
	}
	if r := e.Cmd("ale.terminate", `{"call_id":"90"}`); errCode(r) != "busy" {
		t.Fatalf("stale hangup %v", r)
	}
	if r := e.Do("POST", "/ale/terminate", `{"call_id":"91"}`); r.Status != 200 {
		t.Fatalf("hangup %d %s", r.Status, r.Body)
	}
}

func TestRank(t *testing.T) {
	e := testapi.New(t)
	running(e)
	if r := e.Cmd("ale.rank", `{"to":"SAM"}`); errCode(r) != "not_supported" {
		t.Fatalf("monitor %v", r)
	}
	e.Cmd("ale.start", `{"mode":"listen"}`)
	for _, invalid := range []string{`{}`, `{"to":"bad"}`, `{"to":"SAM","waveform":"unknown"}`, `{"to":"SAM","ptt":true}`} {
		if r := e.Cmd("ale.rank", invalid); r["ok"] != false {
			t.Fatalf("accepted %s", invalid)
		}
	}
	r := e.Cmd("ale.rank", `{"to":"SAM","waveform":"deep"}`)
	p, _ := r["data"].(map[string]any)
	if p["to"] != "SAM" || p["mapped"] != false || p["waveform"] != "deep" || e.Radio.AleState().Call.ID != 0 {
		t.Fatalf("preview %v", r)
	}
}

func TestWaleSetup(t *testing.T) {
	e := testapi.New(t)
	st := rad.AleState{Running: true, Mode: "scan", State: "TERMINATING", Generation: "4g",
		Call: rad.AleSession{ID: 67, Generation: "4g", Peer: "SAM", WaleWaveform: "deep", WaleAttempt: 2, WaleChannels: 3}}
	read := func() map[string]any {
		t.Helper()
		e.Radio.SetAle(st)
		return e.Do("GET", "/ale", "").JSON(t)["call"].(map[string]any)
	}
	// A timeout termination ends only this attempt. A cancellation
	// ends the entire call and disables the operator's cancel control.
	c := read()
	w := c["wale"].(map[string]any)
	if c["phase"] != "calling" || w["attempt"] != 2.0 || w["channels"] != 3.0 || w["rx_snr_db"] != nil || w["peer_snr_db"] != nil {
		t.Fatalf("retry %v", c)
	}
	st.Ending = true
	if c := read(); c["phase"] != "ending" {
		t.Fatalf("cancel %v", c)
	}
	st.Ending, st.State, st.Call.LinkedMs = false, "LINKED", 1000
	st.Call.WaleRXValid, st.Call.WaleRXDB = true, -2.5
	st.Call.WalePeerValid, st.Call.WalePeerDB = true, 0
	w = read()["wale"].(map[string]any)
	if w["rx_snr_db"] != -2.5 || w["peer_snr_db"] != 0.0 {
		t.Fatalf("setup SNR %v", w)
	}
	st.Call.Incoming = true
	st.Call.WaleRXDB = float32(math.NaN())
	w = read()["wale"].(map[string]any)
	if w["attempt"] != nil || w["channels"] != nil || w["rx_snr_db"] != nil || w["peer_snr_db"] != nil {
		t.Fatalf("incoming %v", w)
	}
	st.Call.Generation = "2g"
	if c := read(); c["wale"] != nil {
		t.Fatalf("2G %v", c)
	}
}

func TestWebRTCIsNotAVoiceMode(t *testing.T) {
	e := testapi.New(t)
	running(e)
	if r := e.Do("POST", "/ale/call", `{"to":"SAM","handoff":"voice","voice_mode":"webrtc"}`); r.Status != 422 {
		t.Fatalf("unexpected result %d %s", r.Status, r.Body)
	}
}

func TestLQAExchange(t *testing.T) {
	e := testapi.New(t)
	running(e)
	e.Cmd("ale.start", `{"mode":"listen"}`)
	for _, body := range []string{
		`{}`,
		`{"to":"bad"}`,
		`{"to":"SAM","waveform":"slow"}`,
		`{"to":"SAM","amd":"HI"}`,
		`{"to":"SAM","handoff":"data"}`,
		`{"to":"SAM","channels":[]}`,
		`{"to":"SAM","channels":null}`,
		`{"to":"SAM","channels":[7050000,7050000]}`,
		`{"to":"SAM","channels":[0]}`,
		`{"to":"SAM","channels":[-1]}`,
		`{"to":"SAM","channels":[4294967296]}`,
		`{"to":"SAM","channels":[7050000,7060000]}`,
	} {
		if r := e.Cmd("ale.lqa_exchange", body); r["ok"] != false || e.Radio.AleState().Call.ID != 0 {
			t.Fatalf("invalid request %s: %v", body, r)
		}
	}
	r := e.Cmd("ale.lqa_exchange", `{"to":"SAM","waveform":"auto","channels":[7050000]}`)
	c := e.Radio.AleState().Call
	if r["ok"] != true || c.Service != "lqa" || c.WaleWaveform != "deep" || e.Radio.AleLastWaveform() != "auto" {
		t.Fatalf("exchange %v", r)
	}
	e.Cmd("ale.stop", `{}`)
	e.Cmd("ale.start", `{"mode":"listen"}`)
	if r := e.Do("POST", "/ale/lqa-exchange", `{"to":"SAM"}`); r.Status != 200 {
		t.Fatalf("REST %d %s", r.Status, r.Body)
	}
}
