// Package schedule is the gateway's connection schedules (api-rest.yaml tag
// schedules): the windows of the day in which it calls the stations listed.
package schedule

import (
	"database/sql"
	"errors"
	"fmt"
	"log/slog"
	"net/http"
	"regexp"
	"strconv"
	"strings"
	"time"
	"unicode/utf8"

	"github.com/Rhizomatica/hermes-radio-daemon/api/internal/api"
	"github.com/Rhizomatica/hermes-radio-daemon/api/internal/store"
	"github.com/Rhizomatica/hermes-radio-daemon/api/internal/transport"
)

const (
	// titleMax is a schedule title's length in characters (ScheduleWrite
	// title maxLength): a label in the station's list.
	titleMax = 64
	// defaultTransport is a new schedule's (ScheduleWrite transport).
	defaultTransport = "uucp"
)

// clockRe is HH:MM (api-rest.yaml Schedule start_time, end_time).
var clockRe = regexp.MustCompile(`^([01][0-9]|2[0-3]):[0-5][0-9]$`)

// transports a schedule may name (api-rest.yaml Transport).
var transports = map[string]bool{"uucp": true, "nncp": true, "reticulum": true}

// Register adds the schedules' operations, over the station's store.
func Register(rt *api.Router, st *store.Store) {
	h := &handlers{st: st, log: slog.Default(), now: time.Now}
	rt.Op("listSchedules", h.list)
	rt.Op("createSchedule", h.create)
	rt.Op("nextSchedule", h.next)
	rt.Op("getSchedule", h.get)
	rt.Op("updateSchedule", h.update)
	rt.Op("deleteSchedule", h.delete)
}

type handlers struct {
	st  *store.Store
	log *slog.Logger
	now func() time.Time
}

// Schedule is Schedule (api-rest.yaml).
type Schedule struct {
	ID         int64       `json:"id"`
	Title      string      `json:"title"`
	StartTime  string      `json:"start_time"`
	EndTime    string      `json:"end_time"`
	Enabled    bool        `json:"enabled"`
	Recurrence *recurrence `json:"recurrence,omitempty"`
	Transport  string      `json:"transport"`
	Stations   []string    `json:"stations"`
}

type recurrence struct {
	ByDay []string `json:"byday"`
}

func scheduleOf(sc store.Schedule) Schedule {
	out := Schedule{ID: sc.ID, Title: sc.Title, StartTime: sc.Start, EndTime: sc.End,
		Enabled: sc.Enabled, Transport: sc.Transport, Stations: sc.Stations}
	if len(sc.ByDay) > 0 {
		out.Recurrence = &recurrence{ByDay: sc.ByDay}
	}
	return out
}

// write is ScheduleWrite: every field optional, so a PATCH changes only those
// given.
type write struct {
	Title      *string     `json:"title"`
	StartTime  *string     `json:"start_time"`
	EndTime    *string     `json:"end_time"`
	Enabled    *bool       `json:"enabled"`
	Recurrence *recurrence `json:"recurrence"`
	Transport  *string     `json:"transport"`
	Stations   *[]string   `json:"stations"`
}

// apply puts in's fields on sc, checking each; the failures go in f.
func (in write) apply(sc *store.Schedule, f api.Fields) {
	if in.Title != nil {
		t := strings.TrimSpace(*in.Title)
		switch {
		case t == "":
			f.Add("title", "a non-empty title")
		case utf8.RuneCountInString(t) > titleMax:
			f.Add("title", fmt.Sprintf("at most %d characters", titleMax))
		}
		sc.Title = t
	}
	for _, c := range []struct {
		field string
		v     *string
		dst   *string
	}{{"start_time", in.StartTime, &sc.Start}, {"end_time", in.EndTime, &sc.End}} {
		if c.v == nil {
			continue
		}
		if !clockRe.MatchString(*c.v) {
			f.Add(c.field, "HH:MM, the station's local time")
		}
		*c.dst = *c.v
	}
	if in.Enabled != nil {
		sc.Enabled = *in.Enabled
	}
	if in.Recurrence != nil {
		seen := map[string]bool{}
		days := []string{}
		for _, d := range in.Recurrence.ByDay {
			if !validDay(d) || seen[d] {
				f.Add("recurrence.byday", "distinct weekday codes: MO TU WE TH FR SA SU")
				break
			}
			seen[d] = true
			days = append(days, d)
		}
		sc.ByDay = days
	}
	if in.Transport != nil {
		if !transports[*in.Transport] {
			f.Add("transport", "uucp, nncp or reticulum")
		}
		sc.Transport = *in.Transport
	}
	if in.Stations != nil {
		for _, s := range *in.Stations {
			if !transport.ValidName(s) {
				f.Add("stations", "UUCP names: 1 to 32 of A-Z a-z 0-9 _ -")
				break
			}
		}
		sc.Stations = append([]string{}, *in.Stations...)
	}
}

