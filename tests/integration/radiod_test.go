// radiod over its websocket and rigctl interfaces, on Hamlib's dummy rig.
//
// Copyright (C) 2026 Rhizomatica
// SPDX-License-Identifier: GPL-3.0-or-later

package integration

import (
	"bytes"
	"encoding/json/v2"
	"os"
	"path/filepath"
	"regexp"
	"strconv"
	"testing"
	"time"
)

// The daemon starts, serves both interfaces, and shuts down cleanly on
// SIGTERM (Stop checks the exit status and the log).
func TestStartAndStop(t *testing.T) {
	d := startDaemon(t, daemonOpts{freq: 7100000})
	ws := dialRadiod(t, d)
	if got := ws.call("get_frequency", nil).Number(t); got != 7100000 {
		t.Fatalf("get_frequency = %d, want 7100000 (user.ini's profile 0)", got)
	}
	rig := dialRigctl(t, d)
	if got := rig.cmd("f"); got != "7100000" {
		t.Fatalf("rigctl f = %q, want 7100000", got)
	}
	d.Stop()
}

// A frequency or mode set on one interface reads back the same on the other.
func TestFrequencyAndModeAcrossInterfaces(t *testing.T) {
	d := startDaemon(t, daemonOpts{})
	ws := dialRadiod(t, d)
	rig := dialRigctl(t, d)

	if r := ws.call("set_frequency", map[string]any{"frequency": 7105000}); !r.OK {
		t.Fatalf("set_frequency: %+v", r)
	}
	if got := rig.cmd("f"); got != "7105000" {
		t.Errorf("after websocket set_frequency, rigctl f = %q, want 7105000", got)
	}

	if got := rig.cmd("F 7110000"); got != "RPRT 0" {
		t.Fatalf("rigctl F 7110000 = %q", got)
	}
	if got := ws.call("get_frequency", nil).Number(t); got != 7110000 {
		t.Errorf("after rigctl F, get_frequency = %d, want 7110000", got)
	}

	if r := ws.call("set_mode", map[string]any{"mode": "LSB"}); !r.OK {
		t.Fatalf("set_mode LSB: %+v", r)
	}
	if got := rig.cmdLines("m", 2)[0]; got != "LSB" {
		t.Errorf("after websocket set_mode LSB, rigctl m = %q", got)
	}
	if got := ws.call("get_mode", nil).String(t); got != "LSB" {
		t.Errorf("get_mode = %q, want LSB", got)
	}
	if r := ws.call("set_mode", map[string]any{"mode": "NOSUCHMODE"}); r.OK {
		t.Errorf("set_mode NOSUCHMODE was accepted: %+v", r)
	}
}

// The profile's frequency is written back to user.ini, so it survives a
// restart.
func TestFrequencyPersistsInUserINI(t *testing.T) {
	d := startDaemon(t, daemonOpts{freq: 7100000})
	ws := dialRadiod(t, d)
	if r := ws.call("set_frequency", map[string]any{"frequency": 7123000}); !r.OK {
		t.Fatalf("set_frequency: %+v", r)
	}
	d.Stop()

	b, err := os.ReadFile(d.UserINI)
	if err != nil {
		t.Fatal(err)
	}
	m := regexp.MustCompile(`(?ms)^\[profile0\].*?^freq\s*=\s*"?(\d+)"?`).FindSubmatch(b)
	if m == nil {
		t.Fatalf("no profile0 freq in user.ini:\n%s", b)
	}
	if got, _ := strconv.Atoi(string(m[1])); got != 7123000 {
		t.Errorf("user.ini profile0 freq = %d, want 7123000", got)
	}
}

// With no ALSA pump, the TX recording captures exactly the PCM admitted
// from the legacy websocket. Synchronize senders with replies on each socket.
func TestWebsocketMicRequiresPTTOwner(t *testing.T) {
	d := startDaemon(t, daemonOpts{})
	owner, other := dialRadiod(t, d), dialRadiod(t, d)
	tx := map[string]any{"stream": "tx"}
	send := func(c *radiodClient, pcm []byte) {
		t.Helper()
		if err := c.ws.writeFrame(opBinary, append([]byte{1}, pcm...)); err != nil {
			t.Fatal(err)
		}
		c.call("get_txrx_status", nil)
	}
	if r := owner.call("start_recording", tx); !r.OK {
		t.Fatal(r)
	}
	send(owner, []byte{1, 2})
	if r := owner.call("ptt_on", nil); !r.OK {
		t.Fatal(r)
	}
	send(other, []byte{3, 4})
	send(owner, []byte{5, 6, 7}) // incomplete last sample
	want := bytes.Repeat([]byte{8, 9}, 2050)
	send(owner, want)
	if r := owner.call("ptt_off", nil); !r.OK {
		t.Fatal(r)
	}
	send(owner, []byte{10, 11})
	if r := owner.call("stop_recording", tx); !r.OK {
		t.Fatal(r)
	}
	files, err := filepath.Glob(filepath.Join(d.Dir, "recordings", "tx-*.wav"))
	if err != nil || len(files) != 1 {
		t.Fatalf("TX recording %v, %v", files, err)
	}
	wav, err := os.ReadFile(files[0])
	if err != nil || len(wav) < 44 || !bytes.Equal(wav[44:], want) {
		t.Fatalf("expected only the owner's %d PCM bytes in TX WAV, got file length %d, %v", len(want), len(wav), err)
	}
}

