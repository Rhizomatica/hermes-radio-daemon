package schedule

// The windows a schedule opens: on each day it repeats, from its start to
// its end in the station's local time, an end before (or at) the start
// running past midnight into the next day. A window belongs to the day it
// starts on, which is what the weekdays select.

import (
	"strconv"
	"strings"
	"time"

	"github.com/Rhizomatica/hermes-radio-daemon/api/internal/store"
)

// dayCodes are the weekday codes by time.Weekday (api-rest.yaml Schedule
// recurrence.byday).
var dayCodes = [...]string{"SU", "MO", "TU", "WE", "TH", "FR", "SA"}

// lookBehindDays, lookAheadDays: a window open now started at most a day
// ago; the next one starts within a week (every schedule repeats weekly).
const (
	lookBehindDays = 1
	lookAheadDays  = 7
)

// Window is one window of a schedule.
type Window struct {
	ScheduleID int64
	Start, End time.Time
	Transport  string
	Stations   []string
}

// clock is "HH:MM" as hours and minutes (the API validates the form).
func clock(hhmm string) (h, m int) {
	hs, ms, _ := strings.Cut(hhmm, ":")
	h, _ = strconv.Atoi(hs)
	m, _ = strconv.Atoi(ms)
	return h, m
}

func repeatsOn(sc store.Schedule, wd time.Weekday) bool {
	if len(sc.ByDay) == 0 {
		return true
	}
	for _, d := range sc.ByDay {
		if d == dayCodes[wd] {
			return true
		}
	}
	return false
}

// windowOn is sc's window starting on day's date (in day's location); false
// when sc is off or does not repeat that day.
func windowOn(sc store.Schedule, day time.Time) (Window, bool) {
	if !sc.Enabled || !repeatsOn(sc, day.Weekday()) {
		return Window{}, false
	}
	y, mo, d := day.Date()
	sh, sm := clock(sc.Start)
	eh, em := clock(sc.End)
	start := time.Date(y, mo, d, sh, sm, 0, 0, day.Location())
	end := time.Date(y, mo, d, eh, em, 0, 0, day.Location())
	if !end.After(start) {
		end = end.AddDate(0, 0, 1)
	}
	return Window{ScheduleID: sc.ID, Start: start, End: end, Transport: sc.Transport, Stations: sc.Stations}, true
}

// windows are the schedules' windows that start from a day before now to a
// week after, in now's location.
func windows(list []store.Schedule, now time.Time) []Window {
	var out []Window
	for off := -lookBehindDays; off <= lookAheadDays; off++ {
		day := now.AddDate(0, 0, off)
		for _, sc := range list {
			if w, ok := windowOn(sc, day); ok {
				out = append(out, w)
			}
		}
	}
	return out
}

// Active are the windows open at now (start <= now < end).
func Active(list []store.Schedule, now time.Time) []Window {
	var out []Window
	for _, w := range windows(list, now) {
		if !now.Before(w.Start) && now.Before(w.End) {
			out = append(out, w)
		}
	}
	return out
}

// Next is the window open now, or else the next to open; the earliest start
// first, then the lower schedule id. False when no schedule is enabled.
func Next(list []store.Schedule, now time.Time) (Window, bool) {
	var best Window
	found := false
	for _, w := range windows(list, now) {
		if !w.End.After(now) {
			continue
		}
		if !found || w.Start.Before(best.Start) || (w.Start.Equal(best.Start) && w.ScheduleID < best.ScheduleID) {
			best, found = w, true
		}
	}
	return best, found
}