func validDay(d string) bool {
	for _, c := range dayCodes {
		if c == d {
			return true
		}
	}
	return false
}

func (h *handlers) dbFail(w http.ResponseWriter, r *http.Request, err error) {
	h.log.Error("schedules: database", "op", r.Pattern, "err", err)
	api.Problem(w, r, http.StatusInternalServerError, "internal", "the database failed", nil)
}

func (h *handlers) storeErr(w http.ResponseWriter, r *http.Request, err error) {
	switch {
	case errors.Is(err, store.ErrScheduleTitleTaken):
		api.Problem(w, r, http.StatusConflict, "title_taken", "a schedule has that title", nil)
	case errors.Is(err, sql.ErrNoRows):
		api.Problem(w, r, http.StatusNotFound, "not_found", "no such schedule", nil)
	default:
		h.dbFail(w, r, err)
	}
}

func (h *handlers) list(w http.ResponseWriter, r *http.Request) {
	list, err := h.st.ListSchedules(r.Context())
	if err != nil {
		h.dbFail(w, r, err)
		return
	}
	out := make([]Schedule, 0, len(list))
	for _, sc := range list {
		out = append(out, scheduleOf(sc))
	}
	api.JSON(w, http.StatusOK, map[string]any{"data": out})
}

func (h *handlers) create(w http.ResponseWriter, r *http.Request) {
	var in write
	if !api.Decode(w, r, &in) {
		return
	}
	f := api.Fields{}
	for field, v := range map[string]any{"title": in.Title, "start_time": in.StartTime, "end_time": in.EndTime} {
		if v.(*string) == nil {
			f.Add(field, "required")
		}
	}
	sc := store.Schedule{Enabled: true, Transport: defaultTransport, ByDay: []string{}, Stations: []string{}}
	in.apply(&sc, f)
	if len(f) > 0 {
		api.Invalid(w, r, f)
		return
	}
	created, err := h.st.CreateSchedule(r.Context(), sc)
	if err != nil {
		h.storeErr(w, r, err)
		return
	}
	api.JSON(w, http.StatusCreated, scheduleOf(created))
}

func (h *handlers) id(w http.ResponseWriter, r *http.Request) (int64, bool) {
	id, err := strconv.ParseInt(r.PathValue("schedule_id"), 10, 64)
	if err != nil || id <= 0 {
		api.Problem(w, r, http.StatusNotFound, "not_found", "no such schedule", nil)
		return 0, false
	}
	return id, true
}

func (h *handlers) get(w http.ResponseWriter, r *http.Request) {
	id, ok := h.id(w, r)
	if !ok {
		return
	}
	sc, err := h.st.ScheduleByID(r.Context(), id)
	if err != nil {
		h.storeErr(w, r, err)
		return
	}
	api.JSON(w, http.StatusOK, scheduleOf(sc))
}

func (h *handlers) update(w http.ResponseWriter, r *http.Request) {
	id, ok := h.id(w, r)
	if !ok {
		return
	}
	var in write
	if !api.Decode(w, r, &in) {
		return
	}
	sc, err := h.st.ScheduleByID(r.Context(), id)
	if err != nil {
		h.storeErr(w, r, err)
		return
	}
	f := api.Fields{}
	in.apply(&sc, f)
	if len(f) > 0 {
		api.Invalid(w, r, f)
		return
	}
	updated, err := h.st.UpdateSchedule(r.Context(), sc)
	if err != nil {
		h.storeErr(w, r, err)
		return
	}
	api.JSON(w, http.StatusOK, scheduleOf(updated))
}

func (h *handlers) delete(w http.ResponseWriter, r *http.Request) {
	id, ok := h.id(w, r)
	if !ok {
		return
	}
	if _, err := h.st.DeleteSchedule(r.Context(), id); err != nil {
		h.dbFail(w, r, err)
		return
	}
	w.WriteHeader(http.StatusNoContent)
}

// next is the window open now or the next to open (ScheduleNext).
func (h *handlers) next(w http.ResponseWriter, r *http.Request) {
	list, err := h.st.ListSchedules(r.Context())
	if err != nil {
		h.dbFail(w, r, err)
		return
	}
	win, ok := Next(list, h.now())
	if !ok {
		w.WriteHeader(http.StatusNoContent)
		return
	}
	api.JSON(w, http.StatusOK, map[string]any{
		"schedule_id": win.ScheduleID,
		"starts_at":   win.Start.UTC().Format(time.RFC3339),
		"ends_at":     win.End.UTC().Format(time.RFC3339),
		"stations":    win.Stations,
	})
}
