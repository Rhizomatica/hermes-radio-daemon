package schedule_test

import (
	"strconv"
	"testing"

	"github.com/Rhizomatica/hermes-radio-daemon/api/internal/testapi"
)

func admin(t *testing.T) (*testapi.Env, string) {
	e := testapi.NewAuth(t)
	e.SeedUser("root", "secret-pass-1", "admin")
	return e, e.Login("root", "secret-pass-1")
}

func TestCreateListGetUpdateDelete(t *testing.T) {
	e, tok := admin(t)
	r := e.DoAuth("POST", "/schedules", `{"title":"morning","start_time":"08:00","end_time":"10:30",
		"recurrence":{"byday":["MO","WE"]},"stations":["B0AH","B0AB"]}`, tok)
	if r.Status != 201 {
		t.Fatalf("create = %d %s", r.Status, r.Body)
	}
	sc := r.JSON(t)
	id := sc["id"].(float64)
	if sc["enabled"] != true || sc["transport"] != "uucp" || len(sc["stations"].([]any)) != 2 ||
		len(sc["recurrence"].(map[string]any)["byday"].([]any)) != 2 {
		t.Errorf("created = %v", sc)
	}
	if r := e.DoAuth("POST", "/schedules", `{"title":"morning","start_time":"01:00","end_time":"02:00"}`, tok); r.Status != 409 {
		t.Errorf("a second with the title = %d, want 409", r.Status)
	}
	r = e.DoAuth("GET", "/schedules", "", tok)
	if data, _ := r.JSON(t)["data"].([]any); r.Status != 200 || len(data) != 1 {
		t.Fatalf("list = %d %s", r.Status, r.Body)
	}
	// a PATCH changes only what it gives; an empty byday is every day
	r = e.DoAuth("PATCH", "/schedules/"+itoa(id), `{"enabled":false,"recurrence":{"byday":[]}}`, tok)
	if got := r.JSON(t); r.Status != 200 || got["enabled"] != false || got["title"] != "morning" ||
		got["start_time"] != "08:00" || got["recurrence"] != nil {
		t.Errorf("patch = %d %s", r.Status, r.Body)
	}
	if r := e.DoAuth("GET", "/schedules/"+itoa(id), "", tok); r.Status != 200 {
		t.Errorf("get = %d", r.Status)
	}
	if r := e.DoAuth("DELETE", "/schedules/"+itoa(id), "", tok); r.Status != 204 {
		t.Errorf("delete = %d", r.Status)
	}
	if r := e.DoAuth("GET", "/schedules/"+itoa(id), "", tok); r.Status != 404 {
		t.Errorf("get after delete = %d, want 404", r.Status)
	}
	if r := e.DoAuth("PATCH", "/schedules/999", `{"enabled":true}`, tok); r.Status != 404 {
		t.Errorf("patch of none = %d, want 404", r.Status)
	}
}

func TestValidation(t *testing.T) {
	e, tok := admin(t)
	for _, body := range []string{
		`{"start_time":"08:00","end_time":"09:00"}`,
		`{"title":"x","start_time":"8:00","end_time":"09:00"}`,
		`{"title":"x","start_time":"08:00","end_time":"24:00"}`,
		`{"title":"x","start_time":"08:00","end_time":"09:00","recurrence":{"byday":["MO","MO"]}}`,
		`{"title":"x","start_time":"08:00","end_time":"09:00","recurrence":{"byday":["XX"]}}`,
		`{"title":"x","start_time":"08:00","end_time":"09:00","transport":"smtp"}`,
		`{"title":"x","start_time":"08:00","end_time":"09:00","stations":["a b"]}`,
		`{"title":"  ","start_time":"08:00","end_time":"09:00"}`,
	} {
		if r := e.DoAuth("POST", "/schedules", body, tok); r.Status != 422 {
			t.Errorf("create %s = %d, want 422", body, r.Status)
		}
	}
}

func TestNext(t *testing.T) {
	e, tok := admin(t)
	if r := e.DoAuth("GET", "/schedules/next", "", tok); r.Status != 204 {
		t.Fatalf("next with none = %d, want 204", r.Status)
	}
	e.DoAuth("POST", "/schedules", `{"title":"all day","start_time":"00:00","end_time":"00:00","stations":["B0AH"]}`, tok)
	r := e.DoAuth("GET", "/schedules/next", "", tok)
	got := r.JSON(t)
	if r.Status != 200 || got["starts_at"] == nil || got["ends_at"] == nil || len(got["stations"].([]any)) != 1 {
		t.Errorf("next = %d %s", r.Status, r.Body)
	}
}

// Only an admin may change schedules; anyone logged in may read them.
func TestRoles(t *testing.T) {
	e, _ := admin(t)
	e.SeedUser("op", "secret-pass-2", "operator")
	tok := e.Login("op", "secret-pass-2")
	if r := e.DoAuth("POST", "/schedules", `{"title":"x","start_time":"08:00","end_time":"09:00"}`, tok); r.Status != 403 {
		t.Errorf("an operator's create = %d, want 403", r.Status)
	}
	if r := e.DoAuth("GET", "/schedules", "", tok); r.Status != 200 {
		t.Errorf("an operator's list = %d, want 200", r.Status)
	}
}

func itoa(f float64) string { return strconv.FormatInt(int64(f), 10) }
