package store

import (
	"context"
	"database/sql"
	"errors"
	"fmt"
	"strings"
)

// ErrScheduleTitleTaken is returned when a schedule's title is another's.
var ErrScheduleTitleTaken = errors.New("a schedule has that title")

// Schedule is one row of the schedules table (0005_create_schedules.sql).
type Schedule struct {
	ID        int64
	Title     string
	Start     string // HH:MM, the station's local time
	End       string
	Enabled   bool
	ByDay     []string // MO..SU; empty: every day
	Transport string
	Stations  []string
}

const scheduleCols = "id, title, start_time, end_time, enabled, byday, transport, stations"

func splitList(s string) []string {
	if s == "" {
		return []string{}
	}
	return strings.Split(s, ",")
}

func scanSchedule(row interface{ Scan(...any) error }) (Schedule, error) {
	var (
		sc              Schedule
		enabled         int
		byday, stations string
	)
	if err := row.Scan(&sc.ID, &sc.Title, &sc.Start, &sc.End, &enabled, &byday, &sc.Transport, &stations); err != nil {
		return Schedule{}, err
	}
	sc.Enabled = enabled != 0
	sc.ByDay = splitList(byday)
	sc.Stations = splitList(stations)
	return sc, nil
}

func scheduleErr(op string, err error) error {
	if isUniqueViolation(err) {
		return ErrScheduleTitleTaken
	}
	return fmt.Errorf("%s schedule: %w", op, err)
}

func boolInt(b bool) int {
	if b {
		return 1
	}
	return 0
}

// CreateSchedule inserts sc (its ID is ignored) and returns it as stored.
func (s *Store) CreateSchedule(ctx context.Context, sc Schedule) (Schedule, error) {
	res, err := s.db.ExecContext(ctx,
		`INSERT INTO schedules (title, start_time, end_time, enabled, byday, transport, stations)
		 VALUES (?, ?, ?, ?, ?, ?, ?)`,
		sc.Title, sc.Start, sc.End, boolInt(sc.Enabled), strings.Join(sc.ByDay, ","),
		sc.Transport, strings.Join(sc.Stations, ","))
	if err != nil {
		return Schedule{}, scheduleErr("create", err)
	}
	id, err := res.LastInsertId()
	if err != nil {
		return Schedule{}, err
	}
	return s.ScheduleByID(ctx, id)
}

// ScheduleByID returns one schedule, or sql.ErrNoRows.
func (s *Store) ScheduleByID(ctx context.Context, id int64) (Schedule, error) {
	return scanSchedule(s.db.QueryRowContext(ctx, `SELECT `+scheduleCols+` FROM schedules WHERE id = ?`, id))
}

// ListSchedules returns every schedule, by id.
func (s *Store) ListSchedules(ctx context.Context) ([]Schedule, error) {
	rows, err := s.db.QueryContext(ctx, `SELECT `+scheduleCols+` FROM schedules ORDER BY id`)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	out := []Schedule{}
	for rows.Next() {
		sc, err := scanSchedule(rows)
		if err != nil {
			return nil, err
		}
		out = append(out, sc)
	}
	return out, rows.Err()
}

// UpdateSchedule stores sc over the schedule with its ID, or sql.ErrNoRows.
func (s *Store) UpdateSchedule(ctx context.Context, sc Schedule) (Schedule, error) {
	res, err := s.db.ExecContext(ctx,
		`UPDATE schedules SET title = ?, start_time = ?, end_time = ?, enabled = ?, byday = ?,
		 transport = ?, stations = ? WHERE id = ?`,
		sc.Title, sc.Start, sc.End, boolInt(sc.Enabled), strings.Join(sc.ByDay, ","),
		sc.Transport, strings.Join(sc.Stations, ","), sc.ID)
	if err != nil {
		return Schedule{}, scheduleErr("update", err)
	}
	if n, err := res.RowsAffected(); err == nil && n == 0 {
		return Schedule{}, sql.ErrNoRows
	}
	return s.ScheduleByID(ctx, sc.ID)
}

// DeleteSchedule removes a schedule; false when there was none.
func (s *Store) DeleteSchedule(ctx context.Context, id int64) (bool, error) {
	res, err := s.db.ExecContext(ctx, `DELETE FROM schedules WHERE id = ?`, id)
	if err != nil {
		return false, fmt.Errorf("delete schedule %d: %w", id, err)
	}
	n, err := res.RowsAffected()
	return n > 0, err
}
