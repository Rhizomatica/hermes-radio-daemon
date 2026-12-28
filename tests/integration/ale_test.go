package integration

import (
	"os"
	"strings"
	"testing"
	"time"
)

// The API can report listen even when the Hamlib bridge was never
// started. Check the actual media threads with no other audio consumer.
func TestALEAloneStartsAudio(t *testing.T) {
	d := startDaemon(t, daemonOpts{core: []string{
		"log_level = info", "capture_device = null", "playback_device = null",
		"[ale]", "enable_ale = 1", "self_address = AB1CDE4", "start = listen",
		"generation = 2g",
	}})
	if strings.Contains(d.Log(), "built without ALE") {
		t.Skip("daemon built without PC-ALE")
	}
	for _, want := range []string{"listening as AB1CDE4", "[media] capture null", "[media] playback null"} {
		if !waitLog(t, d, want) {
			t.Fatalf("missing %q in daemon log\n%s", want, d.Log())
		}
	}
}

// An observer closing a browser tab must never issue an operator's PTT off.
func TestALEListenerSurvivesWebSocketClose(t *testing.T) {
	needGoAPI(t)
	d := startAPIDaemon(t, "log_level = info", "capture_device = null", "playback_device = null", "[ale]", "enable_ale = 1", "start = listen", "self_address = AB1CDE4", "generation = 2g", "lqa_file = "+t.TempDir()+"/test.dat")
	if strings.Contains(d.Log(), "built without ALE") {
		t.Skip("daemon built without PC-ALE")
	}
	token := setupAPI(t, d)
	// The API can accept requests before the ALE worker publishes its
	// first state. Wait only at startup, never after closing the socket.
	var state map[string]any
	listening := func() bool {
		state = callAuth(t, "GET", apiBase(d)+"/ale", "", token).body
		return state["mode"] == "listen" && state["owner"] == "ale"
	}
	if !eventually(5*time.Second, listening) {
		t.Fatalf("ALE did not start listening, got %v\n%s", state, d.Log())
	}
	ws, _, err := wsDialAuth(strings.TrimSuffix(d.WSURL, "/")+"/api/v2/ws", "hermes.v1", token)
	if err != nil {
		t.Fatal(err)
	}
	if readFrame(t, ws, 5*time.Second)["type"] != "hello" {
		t.Fatal("no hello")
	}
	ws.Close()
	// Allow the worker to process any stop requested on disconnect.
	time.Sleep(500 * time.Millisecond)
	if !listening() {
		t.Fatalf("expected ALE listening after disconnect, got %v", state)
	}
}

func TestALECallIdentityAndHistory(t *testing.T) {
	needGoAPI(t)
	dir := t.TempDir()
	if err := os.WriteFile(dir+"/addresses", []byte("AB1CDE4 1\nXY2ZA 2\n"), 0600); err != nil {
		t.Fatal(err)
	}
	d := startAPIDaemon(t, "log_level = info", "capture_device = null", "playback_device = null", "[ale]", "enable_ale = 1", "start = listen", "self_address = AB1CDE4", "generation = 2g", "wale_address_file = "+dir+"/addresses", "lqa_file = "+dir+"/test.dat")
	if strings.Contains(d.Log(), "built without ALE") {
		t.Skip("daemon built without PC-ALE")
	}
	token := setupAPI(t, d)
	request := func(method, path, body string, status int) map[string]any {
		t.Helper()
		r := callAuth(t, method, apiBase(d)+"/ale"+path, body, token)
		if r.status != status {
			t.Fatalf("%s %s got %d %v\n%s", method, path, r.status, r.body, d.Log())
		}
		return r.body
	}
	var previous string
	for _, tc := range []struct{ peer, gen string }{{"XY2ZA", "4g"}, {"XY2ZB", "2g"}} {
		st := request("POST", "/call", `{"to":"`+tc.peer+`","generation":"auto","handoff":"voice","voice_mode":"rade"}`, 200)
		c, ok := st["call"].(map[string]any)
		if !ok || c["generation"] != tc.gen || c["peer"] != tc.peer || c["voice_mode"] != "rade" || st["voice_ready"] != false || st["rade_snr_db"] != nil {
			t.Fatalf("placing call: %v", st)
		}
		id, _ := c["id"].(string)
		if id == "" || id == previous {
			t.Fatalf("bad call ID %q", id)
		}
		request("POST", "/terminate", `{"call_id":"1"}`, 409)
		if cur := request("GET", "", "", 200)["call"]; cur == nil || cur.(map[string]any)["id"] != id {
			t.Fatalf("lost current call %v", cur)
		}
		reason := "ale.stop"
		if tc.gen == "2g" {
			reason = "cancelled"
			st = request("POST", "/terminate", `{"call_id":"`+id+`"}`, 200)
			if st["call"] != nil || st["mode"] != "listen" {
				t.Fatalf("after cancel %v", st)
			}
		}
		request("POST", "/stop", "", 200)
		page := request("GET", "/calls", "", 200)
		calls, _ := page["data"].([]any)
		if len(calls) == 0 || calls[0].(map[string]any)["id"] != id || calls[0].(map[string]any)["reason"] != reason {
			t.Fatalf("history: %v", page)
		}
		previous = id
		request("POST", "/start", `{"mode":"listen"}`, 200)
	}
}

