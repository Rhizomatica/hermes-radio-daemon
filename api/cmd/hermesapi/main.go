// Command hermesapi is radiod's Go API layer, built as a C archive
// (go build -buildmode=c-archive -tags radiod): radiod's C HTTP and
// websocket server calls these exports, and the handlers reach the daemon
// through api/radiod_api.h. Nothing here touches a socket.
//
// Users and sessions live in radiod's own SQLite database (internal/store,
// modernc.org/sqlite, pure Go, no cgo), which HermesInit opens: logins are
// checked here, in the process that faces the network. The standalone
// self-check lives in cmd/hermesapi-check.
package main

/*
#cgo CFLAGS: -I${SRCDIR}/../..
#include <stdlib.h>
#include <string.h>
#include "radiod_api.h"
*/
import "C"

import (
	"context"
	"github.com/Rhizomatica/hermes-radio-daemon/api/internal/caller"
	"log/slog"
	"os"
	"runtime/debug"
	"time"
	"unsafe"

	"github.com/Rhizomatica/hermes-radio-daemon/api/cgo/radio"
	"github.com/Rhizomatica/hermes-radio-daemon/api/internal/api"
	"github.com/Rhizomatica/hermes-radio-daemon/api/internal/config"
	"github.com/Rhizomatica/hermes-radio-daemon/api/internal/setup"
	"github.com/Rhizomatica/hermes-radio-daemon/api/internal/station"
	"github.com/Rhizomatica/hermes-radio-daemon/api/internal/store"
)

var router *api.Router

// HermesInit builds the router; radiod calls it once, after attaching the
// C API and before the first request. The Go heap gets a soft limit for
// the 1 GB Pi unless GOMEMLIMIT says otherwise.
//
//export HermesInit
func HermesInit() {
	if os.Getenv("GOMEMLIMIT") == "" {
		debug.SetMemoryLimit(64 << 20)
	}
	// Authentication needs the SQLite store. If it cannot be opened, the
	// router has no sessions: every caller is admin, so it answers only on
	// loopback (ServeRaw, WSOpen) and remote clients get 403.
	r := radio.Default()
	cfg := config.Load()
	st, err := store.Open(context.Background(), cfg.DatabasePath)
	if err != nil {
		slog.Error("cannot open the API database; /api/v2 serves without sessions", "error", err)
		router = station.NewRouter(r)
	} else {
		if made, err := setup.EnsureRoot(context.Background(), st); err != nil {
			slog.Error("cannot seed the root recovery account", "error", err)
		} else if made {
			slog.Warn("seeded the root recovery account; change its password", "username", store.RootUsername)
		}
		router = station.NewAuthenticatedRouter(r, st, setup.Config{SetupCodePath: cfg.SetupCodePath})
	}
	slog.SetDefault(router.Log) // any slog use in the layer goes to radiod's logger

	// The caller (main:caller_enable): it ticks always and does nothing
	// while off, so turning it on needs no restart of the layer. Without
	// the store it has no schedules, so it calls any time.
	if err != nil {
		st = nil
	}
	c := caller.New(r, st)
	c.Log = router.Log
	go c.Run(context.Background())
}

// HermesHTTP answers one request under /api/v2. Every string is C memory,
// read before returning; out's pointers are malloc'd here and freed by C.
//
//export HermesHTTP
func HermesHTTP(method, path, query, headers, peer, body *C.char, bodyLen C.size_t, out *C.radiod_api_http_out) {
	var b []byte
	if bodyLen > 0 {
		b = C.GoBytes(unsafe.Pointer(body), C.int(bodyLen))
	}
	status, ct, extra, resp := router.ServeRaw(C.GoString(method), C.GoString(path), C.GoString(query),
		C.GoString(headers), C.GoString(peer), b)
	out.status = C.int(status)
	out.content_type = C.CString(ct)
	out.extra_headers = C.CString(extra)
	out.body = nil
	out.body_len = 0
	if len(resp) > 0 {
		out.body = (*C.char)(C.CBytes(resp))
		out.body_len = C.size_t(len(resp))
	}
}

// HermesWSOpen checks an upgrade to /api/v2/ws: 0 accepts it (and the
// hello goes out), anything else is the HTTP status to refuse with.
//
//export HermesWSOpen
func HermesWSOpen(conn C.long, path, headers, peer *C.char) C.int {
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	r, err := api.RequestFromRaw(ctx, "GET", C.GoString(path), "", C.GoString(headers), C.GoString(peer), nil)
	if err != nil {
		return 400
	}
	return C.int(router.WSOpen(int64(conn), r))
}

// HermesWSMessage takes one text frame of a hermes.v1 connection; it
// returns at once (the command runs on the connection's goroutine).
//
//export HermesWSMessage
func HermesWSMessage(conn C.long, data *C.char, n C.size_t) {
	router.WSMessage(int64(conn), C.GoBytes(unsafe.Pointer(data), C.int(n)))
}

// HermesWSClose ends a hermes.v1 connection.
//
//export HermesWSClose
func HermesWSClose(conn C.long) {
	router.WSClose(int64(conn))
}

// main exists only because a c-archive must be a main package. radiod's C
// server drives the Hermes* exports above, so main is never called there;
// the standalone self-check lives in cmd/hermesapi-check.
func main() {}
