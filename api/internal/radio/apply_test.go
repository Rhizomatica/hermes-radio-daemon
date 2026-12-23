package radio

import (
	"errors"
	rad "github.com/Rhizomatica/hermes-radio-daemon/api/cgo/radio"
	"testing"
)

type refusingRadio struct {
	*rad.Stub
	failRestore bool
	powerWrites int
}

func (r *refusingRadio) SetFilterWidth(int, uint32) error { return rad.ErrNotSupported }
func (r *refusingRadio) SetPower(n, power int) error {
	r.powerWrites++
	return r.Stub.SetPower(n, power)
}
func (r *refusingRadio) SetFrequency(n int, hz uint32) error {
	if r.failRestore && hz == 7100000 {
		return rad.ErrBusy
	}
	return r.Stub.SetFrequency(n, hz)
}

func TestProfileRollback(t *testing.T) {
	r := &refusingRadio{Stub: rad.NewStub()}
	old, _ := r.Profile(0)
	mode, freq, width, power := "LSB", uint32(7200000), uint32(1), 30
	p := patch{mode: &mode, frequency: &freq, filterWidth: &width, power: &power}
	h := handlers{r}
	if err := h.apply(0, p); !errors.Is(err, rad.ErrNotSupported) {
		t.Fatalf("width refusal = %v", err)
	}
	if got, _ := r.Profile(0); got != old || r.powerWrites != 0 {
		t.Fatalf("partial update: %+v, %d power writes", got, r.powerWrites)
	}
	r.failRestore = true
	if err := h.apply(0, p); !errors.Is(err, errRestore) {
		t.Fatalf("rollback failure = %v", err)
	}
	if got, _ := r.Profile(0); got.Mode != old.Mode {
		t.Error("did not finish restoring the other fields")
	}
}

// sbitxRadio refuses the widths the sBitx filter does, 0 among them, and
// digital voice, as when a transmission starts during the update.
type sbitxRadio struct{ *rad.Stub }

func (r sbitxRadio) State() rad.State {
	s := r.Stub.State()
	s.Backend = "sbitx"
	return s
}
func (r sbitxRadio) SetFilterWidth(n int, hz uint32) error {
	if hz < 100 || hz > 20000 {
		return rad.ErrNotSupported
	}
	return r.Stub.SetFilterWidth(n, hz)
}
func (r sbitxRadio) SetDigitalVoice(int, bool) error { return rad.ErrBusy }

func TestRefusalLeavesUnsetFilterWidth(t *testing.T) {
	r := sbitxRadio{rad.NewStub()}
	if err := r.Stub.SetFilterWidth(0, 0); err != nil {
		t.Fatal(err)
	}
	old, _ := r.Profile(0)
	freq, width, voice := uint32(7200000), uint32(2400), true
	p := patch{frequency: &freq, filterWidth: &width, digitalVoice: &voice}
	if err := (handlers{r}).apply(0, p); !errors.Is(err, rad.ErrBusy) {
		t.Fatalf("digital voice refusal = %v", err)
	}
	if got, _ := r.Profile(0); got != old {
		t.Fatalf("partial update: %+v", got)
	}
}