// Exercise the real worker and audio queue with Hamlib dummy and null ALSA.
// Cancelling a probe must release PTT and the entire multi-channel call.
func TestALECancel4GScan(t *testing.T) {
	needGoAPI(t)
	dir := t.TempDir()
	for file, contents := range map[string]string{
		"addresses": "AB1CDE4 1\nXY2ZA 2\n",
		"channels":  "7050000 LSB\n7060000 LSB\n",
	} {
		if err := os.WriteFile(dir+"/"+file, []byte(contents), 0600); err != nil {
			t.Fatal(err)
		}
	}
	// Use the station's normal scan dwell. An unpaced null source can fill
	// the ring before the worker gets a post-settling observation at 300 ms.
	d := startAPIDaemon(t, "log_level = info", "capture_device = null", "playback_device = null",
		"[ale]", "enable_ale = 1", "start = scan", "self_address = AB1CDE4", "generation = 4g",
		"wale_response_ms = 1000", "wale_waveform = auto",
		"channel_file = "+dir+"/channels", "wale_address_file = "+dir+"/addresses", "lqa_file = "+dir+"/test.dat")
	if strings.Contains(d.Log(), "built without ALE") {
		t.Skip("daemon built without PC-ALE")
	}
	token := setupAPI(t, d)
	request := func(method, path, body string) map[string]any {
		t.Helper()
		r := callAuth(t, method, apiBase(d)+"/ale"+path, body, token)
		if r.status != 200 {
			t.Fatalf("%s %s got %d %v\n%s", method, path, r.status, r.body, d.Log())
		}
		return r.body
	}
	st := request("POST", "/call", `{"to":"XY2ZA","generation":"4g","waveform":"fast","handoff":"data"}`)
	c, _ := st["call"].(map[string]any)
	id, _ := c["id"].(string)
	w, _ := c["wale"].(map[string]any)
	if id == "" || st["channels"] != float64(2) || w["waveform"] != "fast" || w["attempt"] != 1.0 || w["channels"] != 2.0 {
		t.Fatalf("scan call %v", st)
	}
	wait := func(state string) {
		t.Helper()
		// Null audio can drain slowly on a loaded test host.
		for end := time.Now().Add(16 * time.Second); time.Now().Before(end); {
			st = request("GET", "", "")
			if st["state"] == state {
				return
			}
			time.Sleep(20 * time.Millisecond)
		}
		t.Fatalf("wanted %s, got %v\n%s", state, st, d.Log())
	}
	wait("CALLING")
	if st["transmitting"] != true {
		t.Fatalf("not sending probe %v", st)
	}
	request("POST", "/terminate", `{"call_id":"`+id+`"}`)
	wait("SCANNING")
	if st["call"] != nil || st["transmitting"] != false || st["mode"] != "scan" {
		t.Fatalf("after cancellation %v", st)
	}
	page := request("GET", "/calls", "")
	calls, _ := page["data"].([]any)
	if len(calls) != 1 || calls[0].(map[string]any)["id"] != id || calls[0].(map[string]any)["reason"] != "cancelled" {
		t.Fatalf("history %v", page)
	}
	w, _ = calls[0].(map[string]any)["wale"].(map[string]any)
	if w["waveform"] != "fast" || w["attempt"] != 1.0 || w["rx_snr_db"] != nil || w["peer_snr_db"] != nil {
		t.Fatalf("setup history %v", w)
	}

	// With no peer, the first attempt times out. Its termination must
	// leave the call cancellable, with one ID across both frequencies.
	request("POST", "/call", `{"to":"XY2ZA","generation":"4g","waveform":"fast","handoff":"data"}`)
	wait("TERMINATING")
	first := st["call"].(map[string]any)
	if first["phase"] != "calling" || first["id"] == id {
		t.Fatalf("first timeout %v", st)
	}
	wait("CALLING")
	second := st["call"].(map[string]any)
	w = second["wale"].(map[string]any)
	if first["id"] != second["id"] || first["frequency_hz"] == second["frequency_hz"] || w["attempt"] != 2.0 {
		t.Fatalf("channel retry %v -> %v", first, second)
	}
	request("POST", "/terminate", `{"call_id":"`+second["id"].(string)+`"}`)
	wait("SCANNING")
	calls = request("GET", "/calls", "")["data"].([]any)
	if len(calls) != 2 || calls[0].(map[string]any)["reason"] != "cancelled" {
		t.Fatalf("history after retry %v", calls)
	}

	// A preview is receive-only. The unanswered first channel drops
	// behind the cancelled one, and that order survives a link restart.
	ws, _, err := wsDialAuth(strings.TrimSuffix(d.WSURL, "/")+"/api/v2/ws", "hermes.v1", token)
	if err != nil {
		t.Fatal(err)
	}
	defer ws.Close()
	readFrame(t, ws, 5*time.Second)
	preview := func() []any {
		t.Helper()
		reply := v1cmd(t, ws, "rank", `{"type":"cmd","id":"rank","cmd":"ale.rank","args":{"to":"XY2ZA","waveform":"fast"}}`)
		plan, _ := reply["data"].(map[string]any)
		rows, _ := plan["channels"].([]any)
		if plan["mapped"] != true || len(rows) != 2 || plan["waveform"] != "fast" {
			t.Fatalf("bad preview %v", reply)
		}
		top, bottom := rows[0].(map[string]any), rows[1].(map[string]any)
		if top["quality"] != "unknown" || top["frequency_hz"] != second["frequency_hz"] ||
			bottom["quality"] != "unanswered" || bottom["unanswered_at"] == nil || bottom["rx_snr_db"] != nil {
			t.Fatalf("unexpected ranking %v", rows)
		}
		if cur := request("GET", "", ""); cur["call"] != nil || cur["transmitting"] != false || cur["state"] != "SCANNING" {
			t.Fatalf("preview changed the station %v", cur)
		}
		return rows
	}
	preview()
	request("POST", "/stop", "")
	restart := time.Now().Truncate(time.Millisecond)
	request("POST", "/start", `{"mode":"scan"}`)
	// No persisted RF levels. The scanner gathers new observations even
	// on Hamlib backends which do not supply a signal-strength reading.
	var rows []any
	if !eventually(12*time.Second, func() bool {
		time.Sleep(150 * time.Millisecond)
		rows = preview()
		ready := true
		for _, row := range rows {
			q := row.(map[string]any)
			for _, key := range []string{"observed_at", "noise_at"} {
				if stamp, ok := q[key].(string); ok {
					when, err := time.Parse(time.RFC3339Nano, stamp)
					if err != nil || when.Before(restart) {
						t.Fatalf("stale %s after restart %v", key, q)
					}
				}
			}
			if q["dwells"] == 0.0 {
				if q["occupancy_pct"] != nil || q["noise_db"] != nil {
					t.Fatalf("measurements without observations %v", q)
				}
				ready = false
				continue
			}
			if q["observed_at"] == nil || q["occupancy_pct"] == nil {
				t.Fatalf("missing occupancy metadata %v", q)
			}
			if q["noise_db"] != nil && (q["noise_unit"] != "dB_S9" || q["noise_at"] == nil) {
				t.Fatalf("missing Hamlib meter metadata %v", q)
			}
		}
		return ready
	}) {
		t.Fatalf("missing scan observations %v", rows)
	}

	// An explicit selection must be checked in full before the first probe.
	for _, body := range []string{`{"to":"XY2ZA","channels":[7050000,7070000]}`, `{"to":"UNKNOWN"}`, `{"to":"AB1CDE4"}`} {
		r := callAuth(t, "POST", apiBase(d)+"/ale/lqa-exchange", body, token)
		if r.status != 422 || request("GET", "", "")["call"] != nil {
			t.Fatalf("invalid selection %s: %d %v", body, r.status, r.body)
		}
	}
	rank := v1cmd(t, ws, "auto", `{"type":"cmd","id":"auto","cmd":"ale.rank","args":{"to":"XY2ZA"}}`)
	plan := rank["data"].(map[string]any)
	if plan["waveform"] != "auto" {
		t.Fatalf("policy %v", rank)
	}
	for _, item := range plan["channels"].([]any) {
		if item.(map[string]any)["waveform"] != "deep" {
			t.Fatalf("unmeasured channel %v", item)
		}
	}
	reply := v1cmd(t, ws, "probe", `{"type":"cmd","id":"probe","cmd":"ale.lqa_exchange","args":{"to":"XY2ZA","channels":[7060000]}}`)
	if reply["ok"] != true {
		t.Fatalf("exchange %v", reply)
	}
	wait("CALLING")
	c = st["call"].(map[string]any)
	w = c["wale"].(map[string]any)
	if c["service"] != "lqa" || c["frequency_hz"] != 7060000.0 || w["waveform"] != "deep" || w["channels"] != 1.0 {
		t.Fatalf("probe %v", st)
	}
	request("POST", "/terminate", `{"call_id":"`+c["id"].(string)+`"}`)
	wait("SCANNING")
	if st["call"] != nil || st["transmitting"] != false {
		t.Fatalf("after probe %v", st)
	}
}
