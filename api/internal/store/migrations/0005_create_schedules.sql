-- 0005_create_schedules.sql
--
-- The gateway's connection schedules (api-rest.yaml Schedule): windows of the
-- day in which it calls the stations listed. Times are the station's local
-- time, HH:MM; an end before the start crosses midnight. byday holds the
-- weekdays the window starts on (MO,TU,...), empty for every day; stations
-- holds UUCP names, comma separated (a name has no comma).

CREATE TABLE schedules (
    id         INTEGER PRIMARY KEY AUTOINCREMENT,
    title      TEXT    NOT NULL UNIQUE,
    start_time TEXT    NOT NULL,
    end_time   TEXT    NOT NULL,
    enabled    INTEGER NOT NULL DEFAULT 1,
    byday      TEXT    NOT NULL DEFAULT '',
    transport  TEXT    NOT NULL DEFAULT 'uucp',
    stations   TEXT    NOT NULL DEFAULT ''
);
