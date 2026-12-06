package transport

import (
	"bytes"
	"context"
	"fmt"
	"os/exec"
	"strings"
	"syscall"
	"time"

	rad "github.com/Rhizomatica/hermes-radio-daemon/api/cgo/radio"
)

// RunTimeout bounds a queueing program (uux, uucp, nncp-exec, nncp-file,
// uustat, nncp-stat, nncp-rm): each only writes to or reads its spool.
const RunTimeout = 30 * time.Second

// stderrMax is how much of a failing program's standard error an error keeps.
const stderrMax = 256

// ExecRunner runs the programs found on PATH.
type ExecRunner struct{}

func (ExecRunner) Run(ctx context.Context, stdin []byte, name string, args ...string) ([]byte, error) {
	ctx, cancel := context.WithTimeout(ctx, RunTimeout)
	defer cancel()
	cmd := exec.CommandContext(ctx, name, args...)
	if stdin != nil {
		cmd.Stdin = bytes.NewReader(stdin)
	}
	var stderr bytes.Buffer
	cmd.Stderr = &stderr
	out, err := cmd.Output()
	if err != nil {
		msg := strings.TrimSpace(stderr.String())
		if len(msg) > stderrMax {
			msg = msg[:stderrMax]
		}
		return out, fmt.Errorf("%s: %w: %s", name, err, msg)
	}
	return out, nil
}

func (ExecRunner) Start(name string, args ...string) error {
	cmd := exec.Command(name, args...)
	if err := cmd.Start(); err != nil {
		return fmt.Errorf("%s: %w", name, err)
	}
	go func() { _ = cmd.Wait() }() // reaped when the call ends
	return nil
}

// CallStopWait is how long a call stopped (ctx) has to end, as uucico does
// on SIGTERM (Stop's signal too), before it is killed.
const CallStopWait = 10 * time.Second

func (ExecRunner) Call(ctx context.Context, name string, args ...string) error {
	var stderr bytes.Buffer
	cmd := exec.CommandContext(ctx, name, args...)
	cmd.Cancel = func() error { return cmd.Process.Signal(syscall.SIGTERM) }
	cmd.WaitDelay = CallStopWait
	cmd.Stderr = &stderr
	if err := cmd.Run(); err != nil {
		msg := strings.TrimSpace(stderr.String())
		if len(msg) > stderrMax {
			msg = msg[:stderrMax]
		}
		return fmt.Errorf("%s: %w: %s", name, err, msg)
	}
	return nil
}

// NewRunner runs the transports' programs for ForRadio, a variable for the
// tests.
var NewRunner = func() Runner { return ExecRunner{} }

// ForRadio is the layer with the station's current settings (core.ini).
func ForRadio(r rad.Radio) *Layer {
	t := r.Transport()
	return New(Settings{
		Prefer:           Kind(t.Prefer),
		UucicoAirOptions: t.UucicoAirOptions,
		UucicoTCPSystems: t.UucicoTCPSystems,
	}, NewRunner()).WithAle(r)
}
