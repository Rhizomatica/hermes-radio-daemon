package schedule

import (
	"testing"
	"time"

	"github.com/Rhizomatica/hermes-radio-daemon/api/internal/store"
)

// A fixed zone, so the test does not depend on the machine's.
var zone = time.FixedZone("station", -5*3600)

func at(day, hh, mm int) time.Time {
	return time.Date(2026, time.December, day, hh, mm, 0, 0, zone) // 2026-12-07 is a Monday
}

func sched(id int64, start, end string, days ...string) store.Schedule {
	if days == nil {
		days = []string{}
	}
	return store.Schedule{ID: id, Title: "s", Start: start, End: end, Enabled: true, ByDay: days,
		Transport: "uucp", Stations: []string{"B0AH"}}
}

func TestActiveAndNext(t *testing.T) {
	list := []store.Schedule{sched(1, "08:00", "10:00")}
	if w := Active(list, at(7, 9, 0)); len(w) != 1 || !w[0].Start.Equal(at(7, 8, 0)) || !w[0].End.Equal(at(7, 10, 0)) {
		t.Errorf("active at 09:00 = %+v", w)
	}
	if w := Active(list, at(7, 10, 0)); len(w) != 0 {
		t.Errorf("active at the end = %+v", w)
	}
	if w, ok := Next(list, at(7, 9, 0)); !ok || !w.Start.Equal(at(7, 8, 0)) {
		t.Errorf("next while open = %+v %v", w, ok)
	}
	if w, ok := Next(list, at(7, 11, 0)); !ok || !w.Start.Equal(at(8, 8, 0)) {
		t.Errorf("next after it = %+v %v", w, ok)
	}
}

// An end before the start runs past midnight; the window belongs to the
// day it starts on.
func TestAcrossMidnight(t *testing.T) {
	list := []store.Schedule{sched(1, "22:00", "02:00", "MO")}
	if w := Active(list, at(8, 1, 0)); len(w) != 1 || !w[0].Start.Equal(at(7, 22, 0)) || !w[0].End.Equal(at(8, 2, 0)) {
		t.Errorf("Tuesday 01:00 = %+v", w)
	}
	if w := Active(list, at(7, 1, 0)); len(w) != 0 {
		t.Errorf("Monday 01:00 (Sunday's window, not on) = %+v", w)
	}
	// the same start and end: the whole day
	if w := Active([]store.Schedule{sched(2, "06:00", "06:00")}, at(7, 5, 0)); len(w) != 1 {
		t.Errorf("a whole-day window = %+v", w)
	}
}

func TestWeekdaysAndDisabled(t *testing.T) {
	sat := sched(1, "08:00", "09:00", "SA")
	if w, ok := Next([]store.Schedule{sat}, at(7, 12, 0)); !ok || !w.Start.Equal(at(12, 8, 0)) {
		t.Errorf("next Saturday = %+v %v", w, ok)
	}
	off := sched(2, "00:00", "00:00")
	off.Enabled = false
	if _, ok := Next([]store.Schedule{off}, at(7, 12, 0)); ok {
		t.Error("a disabled schedule has a next window")
	}
	// the earliest start first, then the lower id
	list := []store.Schedule{sched(5, "13:00", "14:00"), sched(3, "13:00", "15:00"), sched(4, "12:30", "12:45")}
	if w, ok := Next(list, at(7, 12, 50)); !ok || w.ScheduleID != 3 {
		t.Errorf("next of three = %+v %v", w, ok)
	}
}