// PTT from the websocket keys the radio; both interfaces see it; a second
// ptt_on while keyed is refused; ptt_off unkeys.
func TestPTTFromWebsocket(t *testing.T) {
	d := startDaemon(t, daemonOpts{})
	ws := dialRadiod(t, d)
	rig := dialRigctl(t, d)

	if r := ws.call("ptt_on", nil); !r.OK {
		t.Fatalf("ptt_on: %+v", r)
	}
	if got := ws.call("get_txrx_status", nil).String(t); got != "INTX" {
		t.Errorf("get_txrx_status = %q, want INTX", got)
	}
	if got := rig.cmd("t"); got != "1" {
		t.Errorf("rigctl t = %q while keyed, want 1", got)
	}
	if r := ws.call("ptt_on", nil); r.OK || r.Status != "NOK" {
		t.Errorf("a second ptt_on while keyed: %+v, want refused with NOK", r)
	}

	if r := ws.call("ptt_off", nil); !r.OK {
		t.Fatalf("ptt_off: %+v", r)
	}
	if got := ws.call("get_txrx_status", nil).String(t); got != "INRX" {
		t.Errorf("get_txrx_status = %q after ptt_off, want INRX", got)
	}
	if got := rig.cmd("t"); got != "0" {
		t.Errorf("rigctl t = %q after ptt_off, want 0", got)
	}
}

// A websocket client that keys and then disconnects does not leave the
// radio transmitting.
func TestPTTReleasedWhenWebsocketKeyerDisconnects(t *testing.T) {
	d := startDaemon(t, daemonOpts{})
	keyer := dialRadiod(t, d)
	watcher := dialRadiod(t, d)

	if r := keyer.call("ptt_on", nil); !r.OK {
		t.Fatalf("ptt_on: %+v", r)
	}
	keyer.ws.conn.Close() // gone without a close frame, as a crashed client is

	if !eventually(3*time.Second, func() bool {
		return watcher.call("get_txrx_status", nil).String(t) == "INRX"
	}) {
		t.Fatalf("still transmitting 3 s after the keyer disconnected\n--- daemon log ---\n%s", d.Log())
	}
}

// The same for a rigctl client (hamlib's rigctld keying, e.g. from a
// digital-mode program that crashed).
func TestPTTReleasedWhenRigctlKeyerDisconnects(t *testing.T) {
	d := startDaemon(t, daemonOpts{})
	keyer := dialRigctl(t, d)
	watcher := dialRadiod(t, d)

	if got := keyer.cmd("T 1"); got != "RPRT 0" {
		t.Fatalf("rigctl T 1 = %q", got)
	}
	if got := watcher.call("get_txrx_status", nil).String(t); got != "INTX" {
		t.Fatalf("get_txrx_status = %q after rigctl T 1, want INTX", got)
	}
	keyer.conn.Close()

	if !eventually(3*time.Second, func() bool {
		return watcher.call("get_txrx_status", nil).String(t) == "INRX"
	}) {
		t.Fatalf("still transmitting 3 s after the rigctl keyer disconnected\n--- daemon log ---\n%s", d.Log())
	}
}

// A malformed command gets an error reply, and the connection stays usable.
func TestBadCommands(t *testing.T) {
	d := startDaemon(t, daemonOpts{})
	ws := dialRadiod(t, d)

	if err := ws.ws.writeFrame(opText, []byte(`{"nocmd":1}`)); err != nil {
		t.Fatal(err)
	}
	r := ws.nextReply()
	if r.OK || r.Error != "missing cmd" {
		t.Errorf("reply to a message without cmd = %+v, want ok false, error \"missing cmd\"", r)
	}

	if r := ws.call("set_profile", map[string]any{"profile": 99}); r.OK {
		t.Errorf("set_profile 99 was accepted: %+v", r)
	}
	if got := ws.call("get_frequency", nil).Number(t); got == 0 {
		t.Errorf("get_frequency after bad commands = 0")
	}
}

