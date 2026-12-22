package integration

import (
	"strings"
	"testing"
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
