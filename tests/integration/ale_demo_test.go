package integration

import (
	"os"
	"os/exec"
	"strings"
	"testing"
)

// TestALEDemo is opt-in so a regular integration run needs no browser.
// The live half drives a real station API on the same dummy rig as TestALECancel4GScan.
func TestALEDemo(t *testing.T) {
	if os.Getenv("ALE_DEMO_BROWSER") != "1" {
		t.Skip("set ALE_DEMO_BROWSER=1 with Node, Playwright and Chromium available")
	}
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
	d := startAPIDaemon(t, "log_level = info", "capture_device = null", "playback_device = null",
		"[ale]", "enable_ale = 1", "start = scan", "self_address = AB1CDE4", "generation = 4g",
		"scan_dwell_ms = 300", "wale_response_ms = 1000",
		"channel_file = "+dir+"/channels", "wale_address_file = "+dir+"/addresses", "lqa_file = "+dir+"/test.dat")
	if strings.Contains(d.Log(), "built without ALE") {
		t.Skip("daemon built without PC-ALE")
	}
	setupAPI(t, d)
	cmd := exec.Command("node", "ale_demo.cjs", strings.TrimSuffix(apiBase(d), "/api/v2"))
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("ALE browser demo: %v\n%s", err, out)
	}
}