// A mercury command with no mercury running is answered "no handler", as
// mercury's own server answers a command it has no handler for; hello lists
// no modules.
func TestModuleCommandWithoutModule(t *testing.T) {
	d := startDaemon(t, daemonOpts{})
	ws, err := wsDial(d.WSURL)
	if err != nil {
		t.Fatal(err)
	}
	defer ws.Close()

	hello := waitJSON(t, ws, 5*time.Second, nil, func(j map[string]any) bool { return j["type"] == "hello" })
	if mods, _ := hello["modules"].([]any); len(mods) != 0 {
		t.Errorf("hello modules = %v without mercury, want []", hello["modules"])
	}
	if err := ws.writeFrame(opText, []byte(`{"command":"set_callsign","value":"X"}`)); err != nil {
		t.Fatal(err)
	}
	r := waitJSON(t, ws, 5*time.Second, nil, func(j map[string]any) bool { return j["command"] == "set_callsign" })
	if r["error"] != "no handler" {
		t.Errorf("reply = %v, want error \"no handler\"", r)
	}
}

// The user.ini radiod installs (config/user.ini) is a station's two
// profiles, as sbitx_controller had them: data on profile 0, voice on
// profile 1, and no other.
func TestShippedUserINI(t *testing.T) {
	b, err := os.ReadFile("../../config/user.ini")
	if err != nil {
		t.Fatal(err)
	}
	d := startDaemon(t, daemonOpts{userINI: string(b)})
	ws := dialRadiod(t, d)
	for _, p := range []struct {
		profile int
		freq    int64
		mode    string
	}{{0, 7050000, "LSB"}, {1, 7100000, "LSB"}} {
		if r := ws.call("set_profile", map[string]any{"profile": p.profile}); !r.OK {
			t.Fatalf("set_profile %d: %+v", p.profile, r)
		}
		if got := ws.call("get_frequency", nil).Number(t); got != p.freq {
			t.Errorf("profile %d frequency = %d, want %d", p.profile, got, p.freq)
		}
		if got := ws.call("get_mode", nil).String(t); got != p.mode {
			t.Errorf("profile %d mode = %q, want %s", p.profile, got, p.mode)
		}
	}
	if r := ws.call("set_profile", map[string]any{"profile": 2}); r.OK {
		t.Error("set_profile 2 succeeded; the shipped user.ini has two profiles")
	}
	if got := regexp.MustCompile(`(?m)^noise_reduction[ \t]*=[ \t]*OFF[ \t]*$`).FindAll(b, -1); len(got) != 2 {
		t.Error("both factory profiles should start with receive noise reduction off")
	}
	if !regexp.MustCompile(`(?m)^default_profile_fallback_timeout\s*=\s*-1\s*$`).Match(b) {
		t.Error("the shipped user.ini falls back to the default profile; the fallback is off (-1)")
	}
}

// The nine-profile example: radiod starts on it and every profile selects
// with its frequency and mode.
func TestExampleUserINI(t *testing.T) {
	b, err := os.ReadFile("../../config/user-profiles.example.ini")
	if err != nil {
		t.Fatal(err)
	}
	d := startDaemon(t, daemonOpts{userINI: string(b)})
	ws := dialRadiod(t, d)
	re := regexp.MustCompile(`(?ms)^\[profile(\d)\]\nfreq = (\d+)\nmode = (\w+)$`)
	profiles := re.FindAllSubmatch(b, -1)
	if len(profiles) != 9 {
		t.Fatalf("%d profiles in the example, want 9", len(profiles))
	}
	for _, m := range profiles {
		n, _ := strconv.Atoi(string(m[1]))
		freq, _ := strconv.ParseInt(string(m[2]), 10, 64)
		if r := ws.call("set_profile", map[string]any{"profile": n}); !r.OK {
			t.Fatalf("set_profile %d: %+v", n, r)
		}
		if got := ws.call("get_frequency", nil).Number(t); got != freq {
			t.Errorf("profile %d frequency = %d, want %d", n, got, freq)
		}
		if got := ws.call("get_mode", nil).String(t); got != string(m[3]) {
			t.Errorf("profile %d mode = %q, want %s", n, got, m[3])
		}
	}
}

// The DRM transmitter's settings through digi_config, as text and as numbers,
// refused when they are not valid, and read back with digi_get_config.
func TestDRMSettings(t *testing.T) {
	d := startDaemon(t, daemonOpts{})
	ws := dialRadiod(t, d)

	for _, set := range []map[string]any{
		{"key": "drm_label", "value": "B0AA RADIO"},
		{"key": "drm_msc_qam", "value": 64},
		{"key": "drm_codec", "value": "HE-AAC"},
		{"key": "drm_robustness", "value": "a"},
		{"key": "drm_protection", "value": "0"},
	} {
		if r := ws.call("digi_config", set); !r.OK {
			t.Errorf("digi_config %v = %+v", set, r)
		}
	}
	for _, bad := range []map[string]any{
		{"key": "drm_codec", "value": "Opus"},
		{"key": "drm_msc_qam", "value": 32},
		{"key": "drm_label", "value": "X]\nmsc=CS_3_SM"},
		{"key": "drm_spectrum", "value": "six"},
	} {
		if r := ws.call("digi_config", bad); r.OK {
			t.Errorf("digi_config %v was accepted", bad)
		}
	}

	b, _ := json.Marshal(map[string]any{"cmd": "digi_get_config"})
	if err := ws.ws.writeFrame(opText, b); err != nil {
		t.Fatal(err)
	}
	deadline := time.Now().Add(5 * time.Second)
	for {
		op, msg, err := ws.ws.readMessage(deadline)
		if err != nil {
			t.Fatalf("waiting for digi_get_config: %v", err)
		}
		var got struct {
			Cmd        string `json:"cmd"`
			Robustness string `json:"drm_robustness"`
			Spectrum   int    `json:"drm_spectrum"`
			QAM        int    `json:"drm_msc_qam"`
			Protection int    `json:"drm_protection"`
			Codec      string `json:"drm_codec"`
			Label      string `json:"drm_label"`
		}
		if op != opText || json.Unmarshal(msg, &got) != nil || got.Cmd != "digi_get_config" {
			continue
		}
		if got.Robustness != "A" || got.Spectrum != 3 || got.QAM != 64 || got.Protection != 0 ||
			got.Codec != "HE-AAC" || got.Label != "B0AA RADIO" {
			t.Errorf("digi_get_config = %s", msg)
		}
		return
	}
}

// AM and DRM are broadcast modes: a transmission outlives the client that
// keyed it, and ends at a ptt_off from any client.
func TestPTTStaysOnInAMWhenKeyerDisconnects(t *testing.T) {
	d := startDaemon(t, daemonOpts{})
	keyer := dialRadiod(t, d)
	watcher := dialRadiod(t, d)

	if r := watcher.call("set_mode", map[string]any{"value": "AM"}); !r.OK {
		t.Fatalf("set_mode AM: %+v", r)
	}
	if r := keyer.call("ptt_on", nil); !r.OK {
		t.Fatalf("ptt_on: %+v", r)
	}
	keyer.ws.conn.Close() // gone without a close frame, as a crashed client is

	time.Sleep(2 * time.Second)
	if got := watcher.call("get_txrx_status", nil).String(t); got != "INTX" {
		t.Fatalf("AM: %s 2 s after the keyer disconnected, want INTX\n--- daemon log ---\n%s", got, d.Log())
	}
	if r := watcher.call("ptt_off", nil); !r.OK {
		t.Fatalf("ptt_off from another client: %+v", r)
	}
	if got := watcher.call("get_txrx_status", nil).String(t); got != "INRX" {
		t.Errorf("after ptt_off: %s, want INRX", got)
	}
	if !regexp.MustCompile(`PTT stays ON \(AM\)`).MatchString(d.Log()) {
		t.Errorf("no \"PTT stays ON (AM)\" in the log")
	}
}

// A transmission left with no owner goes on only in AM and DRM: a mode
// change out of them ends it.
func TestOwnerlessPTTEndsOutOfAM(t *testing.T) {
	d := startDaemon(t, daemonOpts{})
	keyer := dialRadiod(t, d)
	watcher := dialRadiod(t, d)

	if r := watcher.call("set_mode", map[string]any{"value": "AM"}); !r.OK {
		t.Fatalf("set_mode AM: %+v", r)
	}
	if r := keyer.call("ptt_on", nil); !r.OK {
		t.Fatalf("ptt_on: %+v", r)
	}
	keyer.ws.conn.Close()
	if !eventually(5*time.Second, func() bool {
		return regexp.MustCompile(`PTT stays ON \(AM\)`).MatchString(d.Log())
	}) {
		t.Fatalf("no \"PTT stays ON (AM)\"\n--- daemon log ---\n%s", d.Log())
	}
	if r := watcher.call("set_mode", map[string]any{"value": "USB"}); !r.OK {
		t.Fatalf("set_mode USB: %+v", r)
	}
	if got := watcher.call("get_txrx_status", nil).String(t); got != "INRX" {
		t.Errorf("in USB with no owner: %s, want INRX\n--- daemon log ---\n%s", got, d.Log())
	}
}
