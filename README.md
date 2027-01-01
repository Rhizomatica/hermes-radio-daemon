# hermes-radio-daemon

Radio control daemon for the [HERMES](https://github.com/Rhizomatica/hermes-net) network. Controls sBitx/zBitx hardware (Si5351, GPIO, WM8731 codec) and Hamlib CAT radios from a single binary. All SSB/FM/AM/DRM/CW/FT8/RTTY DSP runs directly in-process.

## Features

- **`hfsignals` backend** — embedded sBitx/zBitx DSP + ALSA path with all original hardware control (Si5351, GPIO, I2C, WM8731 codec)
- **`hamlib` backend** — Hamlib CAT/PTT control for IC-7100, IC-7300, FT-710, TS-480 and every other rig Hamlib supports
- **9 modulation modes**: LSB, USB, CW, **FM** (NBFM), **AM** (broadcast), **DRM** (Digital Radio Mondiale), **FT8**, **JS8**, **RTTY**, plus RADEv2 digital voice on top of USB
- **Digital text modes**: FT8 (8-FSK), JS8 (all four submodes), CW (Morse) and RTTY (Baudot FSK), CW and RTTY decoded as skimmers (every station in the passband), with unified websocket API and a real outbound text queue (`digi_send`)
- **SSB voice DSP chain**: 3-band pre-EQ, wideband compressor, pre-emphasis, DC block, limiter, and optional controlled-envelope SSB (sBitx)
- **RX voice DSP chain**: DC block, adaptive noise reduction (libspecbleach), AGC (SLOW/MEDIUM/FAST), soft limiter
- **Audio bridge** for websocket RX/TX streaming, RX/TX spectrum waterfall, and `.wav` recording — on both backends, sharing the same audio rings. csdr-based polyphase resampler (`audio_bridge.c`) decouples the rig USB codec rate from the daemon ring rate.
- **Optional operator-side headset** (`audio_headset.c`) — second pair of ALSA devices for users running the daemon on a dedicated box with a wired headset instead of (or in addition to) the browser audio.
- **Remote operation from Windows** — a native-CAT gateway (byte-transparent to the real rig, or a Kenwood TS-2000 emulation for radios without a CAT port) lets N1MM+ and other COM-port loggers drive the station over the network; see [Remote Operation from Windows](#remote-operation-from-windows)
- **Complete rig control surface** — every level, function and parameter the connected rig exposes (RF/mic gain, squelch, NB/NR/notch, preamp/attenuator, VOX, break-in, monitor, keyer speed, …) plus split, RIT/XIT, filter width, antenna, memory channels and tuner control. Discovered from the rig's own Hamlib capabilities, not hardcoded per model, and served identically over the websocket API, the network `rigctld` server and the web panel. See [Radio Controls](#radio-controls).
- **Up to 9 profiles** with frequency, mode, power, timeout, and digital-voice state
- **Single in-tree websocket server** speaking one JSON dialect for both backends, with `ws://` and `wss://` (TLS) support out of the box (no Mongoose dependency)
- **Station API** (`/api/v2` REST and the `hermes.v1` WebSocket, as specified in `api/spec/`): handlers written in Go (`api/`), linked into the daemon; the daemon's C code owns every socket. Off by default; see [Station API](#station-api-apiv2-hermesv1)
- **Mercury HF modem inside the daemon** (`enable_mercury`): keyed and fed audio by the daemon directly, its UI traffic on the daemon's websocket
- **Broadcast plane and position beacons** (`broadcast_enable`): radiod is Mercury's broadcast client, sending files as a RaptorQ carousel from a spool directory, filing the ones it receives, and sending and receiving the HERMES position beacon ([docs/BEACON-FORMAT.md](docs/BEACON-FORMAT.md)); see [Broadcast Plane and Position Beacons](#broadcast-plane-and-position-beacons)
- **ALE 2G** (`[ale] enable_ale`): MIL-STD-188-141B ALE through PC-ALE: listening, scanning, calls with the three-way handshake, AMD text, sounding, and a hand-off of the link to voice or to Mercury for UUCP and NNCP calls; a combining receiver hears scanning calls about 6 dB weaker than a standard one. Driven by the station API (`/api/v2/ale`, `ale.*`); see [ALE 2G](#ale-2g)
- **GPS tracks** (`gps_logging`): the station's positions and every station's beacons, recorded in fixed records and read by time range; see [GPS Tracks](#gps-tracks)
- WAV recording with remote start/stop on both backends
- INI configuration at `/etc/hermes/core.ini` and `/etc/hermes/user.ini`
- Optional CPU affinity pinning
- zBitx hardware profile support (different GPIO layout, BFO, TX/RX switching)

## Binaries

| Binary | Description |
|--------|-------------|
| `radio_daemon` | Main daemon (both backends compiled in) |
| `radio_client` | CLI client (SHM protocol, identical to sbitx_client API) |
| `sbitx_client` | Symlink → `radio_client` (backward compat) |

## Directory Structure

Sources are grouped by module, one directory each, as in mercury; every module
directory is on the include path, so `#include "x.h"` finds a header wherever
its module lives.

```
hermes-radio-daemon/
├── radio_daemon.c           main(): arg parse, backend detect, dispatch
├── radio/                   The radio
│   ├── radio.h              Unified radio + radio_profile structs (one per process)
│   ├── radio_backend.{c,h}  Backend vtable dispatch, PTT ownership
│   ├── radio_daemon_core.c  Backend-neutral run loop (signal handler, init, join)
│   ├── radio_controls.c     Hamlib-named levels/funcs/parms surface
│   ├── radio_pipeline.c     Per-backend capability descriptor
│   └── radio_media.c        Audio rings, WAV recording, spectrum FFT
├── hamlib/                  Hamlib backend (radio_hamlib, digital modes over a rig codec; trx_v1 CAT driver)
├── sbitx/                   HF Signals hardware backend (GPIO, I2C, Si5351, ALSA, encoders)
├── dsp/                     SSB DSP, FM/AM demodulators, DRM, digital modes, voice codecs
├── modem/                   Radio <-> data modem audio: modem_audio (8 kHz, PTT_SRC_MODEM)
│                            and its transports (RTP multicast, SHM, ALSA loopback)
├── audioio/                 Operator audio: audio_bridge (browser, csdr polyphase), headset
├── control_interfaces/      Control servers: CAT emulation (cat_server), rigctld
│                            (rig_server), SHM command dispatcher (radio_shm)
├── api/                     The station API (/api/v2 REST, hermes.v1): Go module (go 1.27.2)
│                            linked in as a C archive, and the radiod C API it calls (radiod_api.h)
├── gui_interface/           Transports and user interfaces
│   ├── radio_websocket.c    ws/wss server: radiod's own protocol; routes /api/v2 to api/
│   ├── websocket/           In-tree RFC 6455 server + HTTP + frame codec + TLS (OpenSSL)
│   ├── ui_hub.c             Module UI traffic (mercury's) for every transport
│   └── web/                 Self-contained demo HTML client (index.html)
├── common/                  INI configuration (cfg_utils), shared-memory helpers
├── include/                 SHM protocol headers (sbitx_io.h, radio_cmds.h)
├── utils/                   radio_client, ws_client, D-STAR/AMBE tools, check_symbols.sh
├── vendor/rade_c/           rade_c pure-C RADE V1+V2 library (freedv/rade_c)
├── vendor/opus_dnn/         Opus subset: LPCNet features, FARGAN vocoder, nnet core
├── vendor/ft8_lib/          Vendored ft8_lib (MIT)
├── vendor/minimodem/        Vendored minimodem FSK core (GPLv3)
├── vendor/hermes_shm/       Shared-memory rings, identical to mercury's copy
├── config/                  Sample core.ini and user.ini, a nine-profile example
└── tests/                   Unit tests: <module>/test_<unit>.c on Unity + fff (tests/tests.mk);
                             integration/: Go tests that drive the real radio_daemon
```

Each backend exposes its `radio_backend_ops` vtable (`hamlib_backend_ops` in
`hamlib/radio_hamlib.c`, `sbitx_backend_ops` in `sbitx/sbitx_core.c`); all
backend implementation functions are file-local statics. Adding a new
backend = one new file with a vtable.

## Dependencies

```bash
apt-get install libhamlib-dev libiniparser-dev libasound2-dev libfftw3-dev \
                libssl-dev libi2c-dev csdr libspecbleach-dev \
                libsndfile1-dev libsodium-dev meson ninja-build pkg-config
```

`libsodium-dev` gives the linked-in Mercury its session encryption (Mercury
1.9.27 and later). Without it Mercury builds without encryption, and the
daemon links as before.

`libfftw3-dev` includes the single-precision `fftw3f` library. `csdr` (the
library and its headers in `/usr/include/csdr/`) comes from the HERMES
package repository.

**libspecbleach** provides adaptive spectral noise reduction on RX.

**libdatachannel** and **libopus** (optional: `libdatachannel-dev` from the
HERMES package repository, with its `libjuice-dev`, and `libopus-dev`) carry
the radio's audio to browsers over WebRTC. radiod builds with them when both
are installed; without them `rtc.offer` answers `not_supported`.

**libcsdr** provides FM/AM modulation/demodulation, AGC, DC blocking, resampling, and filter design.

**mbelib-neo** (`-lmbe-neo`) provides the D-STAR AMBE 3600x2400 codec, encoder included: install
`libmbe-neo-dev` from the HERMES package repository (2.6.2+git20261020.a3c7bbd, upstream
[arancormonk/mbelib-neo](https://github.com/arancormonk/mbelib-neo) with the encoder and its
caller-owned `mbe_ambe2400_encoder` context, PR #85), not an older Debian package or fork. Building
it from source no longer works as it is: its CMake fetches pffft from a repository that is gone.

**Dream** (optional, for DRM mode): its console build, from the `main`
branch of `rafael2k/dream`, which reads and writes raw s16le on stdin and
stdout and transmits xHE-AAC. `CONFIG+=vendored-fdk` builds the fdk-aac it
carries, with xHE-AAC. `DEFINES+=USE_CONSOLEIO` builds the console receiver's
`--status-file`, the report radiod shows (lock, SNR, mode, services); a Dream
without it still works, with no report.
```bash
cd dream                     # your checkout of Dream, branch main
qmake6 CONFIG+=console CONFIG+=release CONFIG+=vendored-fdk DEFINES+=USE_CONSOLEIO dream.pro
make
sudo cp dream /usr/bin/dream
```

## Compilation

```bash
git submodule update --init   # vendor/mercury, the Mercury HF modem
make
```

Mercury (`vendor/mercury`, a submodule of Rhizomatica/mercury) is linked
into the daemon when it is checked out; `make` builds it there as
`libmercury_host.a`.  Without it (`git clone` with no `--recursive` and no
`submodule update`) the daemon builds as before, without the modem.

The ALE 2G receiver is built the same way from `vendor/pc-ale` (a submodule
of Rhizomatica/pc-ale, MIT): when it is checked out, `make` compiles its
word, FEC, codec and modem sources into the daemon with a C++17 compiler
(`g++`), and builds `ale_tool`.  Without it the daemon builds without ALE.

## Tests

```bash
make test                   # every unit test binary; fails if any test fails
make test SANITIZE=asan     # under AddressSanitizer + UndefinedBehaviorSanitizer
make test SANITIZE=tsan     # under ThreadSanitizer
make tests/dsp/test_mic_filter && ./tests/dsp/test_mic_filter   # just one
```

The unit tests use [Unity](https://github.com/ThrowTheSwitch/Unity) with
[fff](https://github.com/meekrosoft/fff) for fakes, the same framework as
mercury's tests (both vendored in `tests/`).  Each module's tests live in
`tests/<module>/test_<unit>.c` and link the sources they test directly;
`tests/tests.mk` has one rule per binary and `TEST_BINS`, the list `make
test` runs.  A test file:

```c
#include "unity.h"
#include "test_util.h"          /* test_msg(): formatted messages; TEST_REQUIRE() */
#include "dsp/mic_filter.h"

void setUp(void) {}             /* before every test */
void tearDown(void) {}          /* after every test */

static void test_zero_disables(void)
{
    TEST_ASSERT_EQUAL_INT32_ARRAY(expected, got, 64);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_zero_disables);
    return UNITY_END();
}
```

Unity's asserts end the test that fails (a `longjmp` back to `RUN_TEST`),
so they belong in the test's own thread: not in a forked child or another
thread, and not in one-time setup in `main()` (use `TEST_REQUIRE` there).
A test that races another thread should share state through atomics or a
lock: `make test SANITIZE=tsan` checks.  Races inside libraries are
suppressed, with a reason, in `tests/sanitizer-suppressions/tsan.supp`.

### The Go API layer

`api/` is the station's `/api/v2` REST API and `hermes.v1` WebSocket, written in
Go and linked into radiod as a C archive when `go` is on the `PATH` (`make`; without Go the
daemon builds as before and answers `/api/v2` with 503). radiod's C code owns the sockets and
calls the Go handlers. Turn it on with `main:api_v2_enable = 1`. With the session store open it
answers any client, and the caller's session role gates each operation; if the store cannot be
opened it falls back to answering loopback only. How to add operations and commands, the directory
layout and the rules:
**[docs/API-WRITERS.md](docs/API-WRITERS.md)**; new to it: [docs/ONBOARDING.md](docs/ONBOARDING.md).

```bash
make go-test            # the Go layer's unit tests, no radio or C needed
```

### Integration tests

```bash
make integration-test       # needs go (tests/integration/go.mod names the toolchain)
cd tests/integration && go test -run PTT -v ./...
```

`tests/integration` (Go, standard library only, as mercury's) runs the real
`radio_daemon`: each test starts its own on Hamlib's dummy rig (model 1),
with no sound card, in a temporary directory with its own `core.ini`,
`user.ini` and ports, drives it over the websocket (a small RFC 6455 client
in `clients_test.go`) and rigctl, and stops it with SIGTERM, requiring a
clean shutdown.  With mercury linked in, `mercury_test.go` also starts it
(`enable_mercury`, ALSA's `null` device) and talks to its TNC; without, that
test skips.  `RADIOD_BIN=/path/to/radio_daemon` tests another binary.

CI (`.github/workflows/ci.yml`) runs all of this on Debian 13, amd64 and
arm64, with and without mercury, on every pull request;
`tests/ci/install-deps.sh` installs the build dependencies there.

## Installation

```bash
sudo make install
```

Installs to `/usr/bin/` and `/etc/hermes/` (configs are only placed if they do not already exist):

- `/usr/bin/radio_daemon`
- `/usr/bin/radio_client`
- `/usr/bin/sbitx_client` → symlink → `radio_client`
- `/etc/hermes/core.ini`
- `/etc/hermes/user.ini`

### Sailfish OS

radiod runs natively on a Sailfish OS phone (aarch64, tested on Sailfish OS
5.2), with the rig on the phone's USB port. Hamlib drives the rig's
USB-serial chip itself, so the phone's kernel needs no driver for it. The
packages are at <http://debian.hermes.radio/sailfish/>.

1. On the phone, turn on developer mode (Settings → Developer tools), set a
   password, and open a terminal or `ssh defaultuser@<phone>`.
2. As root (`devel-su`), add the repository and install radiod:

   ```sh
   ssu ar hermes http://debian.hermes.radio/sailfish/aarch64/
   pkcon refresh
   pkcon install hermes-radio-daemon
   ```

   `pkcon` brings in the libraries the Sailfish repositories do not have:
   Hamlib, fftw, iniparser, i2c-tools, csdr, libspecbleach, mbelib-neo.
3. Plug in the rig and set it in `/etc/hermes/core.ini`. The rig's
   USB-serial chip is named by its USB ids and serial number;
   `cat /sys/bus/usb/devices/*/serial` lists them. An IC-7100 and an FT-710:

   ```ini
   radio_backend = hamlib
   ; IC-7100: CI-V is the CP2102 whose serial ends in A
   radio_model = 3070
   rig_pathname = "usb:10c4:ea60:IC-7100 NNNNNNNN A"
   serial_rate = 19200
   capture_device = hw:CARD=CODEC,DEV=0
   playback_device = hw:CARD=CODEC,DEV=0
   ```

   ```ini
   radio_backend = hamlib
   ; FT-710: CAT is the first UART of its CP2105; its codec plays stereo only
   radio_model = 1049
   rig_pathname = "usb:10c4:ea70:SERIAL"
   serial_rate = 38400
   capture_device = hw:CARD=Device,DEV=0
   playback_device = plughw:CARD=Device,DEV=0
   ```

4. Start radiod, and start it at boot:

   ```sh
   systemctl enable --now radiod
   ```

To update, as root: `pkcon refresh && pkcon update`.

radiod holds a wakelock while it runs, because Sailfish's autosleep
otherwise stops USB audio several times a second. The phone stays awake,
which costs battery. Building the packages yourself, and the details, are
in [packaging/sailfish/README.md](packaging/sailfish/README.md).

## Configuration

All configuration lives in two files under `/etc/hermes/`.

### `/etc/hermes/core.ini` — radio hardware

```ini
[main]
radio_backend = hfsignals       ; hfsignals or hamlib

; Hardware profile: sbitx or zbitx (GPIO layout, BFO frequency, TR switching)
hw_profile = sbitx              ; hfsignals only

; Hamlib model (only for hamlib backend), or trx_v1 for the HERMES trx_v1
; (radiod's own CAT driver, see "HERMES trx_v1" below)
radio_model = 3070              ; IC-7100; see rigctl -l for full list

; BFO frequency in Hz (defaults to per-profile value: 40035000 sbitx, 40048000 zbitx)
bfo = 40035000

bridge_compensation = 100       ; SWR bridge calibration
serial_number = 0
reflected_threshold = 25        ; vswr * 10, 0 = disabled

; Interfaces
enable_websocket = 0
enable_shm_control = 1

; WebSocket listener URL. ws://host:port for plaintext, wss://host:port
; to terminate TLS using the cert/key paths defined in radio.h
; (CFG_SSL_CERT and CFG_SSL_KEY — defaults /etc/ssl/certs/hermes.radio.crt
; and /etc/ssl/private/hermes.radio.key).
websocket_url = ws://0.0.0.0:8080

; Station API: /api/v2 (REST) and /api/v2/ws (hermes.v1) on the same
; listener. Needs a daemon built with Go (otherwise /api/v2 answers 503).
; With the session store open it answers any client; without it, loopback only.
api_v2_enable = 0
; Origins whose browser pages may call /api/v2 from elsewhere (CORS): * (the
; default) for any, or a list such as https://app.example.org
; http://192.168.10.5:3000 (space or comma separated, scheme://host[:port]).
; Cross-origin pages log in with a Bearer token; the session cookie stays
; same-origin, so no page can use a user's login without its token. Empty:
; same-origin only.
api_cors_origins = *
; Browser audio over WebRTC (hermes.v1 rtc.offer; builds with libdatachannel
; and libopus): at most webrtc_max_sessions at once, media on UDP ports
; webrtc_udp_min..webrtc_udp_max, bound to webrtc_bind_address (empty: any;
; set the Wi-Fi interface's address to keep media off other networks).
; Browsers offer mDNS (.local) addresses until a page has microphone
; permission; radiod resolves them through the system resolver, so install
; libnss-mdns (and avahi-daemon).
webrtc_max_sessions = 4
webrtc_udp_min = 50000
webrtc_udp_max = 50099
webrtc_bind_address =

; Logging: mercury's hermes_log, so radiod's, the Go API's and mercury's
; lines are one stream in one format:
;   19:32:12.668 [+0.306s] [INF] [mercury-link] mercury starting (...)
; to stderr (journald under systemd) and, with log_file, to a file.
;   log_level             trace | debug | timing | info | warn | error (default info)
;   log_component_levels  per component, on stderr: "hamlib=debug, api.http=warn"
;   log_file              also write to this file ("" for none)
;   log_jsonl             1: the file in JSONL ({"t":...,"lv":"INF","c":...,"m":...})
log_level = info
log_component_levels =
log_file =
log_jsonl = 0

; Audio bridge (works with both backends — hfsignals taps the
; embedded ALSA path; hamlib opens capture_device/playback_device
; as the rig USB codec and pumps audio through audio_bridge.c).
enable_audio_bridge = 0
audio_sample_rate = 48000      ; rate the daemon audio rings carry
rig_audio_rate    = 0          ; 0 = same as audio_sample_rate; set to
                               ;  the rig USB codec's native rate (e.g.
                               ;  48000) when it differs from the ring
                               ;  rate. audio_bridge resamples.
audio_period_size = 480        ; ALSA period, must be >= 256 for spectrum

; Optional operator-side headset (hardware) audio path. When BOTH
; device names are non-empty the daemon opens a second pair of ALSA
; devices and bridges them onto rx/tx_audio_ring, so an operator can
; run with a wired headset instead of (or in addition to) the browser.
; headset_capture_device  = hw:Headset,0
; headset_playback_device = hw:Headset,0
; headset_sample_rate     = 48000

; Mercury HF modem linked in (built when the vendor/mercury submodule is
; checked out): it runs inside the daemon on modem_audio, keying through
; the daemon, instead of as a separate modem.service over RTP. Its TNC
; ports and settings come from its own mercury.ini (audio and PTT there are
; ignored); mercury_args adds command-line options, e.g. -p/-b for other
; TNC ports. A daemon built without mercury reports enable_mercury as an
; error and runs without the modem.
; enable_mercury = 1
; mercury_config = /etc/mercury/mercury.ini
; mercury_args   =

[ale]
; ALE 2G (built when vendor/pc-ale is checked out; see "ALE 2G" below)
enable_ale = 0
start = monitor                 ; monitor (decode only), listen or scan
self_address =                  ; this station's ALE address (listen, scan)
auto_respond = 0                ; 0: a call waits for ale.accept
channel_file = /etc/hermes/ale-channels.ale   ; the scan list
scan_dwell_ms = 784             ; two word periods on each channel
handoff = voice                 ; a link gives the channel to voice
voice_mode = ssb                ; or rade
voice_idle_timeout_s = 120      ; a voice link with no keying and nothing heard ends
answer =                        ; addresses answered without ale.accept
sounding = tis                  ; automatic soundings: tis, or twas (not taking calls)
data_start_timeout_s = 120      ; a data link with no Mercury frame by then ends
data_idle_timeout_s = 60        ; and one quiet this long
stock_receiver = 1              ; PC-ALE's per-word receiver
combine = 4,8,16                ; combining receiver: words summed, each K 2-16

[main]

; Dream DRM receiver binary path
dream_path = /usr/bin/dream

; FT8/CW/RTTY message spool directory (consumed by digi_messages)
digi_spool_dir = /var/spool/hermes-digi

; WAV recording directory (start_recording / stop_recording websocket cmds)
recording_dir = /var/lib/hermes-radio-daemon

; Hamlib-only settings (ignored by hfsignals):
rig_pathname = /dev/ttyUSB0
serial_rate = 9600
ptt_type = RIG
capture_device = default
playback_device = default
; On a serial CAT port radiod holds RTS and DTR low (a rig that keys on them,
; e.g. an IC-7300 with USB SEND on RTS/DTR, would otherwise transmit for as
; long as the port is open), except a line used for PTT on that port.
; Extra Hamlib settings, as rigctl --set-conf takes them, override that and
; anything above, e.g. for an interface powered from DTR or a non-default
; CI-V address:
; hamlib_conf = dtr_state=ON,civaddr=0x94
; Hamlib's own log, in the journal: 0 none to 6, 3 (warnings) by default;
; 5 logs every CAT command and reply in hex, timestamped (as Mercury's key):
; hamlib_log_level = 5
; A rig that stops answering CAT for 5 s (its USB reset or was unplugged,
; or it was switched off) has its port closed and opened again, every 2 s
; and then up to every 30 s, until it answers; it is unkeyed then. The audio
; devices are reopened the same way. Name both so that they survive the
; rig coming back as a new USB device: a usb: path by ids and serial, or
; /dev/serial/by-id/..., and ALSA cards by name (hw:CARD=...), not number.

; sBitx per-band TX power: scale is the drive at which this radio's PA
; gives its most power on the band (what power 100 sends); calibrated = 1
; once tx_calibrate measured it (see "sBitx TX power" below):
; [tx_band3]
; f_start = 5700000
; f_stop = 6800000
; scale = 0.37
; calibrated = 0
```

#### sBitx TX power

`power_level_percentage` (the API's `power`) is a share of the PA's peak
power on the band: 100 is the peak, 50 half of it, 25 a quarter. Past its
peak an sBitx PA only gives less power, and more distortion, so nothing
drives it harder. Every mode is levelled to one full scale (a steady tone at
the voice chain's limit), so at power 100 a constant-envelope mode (CW, FT8,
JS8, RTTY, D-STAR) sends the peak power, and SSB, RADE and a modem's OFDM
reach it on their peaks.

Where the peak is depends on the radio and the band: on two sBitx at 7 MHz
it was at 0.35 and 0.45 of drive. `config/core.ini` ships, per band
(`tx_band0`-`tx_band9`, each inside one of the sBitx's low-pass filters,
which switch at 5.7, 8 and 18.5 MHz), a drive between the two, so an
uncalibrated radio is close. A `core.ini` with no bands, or with bands from
before (no `calibrated` line, when `scale` meant something else), gets these
at start-up, and radiod saves them. To measure a radio, tune a USB or LSB profile
into the band with a dummy load (or an antenna it is matched to) on the
output, and run `ws_client -c tx_calibrate` (or `POST /radio/tx-calibration`).
radiod keys a full-scale tone for a second at a time, raising the drive,
until the forward power stops rising; it saves that band's drive in
`core.ini` and logs each step. `get_tx_calibration` (or `GET /radio`'s
`tx_calibration`) gives its progress; `tx_calibrate_stop`, any unkey, a high
SWR or the SWR protection stops it without saving. The radio's own power
meter needs no calibration for this: only where its readings peak matters.

After each transmission radiod logs its peak against full scale and the
samples cut at the codec's range (`tx_peak` and `tx_clipped` in `GET /radio`).

### `/etc/hermes/user.ini` — profiles

The `config/user.ini` radiod installs has a station's two profiles,
profile0 for data and profile1 for voice.
`config/user-profiles.example.ini` has those two and seven more, one for
each kind of operation: FM, AM, DRM, digital voice, FT8, CW and RTTY.

```ini
[main]
current_profile = 0
default_profile = 0
default_profile_fallback_timeout = -1   ; seconds, -1 = disabled
step_size = 100                         ; frequency knob step in Hz
tone_generation = 0
; mercury_listen_mode = DATAC3          ; mercury's listen mode, as the API last
;                                       ; set it (PATCH /api/v2/modem/config);
;                                       ; unset: mercury's own (-m in mercury_args)

; ── profile0: SSB voice (full DSP) ──
[profile0]
freq = 7050000
mode = USB
operating_mode = 0
power_level_percentage = 100
mic_level = 50
rx_level = 100
speaker_level = 50
tx_level = 100
bpf_low = 300
bpf_high = 3000
agc = SLOW
compressor = ON
tx_preemphasis = ON
noise_reduction = OFF
digital_voice = 0
enable_knob_volume = 1
enable_knob_frequency = 1
enable_ptt = 1

; ── profile1: digital data (flat, no voice DSP) ──
[profile1]
freq = 7050000
mode = USB
operating_mode = 0
power_level_percentage = 100
mic_level = 50
rx_level = 100
speaker_level = 50
tx_level = 100
bpf_low = 300
bpf_high = 2800
agc = OFF
compressor = OFF
tx_preemphasis = OFF
noise_reduction = OFF
digital_voice = 0
enable_knob_volume = 1
enable_knob_frequency = 1
enable_ptt = 1

; ── profile2: NBFM (5 kHz deviation, 2m band) ──
[profile2]
freq = 145500000
mode = FM
operating_mode = 0
power_level_percentage = 100
mic_level = 50
rx_level = 100
speaker_level = 50
tx_level = 100
bpf_low = 100           ; not used in FM: the channel is +-bpf_high
bpf_high = 7000         ; 14 kHz Carson bandwidth (2×5k dev + 2×2k audio)
agc = SLOW
compressor = OFF
tx_preemphasis = OFF
noise_reduction = OFF
digital_voice = 0
; 5 kHz deviation and 750 us emphasis are a voice profile's defaults; a
; data profile (operating_mode = 1) is flat at 2.5 kHz unless set here
;fm_deviation = 5000
;fm_tx_emphasis = ON
;fm_rx_emphasis = ON
; voice squelch, opens at 10 dB SNR (unset: always open); CTCSS tone
; sent, and the tone the squelch wants (unset: none)
;fm_squelch = 10
;fm_ctcss_tx = 88.5
;fm_ctcss_rx = 88.5
enable_knob_volume = 1
enable_knob_frequency = 1
enable_ptt = 1

; ── profile3: Broadcast AM (MW band) ──
[profile3]
freq = 1000000
mode = AM
operating_mode = 0
power_level_percentage = 100
mic_level = 50
rx_level = 100
speaker_level = 50
tx_level = 100
bpf_low = 50            ; not used in AM: the channel is +-bpf_high
bpf_high = 10000        ; 20 kHz AM audio bandwidth
agc = SLOW
compressor = OFF
tx_preemphasis = OFF
noise_reduction = OFF
digital_voice = 0
enable_knob_volume = 1
enable_knob_frequency = 1
enable_ptt = 1

; ── profile4: DRM (Digital Radio Mondiale) ──
[profile4]
freq = 6095000
mode = DRM
operating_mode = 0
bpf_low = 0
bpf_high = 5200
agc = OFF
compressor = OFF
tx_preemphasis = OFF
noise_reduction = OFF
digital_voice = 0
enable_knob_volume = 1
enable_knob_frequency = 1
enable_ptt = 1

; ── profile5: Digital Voice (RADEv2) ──
[profile5]
freq = 7050000
mode = USB
operating_mode = 0
bpf_low = 300
bpf_high = 3000
agc = OFF
compressor = OFF
tx_preemphasis = OFF
noise_reduction = OFF
digital_voice = 1
enable_knob_volume = 1
enable_knob_frequency = 1
enable_ptt = 1
```

**Profile fields reference:**

| Field | Values | Description |
|-------|--------|-------------|
| `freq` | Hz (integer) | Operating frequency |
| `mode` | `USB`, `LSB`, `CW`, `FM`, `AM`, `DRM`, `FT8`, `JS8`, `RTTY` | Modulation mode |
| `operating_mode` | 0=full voice, 1=loopback, 2=controls only | I/O mode |
| `bpf_low` | Hz | Low edge of DSP bandpass filter |
| `bpf_high` | Hz | High edge of DSP bandpass filter |
| `agc` | `OFF`, `SLOW`, `MEDIUM`, `FAST` | RX automatic gain control |
| `compressor` | `OFF`, `ON` | TX wideband speech compressor |
| `tx_preemphasis` | `OFF`, `ON` | +6 dB/octave treble boost above 2 kHz |
| `fm_deviation` | Hz, 500-8000 | FM peak deviation at full scale; unset: 5000 for voice, 2500 for data (sBitx) |
| `fm_tx_emphasis` | `ON`, `OFF` | FM 750 µs TX pre-emphasis; unset: on for voice, off for data (sBitx) |
| `fm_rx_emphasis` | `ON`, `OFF` | FM 750 µs RX de-emphasis; unset: on for voice, off for data (sBitx) |
| `fm_squelch` | dB, 1-30 | FM voice squelch: opens at this signal-to-noise ratio in the RX filter; unset or 0: none. Voice profiles only (sBitx) |
| `fm_ctcss_tx` | Hz, 67.0-254.1 | FM CTCSS tone sent with the voice (a repeater's access tone); unset or 0: none. Voice profiles only (sBitx) |
| `fm_ctcss_rx` | Hz, 67.0-254.1 | FM tone squelch: the speaker opens only on this CTCSS tone; unset or 0: none. Voice profiles only (sBitx) |
| `noise_reduction` | `OFF`, `ON` | Off by default. Optional libspecbleach adaptive spectral denoiser on the received audio, on every backend: what the browser, the websocket stream and the speaker play, on a voice profile (`operating_mode = 0`) in USB, LSB, AM, FM and CW (the modem's profile is never denoised, and the digital-mode decoders get the audio as it is); `core.ini`'s `rx_noise_reduction_db` and `rx_noise_reduction_strength` set how much |
| `digital_voice` | `0`, `1` | Digital voice, in the codec `main:digital_voice_codec` selects |
| `dv_restore_mode` | a `mode` | Mode D-STAR digital voice returns to when switched off (kept by the daemon) |
| `power_level_percentage` | 0–100 | TX power, as a share of the transmitter's: on the sBitx of the PA's peak power on the band (see [sBitx TX power](#sbitx-tx-power)) |
| `mic_level`, `rx_level`, `speaker_level`, `tx_level` | 0–100 | ALSA mixer levels |

**Voice DSP (`compressor=ON`, `preemphasis=ON`, `noise_reduction=ON`) is automatically disabled when `digital_voice=1`.**

**Bandpass filter values per mode:**

| Mode | Typical bpf_low | Typical bpf_high | Bandwidth |
|------|-----------------|------------------|-----------|
| SSB voice | 50 | 3000 | 3.0 kHz |
| SSB data | 50 | 3000 | 3.0 kHz |
| FM (NBFM) | 100 | 7000 | 14 kHz (Carson rule: 2×5k dev + 2×2k audio) |
| AM | 50 | 10000 | 20 kHz (broadcast audio) |
| DRM | 0 | 5200 | the channel centred on the dial, +-bpf_high: 10.4 kHz for the 10 kHz channel |
| FT8 | 50 | 3000 | 3.0 kHz (SSB-based) |
| JS8 | 50 | 3000 | 3.0 kHz (SSB-based) |
| CW | 500 | 900 | ~400 Hz around pitch (700 Hz) |
| RTTY | 1300 | 1700 | ~400 Hz around mark/space (1585/1415 Hz) |

## Running

```bash
radio_daemon [-r /path/to/core.ini] [-u /path/to/user.ini] [-c cpu_nr] [-h]
```

Defaults: `-r /etc/hermes/core.ini` `-u /etc/hermes/user.ini`.

## Modulation Modes

### SSB (LSB / USB)

Standard single-sideband with the full voice DSP chain:
- **RX**: ADC → FFT → sideband filter → rotate → IFFT → DC block → noise reduction → AGC → limiter → DAC
- **TX**: Mic → DC block → pre-EQ → compressor → pre-emphasis → limiter → FFT → filter → sideband → rotate → IFFT → DAC
- **Controlled-envelope SSB** (`dsp/cessb.c`, sBitx, `main:tx_cessb_db`, 12 dB
  by default, 0 turns it off): the audio limiter does not limit what the amplifier sees. The SSB
  envelope of limited speech overshoots it by 40-70 %, so the transmitter has to
  be backed off for peaks. With `tx_cessb_db` set, the sideband-filtered signal
  goes back to time as its complex envelope. It is then driven that many dB
  into a clipper on the envelope and filtered again with the transmit filter.
  The overshoot that brings back is filtered and subtracted, which cannot put
  energy outside the passband. Only then is it mixed up to the IF (W9GR's
  method, as sdroxide has it). The envelope never passes what a steady
  full-scale tone gives. On recorded speech at 6 dB this is 2.9 dB more average
  power than the audio limiter driven as hard, at the same peak, and 3.8 dB at
  12 dB. Mic voice on USB and LSB only: never the modem's or a digital
  program's loopback audio, RADE, or the other modes.

### CW (Morse code)

The receiver is a skimmer (`dsp/sbitx_cw.c`): it decodes every CW station
in the passband at once, each at its own pitch and speed, so the rig needs
no CW filter and no tuning onto a station.
- **RX**: USB audio at 12 kHz → `dsp/tone_scan.c` finds the keyed carriers
  (narrow peaks well above the noise floor, over each second) → a channel
  per station: a mixer to its pitch, a Hann-weighted envelope filter a dot
  long, its own noise and peak levels → marks and gaps → its speed (a
  2-means split of the recent marks into dots and dashes) → Morse → one
  digi log entry per line, with the station's pitch as `offset_hz` and an
  approximate SNR. A line ends at a 1.5 s pause or about 40 characters.
- A new channel starts from the last 3 s of audio, so a station's first
  characters (its CQ) are not lost while the scan finds it. Steady carriers,
  voice and data tones on a channel are not Morse-timed and print nothing.
- **TX**: Text → Morse lookup → DDS sine + raised-cosine envelope → SSB TX,
  at `cw_wpm` (default 20, also each RX channel's first guess) and
  `cw_pitch` (default 700 Hz)

### NBFM (Narrow Band FM)

Uses csdr `fmdemod_quadri_cf` and `fmmod_fc`, with the audio chains of
`dsp/fm_audio.c` around them. The profile's kind decides the audio:

- **Data** (`operating_mode = 1` or `3`: Mercury and other modems): flat from
  20 Hz to 3.5 kHz within 0.5 dB end to end, with no limiter and no gain that
  moves. A modem's full-scale sample is the profile's peak deviation, at every
  tone of its band, and never more. Peak deviation 2.5 kHz by default, so a
  12.5 kHz channel holds it; `fm_deviation = 5000` for a 25 kHz one.
- **Voice** (`operating_mode = 0`, the mic): 300 Hz to 3 kHz, 750 µs
  pre-emphasis normalised at 1 kHz, a deviation limiter after it, then the
  3 kHz low-pass. Peak deviation 5 kHz by default.
- **Emphasis** (`fm_tx_emphasis`, `fm_rx_emphasis`): the standard 750 µs, TX
  pre and RX de exact inverses, so two sBitx are flat either way. On by
  default for voice, off for data. Set each to match the other end: a rig whose
  FM-D de-emphasises on RX but sends flat wants `fm_tx_emphasis = ON` and
  `fm_rx_emphasis = OFF`. The RX de-emphasis is normalised at 1 kHz, where rigs
  give their deviation. A data profile's TX pre-emphasis is normalised at
  3.5 kHz instead, so a modem's full scale still never deviates past the peak;
  two sBitx with both on are flat but 10.7 dB down.
- **RX**: IFFT IQ → discriminator → de-emphasis (if on) → band filters → the
  profile's deviation read at half of full scale → AGC (if on) → limiter
  (voice only) → squelch and tone squelch (voice only, if set) → output. The output
  clips at full scale, twice the profile's deviation. When it does on a
  carrier (noise alone always clips), the log says so at most every 5 s,
  with the far end's peak deviation.
- **Squelch** (`fm_squelch`, voice profiles only: a modem needs the noise):
  opens when the signal-to-noise ratio in the RX filter (`bpf_low` to
  `bpf_high`) reaches the level in dB. The ratio comes from the IQ's second
  and fourth moments (the M2M4 estimator for a constant envelope) averaged
  over 30 ms, so it does not depend on the RX gain or the AGC, and noise alone
  reads below 0 dB. It closes 2 dB under the level, after 150 ms, so a fade
  between syllables does not chop, and fades in and out over 5 ms. 6-10 dB
  suits most channels; a narrower filter reads higher for the same station.
- **CTCSS** (`fm_ctcss_tx`, `fm_ctcss_rx`, voice profiles only: a modem's
  band reaches down into the tones'): the standard tones, 67.0 to 254.1 Hz;
  a value outside that range (885 for 88.5) is logged and ignored. The tone
  sent takes 15 % of the peak deviation (750 Hz of 5 kHz) and the voice the
  rest, so the sum never deviates past the peak; the receive 300 Hz
  high-pass keeps it off the speaker. The tone squelch reads the
  discriminator mixed down by the tone through a 1.5 Hz low-pass, and opens
  when the tone is there at half the level we send or more, within 1 Hz of
  its frequency, for 150 ms on end: about half a second into a
  transmission, the time it takes to tell the nearest tones (67.0 and
  69.3 Hz) apart. It also wants a carrier at 6 dB SNR at least, since noise
  narrowed to 1.5 Hz reads as a slow tone; with `fm_squelch` set too, both
  must hold.
- **TX**: input → pre-emphasis (if on) → band filters → limiter (voice only)
  → deviation → fmmod → FFT → rotate → IFFT → DAC.
- The RF channel is ±`bpf_high`; keep it at or above deviation + 3.5 kHz
  (6000 for 2.5 kHz data, 8500 for 5 kHz).

### Broadcast AM

Uses csdr `amdemod_cf` (envelope detection) and `add_dcoffset_cc`:
- **RX**: IFFT IQ → sqrt(I²+Q²) envelope → DC block → AGC → limiter → output
- **TX**: Mic → DC block → DSB/SC → add carrier → FFT → rotate → IFFT → DAC
- Modulation depth controlled by mic gain (keep <1.0 for <100%)

### DRM (Digital Radio Mondiale)

The DRM channel is centred on the dial, as broadcast DRM is: the 10 kHz HF
channel is the dial +-5 kHz. **Dream** runs as a subprocess, its receiver and
its transmitter each in a directory of its own under `recording_dir`
(`drm-rx`, `drm-tx`), with the `Dream.ini` radiod writes there. Two threads
move the samples (`dsp/dream_proc.c`), so the DSP never waits on a pipe.

- **Receive**: the I/Q around the dial at 48 kHz, s16le stereo (I left, Q
  right), into `dream -n -I - -c 6 -O -mono` (I/Q, 0 Hz IF); the decoded
  audio back mono, upsampled to 96 kHz, to the speaker and loopback.
- **Transmit** (sBitx): the microphone (or loopback) audio at 48 kHz into
  `dream -n -t -I -mono -O -`, the profile's voice chain (compressor, EQ)
  left out. Dream's I/Q leaves it at a 6 kHz IF (its band-pass is a real
  filter around the IF, which folds at 0 Hz); radiod mixes it down onto the
  dial and sends both halves of the spectrum, as AM. A transmission starts
  Dream's transmitter, and receiving stops it.

- **The receiver's report**. Each time the receiver starts, radiod checks
  the output of `dream -n --help` for `--status-file`. If Dream is missing,
  the log gives the configured path and the error. In DRM receive mode radiod
  retries every five seconds, so installing Dream needs no daemon restart.
  When supported, Dream writes its receiver status to a file
  (`/dev/shm/radiod-drm-<pid>.json`) about once a second. In DRM, the state
  frame carries it as `drm_rx`, checked to be one JSON object and no older
  than 5 s. A `null` value means there is no fresh, valid report. A report
  with `signal: false` means the receiver is running without a lock.
  With a lock, check `snr`, `mer`, `wmer` and the sync flags (`io`, `time`,
  `frame`, `fac`, `sdc`, `msc`). An `O` indicates success, `*` a data error
  and `X` a CRC error. The report also includes the mode and services with
  label, codec and bitrate. The web page's Control tab shows the report
  alongside the transmitter settings.

The transmission's parameters are `core.ini`'s `drm_*` keys: robustness,
spectrum occupancy, MSC QAM, protection level, codec (xHE-AAC by default;
HE-AAC, AAC with SBR on a 12 kHz core; or AAC) and label. `digi_config`
sets them at run time (`{"cmd":"digi_config","key":"drm_codec","value":"HE-AAC"}`,
refused while transmitting; the next over uses them) and `digi_get_config`
reports them; the file and the command check them alike.

What each channel carries, in mode B with protection level 1:

| Channel | MSC | Bitrate | Codecs |
|---|---|---|---|
| 10 kHz (`drm_spectrum = 3`) | 16-QAM (the default) | 14.56 kbit/s | xHE-AAC, HE-AAC, AAC |
| 10 kHz | 64-QAM | about 21 kbit/s | the same, with some 6 dB more SNR |
| 5 kHz (`1`) | 16-QAM | 6.90 kbit/s | HE-AAC; xHE-AAC from about 6 kbit/s |
| 4.5 kHz (`0`) | 16-QAM | 4.8-6.0 kbit/s | HE-AAC only |

Between two sBitx stations on 40 m, about 10 dB of SNR decoded the 10 kHz
channel with 16-QAM and not with 64. In the 4.5 and 5 kHz channels the SDC
is 16-QAM: a 4-QAM one has no room for the label, nor for xHE-AAC's audio
entity, and Dream drops what does not fit. SSB rigs on Hamlib cannot pass a
DRM channel centred on their dial, so DRM is the sBitx's.

A ring with no room for what comes in drops it, and radiod logs that, at
most every 10 s (`Dream's receiver: N samples dropped going in, M coming
out`): a Dream that falls behind gets a broken stream.

To test the full audio path without a radio, run the software loopback with
an absolute path to the Dream console executable. It sends alternating tones
through Dream's encoder and decoder and checks the recovered audio.

```sh
make tests/dsp/test_drm
DREAM=/usr/bin/dream tests/dsp/test_drm
```

Check both the decoded tones and the receiver report. Some builds list
`--status-file` in their help and decode audio without writing any report.
For lock and MER, build Dream with `DEFINES+=USE_CONSOLEIO` as shown above.

Radiod sets `JACK_NO_START_SERVER=1` for Dream only. This keeps JACK startup
messages out of the raw sample stream when Dream enumerates audio devices.

For offline replay, set `RADIOD_DRM_DUMP=<prefix>` in radiod's environment.
The receiver writes I/Q input to `<prefix>.iq` and audio output to
`<prefix>.audio`. The transmitter writes audio input to `<prefix>.txaudio`
and I/Q output to `<prefix>.txiq`. All four streams are s16le at 48 kHz.
Use a RAM disk (`/dev/shm`) so the background writers can keep up.

### FT8 (Weak-signal digital mode)

Uses the vendored `ft8_lib` (`vendor/ft8_lib/`, MIT) in process:
- **TX**: Text → 77-bit LDPC → 8-FSK tones → GFSK @ 12 kHz → SSB TX
- **RX**: SSB USB demod → 12 kHz audio → a 15 s window every 2 s →
  `ft8_lib` decode → the digi log, `GET /digi/log` and the `digi` topic.
  On the sBitx the decode runs on its own thread, off the DSP core.
- When `ft8_lib` cannot decode a candidate, `dsp/ft8_js8.c` tries again
  with JS8Call's weak-signal techniques: LDPC feedback, noise-whitened and
  linear bit metrics, and adding up a station's repeated receptions. On
  real 40 m audio this decodes about 12 % more messages for about 3.5x the
  decode time.
- Then, as WSJT-X does, `dsp/ft8_subtract.c` subtracts every signal
  decoded from the window's audio and decodes what is left again, near
  where they were: the stations under and beside the strong ones. On a
  busy 40 m band this finds 6 % more messages, for about 25 % more CPU.
- A callsign sent hashed (`<...>`) is named once it has been heard in
  full, from the callsigns heard so far.
- `make ft8-bench` builds `tests/dsp/ft8_bench`, which measures all of
  this on a recording.
- With `pskreporter_enable`, the stations decoded (FT8 and JS8) are reported to
  [PSKReporter](https://pskreporter.info) (`dsp/pskreporter.c`), as WSJT-X
  does: the receiver is `callsign` at the GPS fix or the station's fixed
  position, each sender at most once an hour per band, one datagram every
  five minutes or so.
- The decodes also check the station's clock (`dsp/band_clock.c`, an idea
  from sdroxide). Each FT8 or JS8 decode says where its transmission started
  against this station's slot. Stations whose clocks are right scatter
  around this station's error, so the median of the largest group that
  agrees within half a second is that error. Stations sending off the UTC
  slots, as HERMES stations do with FT8, do not count. `GET /radio` reports
  it as `clock_offset_s` (null until enough decodes agree), and radiod logs
  a warning when it passes a second: FT8 and JS8 calls from a station whose
  clock is off that much go unanswered.

### JS8 (JS8Call's keyboard mode)

JS8 as JS8Call sends it, ported from JS8Call-improved (GPL-3.0), in its
four submodes: Normal (15 s), Fast (10 s), Turbo (6 s) and Slow (30 s),
those `js8_submodes` names (default `normal`):
- **RX**: `dsp/js8_worker.c` keeps the newest 32 s of audio and, on its
  own thread off the DSP core, decodes each submode's period of it every
  2/15 of a period (Normal: 15 s every 2 s, as FT8). Every submode has
  FT8's frame shape, so ft8_lib's waterfall serves, set to the submode's
  symbol; `dsp/js8_rx.c` searches for JS8's Costas
  arrays and reads the tones without FT8's Gray map, in JS8Call's three
  passes: after each, what decoded is subtracted from the audio
  (`dsp/ft8_subtract.c`, as plain FSK) and the next finds the stations it
  hid; `dsp/js8_frame.c` is
  JS8's frame (12-bit CRC, the (174,87) LDPC code, which is not FT8's);
  `dsp/js8_msg.c` unpacks what each frame says as JS8Call shows it
  (heartbeats, CQs, directed messages, Huffman-coded text and text
  compressed against JSC's 262144-word list) → the digi log as mode
  `JS8`, with the callsigns and grid each frame names.
- `tests/dsp/test_js8_recordings` decodes JS8Call's own test recordings.
- **TX**: `digi_send` text, as typed in JS8Call (`CQ CQ CQ IM58`,
  `@HB HEARTBEAT`, `EA1A SNR?`, `EA1A hello`), becomes JS8Call's frames
  (`js8_msg_pack`, its `buildMessageFrames`: heartbeats, directed commands,
  compound callsigns, Huffman or JSC text, a buffered command's checksum),
  from `callsign` in the station's 4-character grid. JS8 has no `-` in
  callsigns, so a HERMES SSID goes out in JS8's compound form: `PU2UIT-2`
  sends as `PU2UIT/2`. Each frame goes out
  in its own UTC period of the first enabled submode, at JS8Call's start
  delay, so JS8Call's receivers decode it; PTT keys 0.3 s before the slot.
  The tones are 79 of continuous-phase FSK from 1500 Hz, made a sample at
  a time on the sBitx.

### RTTY (Radio Teletype — 45.45 baud FSK)

The receiver is a skimmer too (`dsp/sbitx_rtty.c`): every RTTY station of
the configured baud and shift in the passband, wherever its tones are.
- **RX**: USB audio at 12 kHz → `dsp/tone_scan.c` finds the FSK signals (two
  narrow peaks a shift apart, with less between them) → a channel per
  station: each tone mixed to DC and averaged over a bit, each against its
  own recent peak (threshold correction for selective fading) → a UART per
  polarity; the polarity whose frames check gives the text (so a station
  sending reversed decodes too) → ITA2 with unshift-on-space → one digi log
  entry per line, with the station's mark tone as `offset_hz`. A line ends
  at CR/LF, 2 s without a character, or about 70 characters.
- **TX**: Text → Baudot encoding (5-bit + start/1.5 stop, the vendored
  `minimodem` codec, GPLv3) → FSK tone generator @ 96 kHz → SSB TX, at
  `rtty_mark` and `rtty_shift`
- `rtty_baud` (default 45) and `rtty_shift` (default 170) also set what RX
  looks for; `rtty_mark` is for TX only

### Digital Voice (RADEv2)

Neural-network-based digital voice codec. Activated per-profile with `digital_voice = 1`. Runs entirely inside the daemon, in C: speech ↔ features with the LPCNet feature extractor and FARGAN vocoder from the vendored Opus subset at `vendor/opus_dnn/`, and features ↔ modem signal with the rade_c RADE V2 encoder/decoder at `vendor/rade_c/` (from https://github.com/freedv/rade_c). No external programs (such as `lpcnet_demo` or `/opt/radae`) are needed. The full voice DSP chain (compressor, pre-emphasis, noise reduction) is automatically bypassed when `digital_voice = 1`.

`main:digital_voice_codec` in `core.ini` picks what digital voice runs: `RADEV2` (the default) or `DSTAR`. The HERMES web interface's Digital voice switch (`set_digital_voice`) follows it; switching is refused while transmitting. `DSTAR` needs the sbitx backend (on hamlib rigs D-STAR remains a mode, not digital voice). With `DSTAR`, switching digital voice on puts the profile in `DSTAR` mode and switching it off puts it back in the mode it had; `get_digital_voice` reports whether the profile is in `DSTAR`. A change of codec in the file carries each profile's digital voice over at the next start. Change it at run time over the websocket with `{"cmd": "digi_config", "key": "digital_voice_codec", "value": "DSTAR"}`: profiles with digital voice on stay on, in the new codec.

#### Voice encryption

Opt-in, for nets where encryption is permitted; it is not on amateur bands. Every station on the net loads the same 256-bit key from `main:voice_key_file` (32 raw bytes or 64 hex digits, chmod 600). `digi_get_config` reports `voice_key_loaded` and a `voice_key_fingerprint` to compare stations by.

- `main:dstar_encrypt = 1`: D-STAR. The AMBE voice bits are XORed with ChaCha20 keystream, the per-over nonce rides in the DV header and in slow-data sync blocks (`dsp/dstar_voice.h`).
- `main:rade_encrypt = 1`: RADE V2 (`dsp/rade_voice.h`). The modem's latent is mixed per carrier by keyed 2x2 unitaries, fresh every 40 ms frame. Two extra carriers, one either side of RADE's 14 (1000 and 2000 Hz), carry the over's nonce and frame counter in the clear, so a receiver locks within about 1 s (2-3 s near the lowest SNR) wherever it joins, with no gap in the speech and no clock shared between stations. A clipper takes the scrambled signal back to stock RADE V2's 3.5 dB PAPR. `utils/rade_crypt_sim.c` (`make rade_crypt_sim`) measures it over simulated HF channels.

Either way, with no key loaded an over goes out as silence, never in the clear. A receiver with the key decrypts; one without it, or with another key, mutes the over instead of playing noise, and clear overs play as before. The status frame's `dstar_crypto` and `rade_crypto` say which: 0 clear, 1 decrypting, 2 acquiring, 3 encrypted without a key, 4 key mismatch. Both keys can be set at run time with `digi_config` (`dstar_encrypt`, `rade_encrypt`).

### Unified Digital Mode WebSocket API

All three digital text modes (FT8/CW/RTTY) share a common interface:

```json
// Queue a message for TX (mode selected by active profile)
{"cmd": "digi_send", "text": "CQ CQ DE CALLSIGN GRID"}

// Get recent decoded/transmitted messages
{"cmd": "digi_messages", "count": 20}

// Get current digital mode configuration
{"cmd": "digi_get_config"}

// Set digital mode parameters
{"cmd": "digi_config", "key": "cw_wpm", "value": 25}
{"cmd": "digi_config", "key": "rtty_baud", "value": 45}
{"cmd": "digi_config", "key": "rtty_mark", "value": 2125}
```

**Digi config keys:**

| Key | Applies to | Default | Range |
|-----|-----------|---------|-------|
| `cw_wpm` | CW | 20 | 5–60 |
| `cw_pitch` | CW | 700 Hz | 300–1000 |
| `rtty_baud` | RTTY | 45 | 45–300 |
| `rtty_mark` | RTTY | 1585 Hz | 500–3000 |
| `rtty_shift` | RTTY | 170 Hz | 85–850 |

**Spool**: all messages go to `/var/spool/hermes-digi/spool.log` in one-line format:
```
FT8 rx 14.074: CQ YL3JG KO26
CW rx 14.025: CQ DE CALLSIGN K
RTTY tx 14.080: CQ CQ DE HERMES TEST
```

## ALE 2G

To set up and operate a station with ALE (2G or 4G), see the
[ALE user guide](docs/ALE-USER-GUIDE.md). This section is the reference.

With `enable_ale = 1` in `[ale]`, radiod runs ALE 2G (MIL-STD-188-141B
Appendix A: 8-FSK, 125 baud, 392 ms words) on the radio's audio, in one of
three modes (`start`, and the station API's `ale.start`/`ale.stop`):

- **monitor**: the receivers only; each word decoded is logged and is an
  `ale.events` event. ALE never transmits, tunes or answers.
- **listen**: PC-ALE's link layer, idle on the radio's channel (in USB): it
  answers calls for `self_address` and places calls.
- **scan**: the same, scanning the channels of `channel_file` (PC-ALE's
  format: one channel a line, `rx_hz[:tx_hz] [USB|LSB] [label]`;
  [config/ale-channels.ale](config/ale-channels.ale) is an example with three
  40 m channels).

In listen and scan ALE owns the radio: other clients' frequency, mode,
filter, profile and PTT changes are refused (`busy` on the station API,
`RPRT -9` on rigctld) until `ale.stop`, which tunes the radio back to the
operator's frequency and mode; ALE's own tuning is never saved. A PTT off
from any client stops ALE too. A call for this station waits for `ale.accept`
(or `ale.reject`) unless `auto_respond = 1` or the caller is in `answer`
(addresses separated by commas: on a remote its gateway, on the gateway its
remotes); one not answered in `accept_timeout_s` (20) is dropped with
nothing sent. Sounding is manual (`ale.sound`) unless `auto_sounding = 1`.
A sounding is TIS ("here, calls welcome"), or TWAS ("here, but not taking
calls", for a station that only sounds to be heard, as a beacon):
`ale.sound` with `{"twas": true}`, and `sounding = twas` for the automatic
ones. Other stations' soundings, in every mode, are `sounding` events with
the station's whole address, TIS or TWAS, and the votes; heard TWAS
soundings count in the channel-quality table like TIS ones.
Once a link is up, `handoff = voice` lets others key on the channel, in SSB
or RADEv2 (`voice_mode`), until the link ends; ALE still holds the
frequency. A call says what it is for with `handoff` (`data` or `voice`, and
`voice_mode` `ssb` or `rade`) on `ale.call`, sent as a token at the front of
its AMD (`^D`, `^V:SSB`, `^V:RADE`): the station called hands the link the
same way. A voice link stays up while anyone keys here or speech is heard,
and ends after `voice_idle_timeout_s` (120) of neither, or with either
side's `ale.terminate`.

**Data over ALE.** While ALE listens or scans, a UUCP or NNCP call over the
air (`POST /api/v2/queue/call`, an SOS) first links with the station by ALE.
The station's callsign is its ALE address, and the call's AMD carries `^D`,
which asks for data. Once linked, the channel is Mercury's on both stations:
the caller runs its `uucico` or `hermes-nncp-call` on it as always, and the
station called, its Mercury listening as always, takes the session. When the
call ends the caller ends the link, once the channel has been quiet for
10 s, so the termination cuts no frame. A link from a station in `answer`
is data too, even when its `^D` was lost: AMD is sent once in a call, and a
station scanning may miss that word. ALE hears none of its own words
meanwhile, so radiod follows the session by its keying. A data link with no
Mercury frame within `data_start_timeout_s` ends, and so does one quiet for
`data_idle_timeout_s`. Calls to several stations go one after another, and a
call over TCP goes straight out. `GET /ale` shows `handoff: data` while a
data link is up.

**The caller.** With `caller_enable = 1` in `[main]`, radiod places the
station's calls itself, in place of a gateway's `caller.sh`:
- **Who:** only the stations it holds traffic for, the oldest job first, one
  call at a time, over ALE when ALE owns the radio.
- **When:** inside the windows of `/api/v2/schedules`, or any time when no
  schedule is enabled.
- **Retries:** a call that leaves its jobs queued failed. The station is
  tried again after `caller_retry_interval_s` (60), each wait twice the one
  before give or take half, for `caller_retries` (5) attempts; then it waits
  for new traffic for it.
- **Central server:** the `uucico_tcp_systems` are called every
  `caller_central_interval_s` (315), as `caller.sh` did.
- **Polling:** `caller_poll_s` (0, off) calls a station of an open window not
  called for that long even with nothing for it, for remotes that don't call
  by themselves.

On a remote, the same caller calls its gateway when it has traffic for it.
With ALE listening or scanning, no call starts within `caller_busy_hold_s`
(30) of others last heard on the channel (`GET /ale` `channel_heard_at`):
ALE words, or a signal over the noise, while this station is in no call of
its own. A call over ALE says how much is queued for the station called
(`^Q:n`, about 4ⁿ kB), and an SOS's calls say so (`^SOS`) and don't wait for
the busy hold. Stop `caller.service` on a station where radiod calls.

The station API (`/api/v2`, operator role to act): `GET /ale` and the
`ale.state` topic, `GET /ale/events` and the `ale.events` stream, and
`POST /ale/start`, `stop`, `call` (`{"to": "ABCH", "amd": "QSY 7102"}`),
`accept`, `reject`, `terminate`, `sound`, with the matching `ale.*` commands
([docs/API-REFERENCE.md](docs/API-REFERENCE.md)). `ale.html`, installed with the web
page, is an operator's page on them.

The receivers listen on the radio's RX audio. That is the same 8 kHz feed Mercury and the RTP stream get: before
noise reduction and AGC in SSB and data modes, after AGC in FM, and the
decoded speech in D-STAR and RADE modes, where ALE hears nothing. Each word
is logged with the receiver that decoded it:

```
[ale] TO BOB: stock receiver, 42/48 unanimous votes, 0 corrected (314.77 s into the audio)
[ale] TO BOB: combining 16 words, 40/48 unanimous votes, tone 2.8 dB over the others (76.00 s into the audio)
```

Two receivers run side by side, on PC-ALE (`vendor/pc-ale`):

- **stock** (`stock_receiver = 1`, the default): PC-ALE's per-word
  demodulator, which decodes as a standard ALE radio does.
- **combining** (`combine = 4,8,16`, the default): a scanning call repeats
  one word many times, so for each K listed the tone energies of K repeated
  words are summed before the ordinary decode. The receiver finds the symbol
  timing and the word start itself, decodes at Golay correction power 2,
  needs 33 unanimous votes of the 2/3 majority voter and a TO, TIS or TWAS
  preamble. It accepts a word only when it decodes the same word again one
  word later on the same timing grid. Nothing changes on the air: it hears
  any standard ALE station's scanning call.

A word is logged once per run of repeats. Measured between two sBitx radios
into dummy loads, a 32-word scanning call sent over RTP at falling levels,
the SNR in 3 kHz, three calls a level:

| SNR | stock | K=4 | K=8 | K=16 |
|---|---|---|---|---|
| -5 dB | 3/3 | 3/3 | 3/3 | 3/3 |
| -8 dB | 1/3 | 3/3 | 3/3 | 3/3 |
| -11 dB | 0/3 | 3/3 | 3/3 | 3/3 |
| -14 dB | 0/3 | 0/3 | 2/3 | 3/3 |
| -17 dB | 0/3 | 0/3 | 0/3 | 0/3 |

No wrong words were decoded, and nothing in 10 minutes of the channel with
no call. K=16 takes about 6 s of call to decide at its limit; a strong call
is decoded within a word or two by every receiver.

On a Raspberry Pi 4 the ALE thread takes 22 % of one core, nearly all of it
the stock receiver, which attempts a decode every 16 samples; the combining
receiver at K = 4, 8 and 16 takes about 3 % (from the two receivers' split
measured on a PC). `stock_receiver = 0` leaves only the combining one.

In listen and scan the link layer hears every word of the stock receiver, and
a combining receiver's word only while idle or scanning, when the stock one
has heard nothing for 16 word periods: after a call the combining window
goes on decoding its words, which in a handshake reads as a busy channel.

Measured on two sBitx radios and an IC-7100 into dummy loads, 7050 kHz,
under 4 W: calls linked in 16-19 s, sBitx to sBitx and sBitx to IC-7100 both
ways, with AMD; reject, terminate and a scanning station (two channels) all
worked; rigctld's PTT was refused while ALE listened and allowed in the voice
hand-off. A transmission ends with `tx_tail_ms` of silence before ALE unkeys
(120 ms on the sBitx, 300 ms on Hamlib rigs: the IC-7100 cut its last word
at 120). The design, the open items and what is still to come (a hand-off to
Mercury, LQA from sounding) are in [docs/ALE-DESIGN.md](docs/ALE-DESIGN.md).

`ale_tool` (built with the submodule, not installed) works on raw audio
files: mono, signed 16-bit little-endian, 8 kHz, the RTP RX stream's audio:

```bash
ale_tool gen -w 32 BOB call.raw     # a 32-word scanning call TO BOB
ale_tool rx call.raw                # the words both receivers decode in it
```

## Broadcast Plane and Position Beacons

With `broadcast_enable = 1` in `[main]`, radiod is Mercury's broadcast
client, the role hermes-broadcast's `broadcast_daemon` used to have, with the
same features either way Mercury runs:

- **Mercury as its own process** (`modem.service`): radiod is the client on
  Mercury's KISS broadcast port (`broadcast_host:broadcast_port`,
  127.0.0.1:8100) and reconnects whenever Mercury restarts. It encodes the
  carousel itself, at `broadcast_mode`.
- **Mercury inside radiod** (`enable_mercury = 1`): direct calls
  (`modem/mercury_link.c`), no port. Mercury runs the carousel itself, at its
  listen mode, and hands up what it receives; `broadcast_host`,
  `broadcast_port` and `broadcast_mode` are not used. An ARQ session stops a
  file on the air, and the spool sends it again afterwards.

- **Sending files** (`modem/bcast_spool.c`):
  - the oldest file in `broadcast_tx_dir` goes out as a RaptorQ carousel, in
    Mercury's listen mode (`broadcast_mode` over the KISS port);
  - `<name>-<N>_frames.<ext>` sends N frames and then removes the file, and a
    file without that runs until it is removed;
  - receivers file it under `<name>.<ext>`.
  - The carousel is Mercury's own codec (`datalink_broadcast/bcast_file.h`), so
    it interoperates with every Mercury station.
- **Receiving files:** each file a carousel completes appears whole in
  `broadcast_rx_dir` under the name it was sent with. The installer's
  `hermes-broadcast-send` and `hermes-broadcast-rx` (NNCP over the broadcast
  plane) use these two directories.
- **Beacons** (`modem/beacon_tx.c`):
  - with `beacon_enable` (default off), a beacon goes out every
    `beacon_interval_s`, and every `beacon_emergency_interval_s` while an
    emergency code is set, enabled or not;
  - it carries `callsign` and the GPS fix, or the fixed
    `station_latitude`/`station_longitude`;
  - received beacons go into the digital-message log (mode `BEACON`) and
    become their callsign's last-known position, kept in `recording_dir`;
    with `gps_logging`, each is also a point of that station's track.
  - The format is [docs/BEACON-FORMAT.md](docs/BEACON-FORMAT.md).
- **The SOS over UUCP and NNCP:** an emergency code set over the API also goes
  to each station of `sos_recipients`, as the same compact beacon, over the
  transport that reaches it, and this station calls each of them in turn, by
  name. A call already in progress is waited for, up to an hour. Clearing it
  sends "emergency over" (code 31) the same way. This works without the
  broadcast plane too: then no beacon goes on the air, and the SOS goes to
  `sos_recipients` only.
  - At the other station, UUCP or NNCP runs `dec_beacon` (installed with
    radiod), which leaves the frame in `/var/spool/hermes/in/dec_beacon/`;
    radiod there takes it within a second, as a beacon heard on the air, with
    "via uucp" or "via nncp" in the log, broadcast plane or not.
  - The handler's one argument is the time the SOS was set (unix
    milliseconds, digits only, since the sender chooses it). radiod takes the
    beacons in that order, so an SOS and its "emergency over" apply in the
    order they were set, however the transports deliver them.
  - The directory must be writable by the user each transport runs handlers
    as, and readable and writable by radiod, which removes each file it takes
    (one it cannot read or remove is logged once and left alone); the
    installer sets that up, and allows `dec_beacon` in UUCP's `commands` and
    NNCP's handlers.

## GPS Tracks

With `gps_logging` (core.ini, or `PATCH /api/v2/gps/settings`), radiod records
tracks (`gps/gps_track.h`):

- this station's: a point every `gps_sample_interval_s` while it moves, none
  while it stays within 10 m but one every 5 minutes, and one at once on a new
  fix type or a fix found again;
- every other station's, from the position beacons heard from it.

A track is a directory of files, one per period aligned to UTC and named by
its start (`gps-YYYYMMDDTHHMMSSZ.trk`): `gps_file_period_s` for this
station's, in `gps_log_dir`, and a day for another's, in
`gps_log_dir/stations/<CALLSIGN>/`. A point is a fixed 24-byte record (time,
position, altitude, accuracy, fix, emergency code), so a time range picks its
files by name and finds its first point by binary search, and counting a
range's points reads none of them. Past `gps_log_max_mb`, all tracks
together, the oldest files go.

`GET /api/v2/gps/track` reads a track by time range; a trip is a named time
range of it.

## Audio Bridge

The audio bridge streams RX/TX audio over websocket and works with **both backends**:

- **hamlib**: `radio_media.c` captures from `capture_device` ALSA (the rig
  USB codec at `rig_audio_rate`) → `audio_bridge` → `rx_audio_ring` at
  `audio_sample_rate` → websocket broadcast. Websocket TX → `tx_audio_ring`
  → `audio_bridge` → `playback_device`. `audio_bridge.c` owns the rate
  conversion via csdr's `rational_resampler_ff` (windowed-sinc polyphase
  taps — same call pattern as the existing 48→96 kHz loopback path in
  `dsp/sbitx_dsp.c`), so the rig native rate can differ from the daemon
  ring rate.
- **hfsignals/sBitx** uses the same bridge to resample 96 kHz DSP audio
  to the configured ring rate on receive and back to 96 kHz on transmit.
  Recordings and spectrum data use the ring rate.

Both WebRTC and legacy binary audio require the sending WebSocket connection
to hold PTT while the radio is in TX. Key and send on the same connection.
The sBitx clears queued microphone audio on release. Its optional local
headset cannot refill that queue during receive.

Enable with `enable_audio_bridge = 1` in `core.ini`. Common knobs:

- `audio_sample_rate` (default 48000) — rate of the daemon audio rings,
  recording WAVs, spectrum FFT, and websocket binary frames.
- `rig_audio_rate` (default 0 = same as `audio_sample_rate`) — native rate
  of the rig-facing ALSA device. Use when the rig USB codec forces a rate
  that differs from the ring rate.
- `audio_period_size` (default 480) — ALSA period frames; ≥ 256 keeps the
  spectrum waterfall fed.

On the sBitx, the in-process modem and RTP modem path (`modem_audio`)
supply silence during prebuffering, underruns and PTT release. This keeps
the DSP on modem input until the backend finishes unkeying. A separate
rig-control PTT command alone does not select this audio path.

With SHM control enabled, run `radio_client -c get_tx_audio_queued` to read
the number of mono PCM samples in `tx_audio_ring` without consuming them.
For example, 480 samples at 48 kHz represent 10 ms. An unsupported query or
a timeout exits with an error. Zero describes only that ring at the instant
of the read. It says nothing about connected clients, later writes, modem
and digital voice queues, or samples already in the DSP or sound card.

### TX meter snapshot

`GET /api/v2/radio` and WebSocket topic `radio.state` carry the same
snapshot in `tx_meter`. Replace the entire object when it arrives in a
delta. Its sequence belongs to the meter, independent of the event sequence.
Discard old readings on reconnect or re-key. Account for network delay
and expire readings locally if updates stop. The top-level `fwd_w` and
`swr` mirror their individual readings. `ref_w` requires a valid pair.
On Hamlib this is an estimate from SWR. A relative meter can supply a
ratio but cannot supply watts.

With SHM control enabled, `radio_client -c get_tx_meter` reads one published
poll as JSON. It never requests a device read or changes PTT. A successful
read during transmission can look like this.

```json
{"tx":true,"tx_valid":true,"tx_epoch":782345678,"seq":103,"age_ms":23,"fresh":true,"valid":true,"fwd_valid":true,"swr_valid":true,"fwd_unit":"W","swr_unit":"ratio","fwd_w":10.0,"swr":1.5}
```

Check the process exit status, then require `valid == true` for a usable
pair. Invalid readings are JSON `null`. A successful command can report
RX, a pending first poll, a partial result or a failed poll.

| Field | Meaning |
| --- | --- |
| `tx`, `tx_valid` | Boolean daemon TX state and whether it is known. A failed Hamlib PTT read leaves the fallback state unconfirmed. On sBitx this is the software state. |
| `tx_epoch` | Unsigned 64-bit monotonic microseconds identifying the observed TX period. Zero before the first TX. Retained in RX. A new key or recovery of TX after unknown state starts a new epoch. |
| `seq` | Unsigned 32-bit revision local to the daemon. Advances on a TX or validity transition, each completed TX poll including failures, and revocation of a reading. Wraps modulo 2³². Stable during idle RX. |
| `age_ms`, `fresh` | Integer elapsed milliseconds since the poll started on CLOCK_MONOTONIC, or null until a poll or in RX. Fresh means less than 300 ms old. A failed attempt can be fresh. |
| `fwd_w`, `swr` | Forward watts and SWR as a ratio, in tenths resolution. Each requires its own validity flag. A normalized power meter cannot supply watts. |
| `valid` | Both readings are valid and fresh from the same poll in a known TX period. |

The optional sBitx `bridge` object is present only for a complete, fresh
detector read during confirmed TX. A low-level poll can include
`"bridge":{"fwd_raw":25,"ref_raw":5,"compensation":100,"fwd_mw":25,"ref_mw":1}`
while `fwd_w` still shows 0.0, `swr` is null and `valid` is false.
Both raw values are unsigned detector counts. Each milliwatt estimate
rounds `400 × raw² / compensation²` once. Nonpositive compensation gives
null estimates. Resolution alone says nothing about detector accuracy
near zero. Never use these diagnostics to bypass a missing SWR reading.

For a series of observations, check the epoch and require a new sequence
for each sample. Reset tracking across daemon restarts. Allow for elapsed
time after reading the JSON. A short sBitx detector read invalidates both
measurements. Zero indicated forward power gives no SWR. Hamlib reads
power and SWR in succession under the CAT lock. Its legacy SWR fallback
never enters the snapshot. Driver-internal caching and manual PTT edges
between polls cannot be detected here. The trx_v1 has no calibrated watt
meter and does not publish a pair.

The existing five-byte SHM format stays unchanged. The client checks the
sequence and TX epoch before and after the payload and retries a changed
snapshot up to twice. An unsupported command, missing or unexpected reply, or
repeatedly inconsistent snapshot exits nonzero without a JSON result.

### Optional local headset (operator hardware audio)

For operators who run the daemon on a dedicated box and want a wired headset
instead of monitoring through the browser, set:

```ini
headset_capture_device  = hw:Headset,0
headset_playback_device = hw:Headset,0
headset_sample_rate     = 48000
```

The daemon then opens a second pair of ALSA devices and bridges the headset
onto `rx_audio_ring` (operator hears) and `tx_audio_ring` (operator mic).
Audio paths use the same `audio_bridge` resampler. The browser and the local
headset both consume from `rx_audio_ring`; pick one or the other for
monitoring to avoid splitting samples between them.

## Optional local TX guard

Set `tx_guard_watts` in the station's `[main]` section of `core.ini` to a
positive integer in watts to enable it after restart. Leave it at zero
(the default) on stations without confirmed PTT, forward watts and SWR.
Only use a calibrated bridge or a rig that measures actual watts. A drive
percentage or normalized power reading cannot substitute. Keep
`reflected_threshold` in 11–100 (SWR in tenths). An invalid limit
inhibits keying while keeping the emergency PTT-off command available.

The guard applies to all observed TX, including modem, ALE, voice,
broadcast and calibration. Two consecutive paired polls at or above the
same limit within one keying latch protection. A lower reading clears that
limit's count. Invalid measurements, loss of TX confirmation and a 300 ms
gap in polling trip without waiting for a second sample. Confirmed zero
watts need no SWR. A normal PTT-off transition may briefly show
`tx_valid=false` before CAT confirms RX. The local watchdog serializes
with that command.

On sBitx, releasing the physical PTT button keeps the bridge polling
through the RADE or D-STAR end frame and the codec tail. A guard trip
interrupts the drain while the transmitter is still keyed.

The watchdog checks every 20 ms while configured and requests RX on a
trip. The protection flag blocks another key-up. Check the service journal
for `TX guard`, the reason, meter flags and readings. After correcting the
fault, confirm RX and use the existing protection reset. The latch is in
memory and the journal retains the event according to system policy.
The guard supplements existing SWR and timeout checks. Polling, device
latency, failed CAT commands and external PTT can all delay or prevent a
physical unkey. This software cannot enforce an instantaneous power ceiling.

## Radio Controls

Every control the connected rig exposes is reachable, named exactly as Hamlib
names it (`RFPOWER`, `MICGAIN`, `NB`, `VOX`, `TUNER`, …). Nothing is hardcoded
per rig: the daemon reads the control set from the rig's own Hamlib capability
masks, so an IC-7300, an IC-7100 and an FT-710 each advertise their own knobs.
The same names are used by the websocket API, the `rigctld`-compatible server
and the web panel.

Controls come in Hamlib's three kinds:

| Kind | What it is | Examples |
|------|------------|----------|
| `level` | Continuous or stepped value | `RFPOWER`, `AF`, `RF`, `MICGAIN`, `SQL`, `NR`, `ATT`, `PREAMP`, `KEYSPD`, `CWPITCH`, `AGC` |
| `func` | On/off switch | `NB`, `COMP`, `VOX`, `TUNER`, `ANF`, `RIT`, `XIT`, `FBKIN`, `LOCK` |
| `parm` | Rig-global parameter | `ANN`, `BACKLIGHT`, `BEEP`, `TIME` |

Beyond those, the typed rig state has its own commands: VFO selection, split
(on/off, TX VFO, split frequency and mode), RIT/XIT offsets, filter width,
antenna, memory channel, power state, VFO operations (`TUNE`, `XCHG`,
`BAND_UP`, …) and the rig-side CW keyer.

### Discovering what a rig has

```json
{"cmd":"get_controls"}
```
answers with every control this rig supports, each with its kind, whether it is
float or integer, whether it can be read and/or written, and the range and step
the rig reports:
```json
{"cmd":"get_controls","ok":true,"count":113,"controls":[
  {"name":"RFPOWER","kind":"level","type":"float","get":true,"set":true,"min":0,"max":1,"step":0},
  {"name":"NB","kind":"func","type":"int","get":true,"set":true,"min":0,"max":1,"step":1}]}
```

A control that the rig does not have is not reported, and asking for it answers
`{"ok":false,"error":"not supported by this rig"}` — never a fabricated value.
A control the rig answers with something unusable (a garbled meter read, an
unset power calibration) is reported as a failed read and left out of the
values document rather than published as a number.

### Reading and writing

```json
{"cmd":"get_level","name":"RFPOWER"}
{"cmd":"set_level","name":"RFPOWER","value":0.5}
{"cmd":"get_func","name":"NB"}
{"cmd":"set_func","name":"NB","value":1}
{"cmd":"get_parm","name":"BACKLIGHT"}
{"cmd":"set_parm","name":"BACKLIGHT","value":0.8}

{"cmd":"get_control_values"}                        // every readable control
{"cmd":"get_control_values","names":"AF,RF,NB"}     // just these
```

The values reply is grouped by kind:
```json
{"cmd":"get_control_values","ok":true,
 "levels":{"AF":0.5,"RFPOWER":0.75,"NR":0.4},
 "funcs":{"NB":1,"NR":0},
 "parms":{"BACKLIGHT":0.8}}
```
Grouped rather than flat because Hamlib gives a level and a function the same
name — `NR` is both a noise-reduction depth and a switch, `RF` both a gain and
the RTTY filter — and a flat map would silently lose one of each pair.

`get_control_values` costs one CAT transaction per control, so it is an
on-demand snapshot — use the `names` filter when refreshing a few widgets, and
never poll the unfiltered form. Values written are clamped to the range and
step the rig advertised.

### Typed rig state

```json
{"cmd":"get_vfo"}                 {"cmd":"set_vfo","vfo":"VFOB"}
{"cmd":"get_split"}               {"cmd":"set_split","enabled":1,"tx_vfo":"VFOB"}
{"cmd":"get_split_freq"}          {"cmd":"set_split_freq","frequency":14200000}
{"cmd":"get_split_mode"}          {"cmd":"set_split_mode","mode":"USB","width":2400}
{"cmd":"get_rit"}                 {"cmd":"set_rit","value":300}
{"cmd":"get_xit"}                 {"cmd":"set_xit","value":-200}
{"cmd":"get_width"}               {"cmd":"set_width","value":1800}
{"cmd":"get_ant"}                 {"cmd":"set_ant","value":2}
{"cmd":"get_mem"}                 {"cmd":"set_mem","value":12}
{"cmd":"get_powerstat"}           {"cmd":"set_powerstat","value":1}
{"cmd":"get_rig_mode"}            {"cmd":"set_rig_mode","mode":"PKTUSB","width":3000}
{"cmd":"vfo_op","op":"TUNE"}      // antenna tuner cycle
{"cmd":"send_morse","text":"CQ TEST"}   {"cmd":"stop_morse"}
```

`get_rig_mode` / `set_rig_mode` carry the rig's own mode name, so a data
submode (`PKTUSB`, `PKTLSB`, `DIGU`) round-trips intact — `set_mode` uses the
daemon's internal vocabulary (`USB`, `LSB`, `CW`, …) and cannot express it.
Setting the rig mode by name deliberately leaves the profile's
`operating_mode` alone: a logger changing the rig's submode must not silently
re-route the station's audio.

### Backend coverage

Both backends answer the same API. On the `hamlib` backend the control set is
whatever the rig reports. The `hfsignals` (sBitx/zBitx) backend exposes what
that hardware really has — `AF`, `RF`, `MICGAIN`, `RFPOWER`, `AGC`, `STRENGTH`,
`SWR`, `RFPOWER_METER_WATTS`, the `NR` and `COMP` switches and the DSP filter
width — and reports the rest as unsupported rather than pretending. Rig
features the sBitx has no hardware for (split, RIT/XIT, antenna relays, memory
channels, a rig keyer) are absent from its enumeration.

## Websocket Control

When `enable_websocket = 1` the daemon listens on the URL given by
`websocket_url` (default `ws://0.0.0.0:8080`). Set it to
`wss://0.0.0.0:8443` (or any host:port) to terminate TLS using the
cert/key paths from `radio.h:CFG_SSL_CERT` /`CFG_SSL_KEY`.

This section is the daemon's own JSON protocol, spoken on a WebSocket
upgrade at any path except `/api/v2/ws`. The same listener serves the
static web client and, when enabled, the [Station API](#station-api-apiv2-hermesv1).

Text frames use compact JSON commands:
```json
{"cmd":"get_state"}
{"cmd":"get_frequency","profile":0}
{"cmd":"set_frequency","profile":0,"value":7100000}
{"cmd":"set_mode","profile":0,"value":"USB"}
{"cmd":"ptt_on"}
{"cmd":"ptt_off"}
{"cmd":"get_fwd"}                       // forward power
{"cmd":"get_ref_power"}                 // reflected power
{"cmd":"get_ref"}                       // SWR (legacy: name historically returned SWR)
{"cmd":"start_recording","stream":"both"}
{"cmd":"digi_send","text":"CQ CQ DE CALLSIGN"}
{"cmd":"digi_messages","count":10}
{"cmd":"digi_config","key":"cw_wpm","value":25}
```

**PTT and the client that keyed it.** A client that keys the radio and then
goes away unkeys it: a closed websocket, a rigctl or CAT connection that
ends, an `sbitx_client` that exits. That way a crashed UI can't leave the
transmitter on. A hermes.v1 browser session releases its own PTT on
disconnect in every mode, including AM and DRM. Legacy AM and DRM
broadcasts can continue without an owner until any client unkeys them
(`ptt_off`, hermes.v1 `radio.ptt` off, rigctl `T 0`) or SWR protection
trips. A mode or profile change out of AM and DRM also ends it. The log
says `PTT stays ON (AM)` or `(DRM)`.

Rig controls (levels, funcs, parms, split, RIT/XIT, filter width, antenna,
tuner, …) have their own commands — see [Radio Controls](#radio-controls).

Binary frames for audio and waterfall:
| Type | Direction | Payload |
|------|-----------|---------|
| `0x01` | server → client | RX audio, mono S16_LE at `audio_sample_rate` |
| `0x01` | client → server | TX audio, whole mono S16_LE samples at `audio_sample_rate`, PTT owner only |
| `0x02` | server → client | RX spectrum: u32 sample_rate, u16 bins, float32[bins] |
| `0x03` | server → client | TX spectrum: u32 sample_rate, u16 bins, float32[bins] |
| `0x04` | server → client | Mercury's spectrum, as its own websocket sends it (below) |

Recordings saved as `rx-*.wav` / `tx-*.wav` under `recording_dir`.

### Mercury on the same websocket

With mercury linked in and `enable_mercury = 1`, everything mercury's own
websocket would carry (its `docs/WEBSOCKET_API.md`) shares this one; there is
no second port.  On connect, `hello` lists it:

```json
{"type":"hello","api":"hermes_radio_daemon","audio_binary_type":1,
 "rx_spectrum_binary_type":2,"tx_spectrum_binary_type":3,
 "modules":["mercury"],"mercury_binary_type":4}
```

- **Events** reach every client unchanged: `{"type":"status",…}` every 500 ms
  (callsigns, SNR, bitrate, ARQ modes, byte counters, TX gain and peak, the
  dial frequency, …), and `history`, `capture_dev_list`, `playback_dev_list`,
  `input_channel`, `audio_system` and `radio_list` on connect and on change.
- **Spectrum**: binary type `0x04`, then mercury's frame: `"YRCM"` (u32 LE
  `0x4D435259`), u16 FFT size, u16 sample rate, float32 dB bins.
- **Commands** use mercury's key, `command`, where radiod's use `cmd`:

```json
{"command":"set_tx_gain","value":"6"}       -> {"command":"set_tx_gain","status":"ok"}
{"command":"set_waterfall","value":"off"}   -> {"command":"set_waterfall","status":"ok"}
{"command":"set_callsign","value":"PU2UIT"} -> {"command":"set_callsign","status":"ok"}
{"command":"bogus"}                         -> {"command":"bogus","status":"error","code":<mercury's code>}
```

  The reply goes to the client that sent the command, as mercury's own does,
  with `command` added so the client can match it.  With no mercury running
  the reply is `{"command":…,"error":"no handler"}` and `modules` is empty.
  In the daemon `set_audio_config` and `set_ptt_config` do nothing useful:
  radiod owns the audio and PTT.

The daemon side is `gui_interface/ui_hub.h`, the UI traffic independent of
any transport: modules (mercury, via `modem/mercury_link.c`) publish to it
and take commands from it, routed by JSON key and binary type byte; this
websocket is one transport of it.

Mercury's protocol above is available only here. The
[Station API](#station-api-apiv2-hermesv1) has mercury in the API's own format:
its status with the listen mode and the broadcast plane (`GET /api/v2/modem`,
`modem.status`), its configuration (`/api/v2/modem/config`, `modem.config`) and
its chat (`modem.chat`, `modem.chat.send`), through mercury's host API
(`vendor/mercury/host/mercury_host.h`). Its spectrum there is still to come.

## Station API (`/api/v2`, `hermes.v1`)

The station's API as specified in `api/spec/` (`api-rest.yaml`, `api-ws.yaml`),
with the design notes and decision register in `docs/api-design/`. The handlers are Go (`api/`, built as a C archive and linked into
`radio_daemon` when `go` is on the `PATH`); the daemon's C websocket server
carries them on the same listener as everything else. Developers:
[docs/API-WRITERS.md](docs/API-WRITERS.md), [docs/ONBOARDING.md](docs/ONBOARDING.md).

Enable it with `api_v2_enable = 1` in `[main]`. With the session store open,
radiod answers any client that can reach `websocket_url`:

- without a session, only `security: []` operations work (`/health`, `/setup`); the rest are 401;
- a session's role (`readonly`, `user`, `operator`, `admin`) gates each operation, command and topic.

If the session store cannot be opened, radiod falls back to answering loopback only,
every caller `admin`. A `hermes.v1` connection lasts only as long as its session: when the
session ends or its role changes, radiod closes it (1008). Use `wss://` beyond a trusted
link: over `ws://` passwords and session tokens cross the network in the clear.

`https://<station>:8080/spectrum.html` is the station's spectrum and waterfall on this API
(`gui_interface/web/spectrum.html`, installed with the web page): log in, and it subscribes
to `radio.state` and `radio.spectrum.rx`/`.tx`; a click centres a signal, the wheel tunes.
Served from elsewhere, it logs in to the station named in its login form (CORS).

`https://<station>:8080/map.html` is who the station hears on FT8 and JS8 and by its position
beacon, on a world map (`gui_interface/web/map.html`): it subscribes to `digi`, `radio.state` and
`gps`, reads the last six hours of each from `GET /digi/log`, and places each sender by the
locator it sends, an FT8 station as a dot and a JS8 one as a triangle (until it sends one, by its
callsign's country, hollow: `map-prefixes.js` from AD1C's `cty.dat`, made by
`utils/map_prefixes.py`), coloured by SNR and fading with age. A station heard by its position
beacon (the Mercury broadcast frame) is a square at its exact position, and one in an emergency
is ringed and labelled SOS. A selector shows all three or one mode alone.
Stations in one place (one grid square, one country, one position) are spread round it in a
small spiral, so none hides another at any zoom. With the station's GPS fix, or a locator typed in,
it draws the paths and gives distance and bearing. **Listen** plays the receiver over
WebRTC (`rtc.offer`, receive only). It works offline: the coastlines are Natural Earth's
1:110m, in `map-world.js` (`utils/map_world.py` makes it).

`https://<station>:8080/tune.html` tunes the receiver and plays it (`gui_interface/web/tune.html`):
step or type a frequency, or **Next / Prev station** to seek: it steps through the broadcast bands
(medium wave on its 9 kHz raster, short wave on 5 kHz), the amateur bands or 0.5-30 MHz with
`radio.set`, and stops where `radio.state`'s S-meter rises a set margin above the noise it has
seen. Stations found are listed to go back to. With `rtc.offer`, **Listen** plays the receiver
(receive only); with `noise_reduction` in the state, a switch turns the profile's on and off.

`https://<station>:8080/ale.html` operates 2G ALE and 4G WALE on this API. It
subscribes to `ale.state` and `ale.events`, shows the mode, the link layer's state, the peer,
the channel and who may key the radio, and logs every event (each word decoded, with its
receiver and votes, can be hidden). **Monitor**, **Listen** and **Scan** are `ale.stop` and
`ale.start`; a call takes an address and an optional AMD message (`ale.call`); a call for the
station, without `ale:auto_respond`, asks **Accept** or **Reject**; **Terminate link** and
**Sound** are `ale.terminate` and `ale.sound`. The buttons follow the session's role and the state.

Open [ale-demo.html](gui_interface/web/ale-demo.html) locally to try the
[interactive walkthrough](docs/ALE-USER-GUIDE.md#3-the-ale-page) with no radio.
The installed page at `https://<station>:8080/ale-demo.html` starts in the same
simulator. **Connect station** switches to `hermes.v1` for live operation.
`ale.rank` gives read-only clients the current 4G channel order, both SNRs,
the local noise floor and recent channel occupancy. In Scan, select
**Noise & use** to see how interference affects channel selection.
Choose **4G WALE → Waveform → Auto** to see the Fast or Deep decision
for each frequency. **Test link** runs a two-way LQA exchange on the
selected channel or list. On a live station this transmits and requires
operator access (`ale.lqa_exchange` or `POST /api/v2/ale/lqa-exchange`).

To run the optional browser test, install Playwright for Node and its Chromium,
then run `ALE_DEMO_BROWSER=1 make integration-test`. Set `CHROMIUM` to the path
of a system Chromium executable to use that instead.

A daemon built without Go answers `/api/v2` with 503 (`not_supported`).
Errors are RFC 9457 `application/problem+json` with a stable `code`, and every
reply carries an `X-Request-Id`.

```bash
curl http://127.0.0.1:8080/api/v2/radio
curl -X PATCH -H 'Content-Type: application/json' \
     -d '{"frequency_hz":7074000,"mode":"USB"}' http://127.0.0.1:8080/api/v2/radio/profiles/0
```

(`https://` when `websocket_url` is `wss://`.)

### Implemented

| Operation | Request | Role |
|-----------|---------|------|
| `getHealth` | `GET /api/v2/health` | none |
| `getRadioState` | `GET /api/v2/radio` | readonly |
| `listProfiles` | `GET /api/v2/radio/profiles` | readonly |
| `getProfile` | `GET /api/v2/radio/profiles/{profile}` | readonly |
| `updateProfile` | `PATCH /api/v2/radio/profiles/{profile}` | operator |
| `selectProfile` | `PUT /api/v2/radio/active-profile` | operator |
| `resetProtection` | `POST /api/v2/radio/protection/reset` | operator |
| `getRadioSettings` | `GET /api/v2/radio/settings` (default profile and fallback, step, SWR limit, BFO) | readonly |
| `updateRadioSettings` | `PATCH /api/v2/radio/settings` | admin |
| `getDigiSettings` | `GET /api/v2/radio/digi` | readonly |
| `updateDigiSettings` | `PATCH /api/v2/radio/digi` | operator |
| `getDigiLog` | `GET /api/v2/digi/log` (cursor pagination) | readonly |
| `getModemStatus` | `GET /api/v2/modem` (mercury's last status, its listen mode and broadcast plane; 503 without mercury) | readonly |
| `getModemConfig` | `GET /api/v2/modem/config` (TX gain, waterfall, listen mode) | operator |
| `updateModemConfig` | `PATCH /api/v2/modem/config`; the listen mode is saved in user.ini (`main:mercury_listen_mode`), 409 `busy` while an ARQ link or a broadcast holds the modem | admin |
| `listBroadcasts` | `GET /api/v2/broadcasts`: the broadcast plane and its queue, the file on the air first, with its frames and pass; 503 `not_running` without `broadcast_enable` | readonly |
| `createBroadcast` | `POST /api/v2/broadcasts?name=<file>&passes=<1-16>`, the body is the file (`application/octet-stream`, at most 1440 KiB); it goes out for its passes and leaves the queue; 6 an hour per user | user |
| `getBroadcast` | `GET /api/v2/broadcasts/{broadcast_id}` | readonly |
| `cancelBroadcast` | `DELETE /api/v2/broadcasts/{broadcast_id}`: out of the queue, the one on the air stops | operator |
| `listReceivedBroadcasts` | `GET /api/v2/broadcasts/received`, newest first | readonly |
| `downloadReceivedBroadcast` | `GET /api/v2/broadcasts/received/{name}` | readonly |
| `deleteReceivedBroadcast` | `DELETE /api/v2/broadcasts/received/{name}` | operator |
| `getBeacon` | `GET /api/v2/gps/beacon`: on or off, interval, callsign, fixed position, emergency interval and code, SOS recipients | readonly |
| `updateBeacon` | `PATCH /api/v2/gps/beacon` (saved in core.ini): `enabled`, `interval_s` and the rest | operator |
| `sendBeacon` | `POST /api/v2/gps/beacon/send`: one beacon now | user |
| `sendSos` | `POST /api/v2/gps/sos` `{"code":1}`: beacons carry the emergency code, at the emergency interval; the beacon also goes to `sos_recipients` over UUCP or NNCP | user |
| `clearSos` | `DELETE /api/v2/gps/sos`: one beacon says the emergency is over, on the air and to `sos_recipients` | user |
| `listBeacons` | `GET /api/v2/gps/beacons`: every station heard by its beacons, newest first | readonly |
| `listStationPositions` | `GET /api/v2/gps/stations`: the UUCP stations, with their last beacon's position | readonly |
| `getTrack` | `GET /api/v2/gps/track?since=&until=[&callsign=]`: a track over a time range, oldest first; this station's, or another's from its beacons | readonly |
| `listGpsFiles` | `GET /api/v2/gps/files`: this station's track files | readonly |
| `downloadGpsFile` | `GET /api/v2/gps/files/{name}`: one, in its binary format (`gps/gps_track.h`) | readonly |
| `deleteGpsFiles` | `DELETE /api/v2/gps/files`: all of them | operator |
| `listQueue` | `GET /api/v2/queue[?station=]`: the jobs waiting on UUCP and NNCP, oldest first ([store-and-forward.md](docs/api-design/store-and-forward.md)) | operator |
| `cancelJob` | `DELETE /api/v2/queue/{job_id}`, the id as `listQueue` gives it | operator |
| `callNow` | `POST /api/v2/queue/call` `{"station":"gw"}`: call now, over the transport that reaches it (or `transport`); no station, every station with work | operator |
| `stopCalls` | `POST /api/v2/queue/stop`: end the calls in progress, either transport | operator |

`hermes.v1` at `/api/v2/ws` (the WebSocket subprotocol `hermes.v1` is required;
426 without it): a `hello` (protocol, version, role, the commands the role may
run), a `heartbeat` every 5 s, and commands answered by exactly one `reply`:

```json
{"type":"cmd","id":"7","cmd":"radio.set","args":{"frequency_hz":7080000}}
{"type":"reply","id":"7","ok":true,"data":{...}}
```

| Command | Role |
|---------|------|
| `radio.set` | operator |
| `radio.select_profile` | operator |
| `radio.reset_protection` | operator |
| `rig.get` (`{"names":["AF","NB"]}`: read the rig's controls now) | operator |
| `rig.set` (`{"name":"AF","value":0.5}`; a function takes `true`/`false`) | operator |
| `rig.watch` (`{"names":["AF"],"interval_ms":1000}`: what `radio.rig` carries for this client) | operator |
| `modem.chat.send` (`{"plane":"broadcast","text":"CQ"}`; plane `arq` needs a session up; a broadcast line is one frame in the listen mode) | user |

The controls are the radio's own, as its backend lists them (the sBitx's, a
CAT rig's), named in radiod's control vocabulary (see
[Radio Controls](#radio-controls)); a name the radio does not have, a value
out of its range, or a radio that does not answer (`rig_timeout`) is refused
before anything else is read or set.

Topics (`{"type":"subscribe","id":"1","topics":["radio.state"]}`): a snapshot of the whole
state (`seq` 0, `snapshot: true`), then events with only the fields that changed, at most 10 a
second, whatever changed them (a command, CAT, rigctl, the front panel).

| Topic | Data | Role |
|-------|------|------|
| `radio.state` | the same as `GET /api/v2/radio` | readonly |
| `modem.status` | the same as `GET /api/v2/modem`; offered only while mercury runs | readonly |
| `radio.rig` | `{levels, funcs, parms}`: watched controls read every 250 ms or longer. Drop cached values for names listed in `unavailable` until a new reading arrives. Other controls keep updating | readonly |
| `modem.config` | the same as `GET /api/v2/modem/config` | operator |
| `modem.chat` | one event per chat line, either plane, sent or received (`{plane, dir, peer, text, at}`); the snapshot is the last 100 lines, one event each, all `snapshot: true` | readonly |
| `broadcasts` | `{running, connected, mode, queue}`: the broadcast plane and its queue as `GET /api/v2/broadcasts`; an event when a file joins or leaves the queue, goes on the air or sends frames; offered while the plane runs | readonly |

### Not implemented yet

- the other `hermes.v1` topics (`radio.profiles`, `digi`, ...) and binary
  frames (`radio.spectrum.*`, `modem.spectrum.rx`);
- broadcast messages (`/messages` with `broadcast`, `/areas`): mercury's
  carousel and what its broadcast plane receives are in its host API, for
  radiod's messaging layer, which does not exist yet;
- logins, sessions and roles (`/api/v2/session`);
- WebRTC audio (in C, with libdatachannel; signalled over `hermes.v1`);
- the APIs moving from hermes-api (messages, users, stations, schedules, ...);
- a transmit timeout, which the daemon does not have (`tx_timeout_s` is null and
  refused).

## `sbitx_client` CLI

```bash
sbitx_client -c command [-a argument] [-p profile_number]
```

Examples:
```bash
sbitx_client -c set_frequency -a 7100000 -p 0
sbitx_client -c get_frequency -p 0
sbitx_client -c set_mode -a USB -p 0
sbitx_client -c set_mode -a FM -p 2
sbitx_client -c set_mode -a DRM -p 4
sbitx_client -c ptt_on
sbitx_client -c ptt_off
sbitx_client -c get_txrx_status
sbitx_client -c set_profile -a 1
sbitx_client -c radio_reset
```

Run `sbitx_client -h` for the full command list.

## Demo HTML Client

A self-contained websocket client is provided at `gui_interface/web/index.html`. Open it in any browser to connect to the daemon's websocket:

- **Control tab**: set frequency, mode, profile (0–8), PTT on/off
- **Rig Controls tab**: the connected rig's own controls — the panel builds
  itself from `get_controls`, so it shows this radio's knobs and no others.
  Float levels get a slider over the range the rig reported, integer levels a
  number box, functions a checkbox, and meters a read-only readout. Above them
  sit VFO, split, RIT/XIT, filter width, antenna, memory channel, the rig mode
  by its own name (`PKTUSB`, …) and TUNE / band buttons. A filter box narrows a
  large control set (an IC-7300 reports well over a hundred), and values are
  read on demand — never in the status broadcast, since each one costs a CAT
  transaction.
- **Digital Modes tab**: send FT8/CW/RTTY text, view decoded messages, configure WPM/pitch/baud
- **Spectrum tab**: real-time FFT waterfall from binary spectrum frames
- **Mercury tab** (mercury linked in): its status, TX gain, waterfall and
  callsign controls, its spectrum (binary type 4), message history and its
  other events, all on the daemon's websocket
- **Map tab**: band buttons that put the radio in FT8 on each band's usual
  frequency, or on any frequency typed in, above the station map (`map.html`, which
  logs in to the station API by itself)
- RX audio playback via Web Audio API (8 kHz mono S16_LE)

No build step required — the daemon serves it directly when
`enable_websocket = 1` (open `https://<host>:8080/index.html` for wss
or `http://<host>:8080/index.html` for ws). The page auto-detects
`ws://` vs `wss://` from its own URL. You can also open `gui_interface/web/index.html`
locally as a file:// and type the WebSocket URL into the top bar.

## zBitx Hardware Profile

Set `hw_profile = zbitx` in `core.ini` to enable zBitx-specific GPIO handling:
- Extra pins: `ZBITX_RX_LINE` (GPIO 15), `ZBITX_LPF_E` (GPIO 12)
- Different BFO frequency: 40048000 Hz (vs 40035000 for sbitx)
- Modified TX/RX switching sequence (RX line polarity before TX line)

## HERMES trx_v1

The trx_v1 is Rhizomatica's HF transceiver on the uBitx v6. Its Arduino
firmware (hermes-net's `trx_v1-firmware`) has a CAT protocol of its own,
which Hamlib does not know, so radiod speaks it itself (`hamlib/trx_v1.c`)
in place of libhamlib. Everything else is the `hamlib` backend's, as for any
rig: the sound card, PTT ownership, profiles, the API, the rigctld server.
Stop hermes-net's `ubitx` service (`ubitx_controller`) first: only one
program can hold the port.

```ini
[main]
radio_backend = hamlib
radio_model = trx_v1
rig_pathname = /dev/ttyUSB0         ; the Nano; better its /dev/serial/by-id/ name
capture_device = hw:CARD=Device,DEV=0
playback_device = hw:CARD=Device,DEV=0
```

- **Both firmware versions.** The radios in the field run the 2022
  firmware, whose command codes differ from current hermes-net's (which
  shares its codes with the sBitx). radiod tells them apart when it connects
  and logs which one answered.
- **The link.** 38400 8N1 (`serial_rate` and `ptt_type` are not used).
  Opening the port resets the Nano, so radiod's start and a reopen take a
  few seconds while its bootloader runs. A radio that stops answering is
  reopened as a Hamlib rig is.
- **Frequency, sideband and PTT.** The radio has USB and LSB only, and every
  mode goes out on one of them: a data profile's PKTUSB is USB, and reads
  back as PKTUSB while the radio stays there.
- **No power control.** The radio has none over CAT: the power knob is kept
  in the profile but changes nothing. The level of the audio into the radio
  sets the power.
- **Metering.** The firmware's forward and reflected detectors, read while
  transmitting. SWR comes from the two, so radiod's own SWR protection
  (`reflected_threshold`) works as on any rig. Forward power is not
  calibrated in watts: it is reported as for a rig whose meter is a fraction
  of full scale (per mille of the forward detector's full scale).
- **The firmware's SWR protection.** The firmware also unkeys by itself when
  the reflected reading stays over its own threshold (in its EEPROM), and
  will not key again until reset. radiod's protection flag follows it, and
  `reset_protection` (websocket, API, hermes_shm) resets both.
- **A radio without a wired SWR bridge.** Its detectors float: they read a
  few hundred on both, so the SWR comes out at its 10.0 ceiling. Set both
  thresholds above their maximum, so neither protection ever trips:
  - radiod's: `reflected_threshold = 101` in `[main]`. The trx_v1's SWR is at
    most 10.0, which is 100 in radiod's unit of SWR × 10.
  - the firmware's: 1023, the detector's full scale. The firmware trips only
    on a reading above its threshold, and resets any stored value above 1023
    to 512 at boot.

## Rigctld-Compatible Server

The daemon speaks the `rigctld` text protocol on port 4532, so hamlib-aware
software — WSJT-X, fldigi, JTDX, QLog, Winlink, VARA — controls the station
over the network as if it were talking to a local rig. It runs on **both**
backends: with the `hfsignals` backend it presents the sBitx/zBitx as a rig,
and with the `hamlib` backend it forwards to the real radio, which lets several
programs share one CAT port that only one process can open at a time. Every
command is arbitrated through the same serial lock as the daemon's own meter
polling, so a client command can never interleave with a poll on the wire.

Enable in `core.ini`:
```ini
rig_server_enable = 1
rig_server_port  = 4532
```

Clients connect to `<host>:4532` with hamlib model 2 (NET rigctl).

| Rigctl | Action |
|--------|--------|
| `f` / `F <Hz>` | Get/set frequency |
| `m` / `M <mode> [width]` | Get/set mode and passband, by the rig's own mode name (`USB`, `PKTUSB`, …) |
| `t` / `T 0\|1` | Get/set PTT |
| `v` / `V <VFO>` | Get/set VFO |
| `l` / `L <NAME> <value>` | Get/set any level; `l ?` lists the levels this rig has |
| `u` / `U <NAME> <0\|1>` | Get/set any function; `u ?` lists them |
| `p` / `P <NAME> <value>` | Get/set any parameter; `p ?` lists them |
| `s` / `S <0\|1> <VFO>` | Get/set split and TX VFO |
| `i` / `I <Hz>` | Get/set split (TX) frequency |
| `x` / `X <mode> [width]` | Get/set split (TX) mode |
| `j` / `J <Hz>` | Get/set RIT offset |
| `z` / `Z <Hz>` | Get/set XIT offset |
| `y` / `Y <n>` | Get/set antenna |
| `h` / `H <ch>` | Get/set memory channel |
| `G <op>` | VFO operation: `TUNE`, `XCHG`, `CPY`, `BAND_UP`, `BAND_DOWN`, … |
| `b <text>` / `\stop_morse` | Rig-side CW keyer |
| `\get_powerstat` / `\set_powerstat <0\|1>` | Rig power state |
| `\get_vfo_info` | Frequency, mode, width, split in one reply |
| `\chk_vfo` | VFO capability check |
| `\dump_state` | Rig capabilities |
| `q` | Disconnect |

`\dump_state` is built from the rig Hamlib actually opened — its real
frequency ranges, mode mask, filters, RIT/XIT limits, preamp/attenuator lists
and level masks — so a remote client sees the true radio rather than a generic
profile. On the `hfsignals` backend it describes the sBitx's own coverage.

A control the rig does not have answers `RPRT -11` (feature not available),
which is what a hamlib client expects; a bad value answers `RPRT -1`.

Examples:
```bash
rigctl -m 2 -r localhost:4532 f            # frequency
rigctl -m 2 -r localhost:4532 F 7100000    # tune to 7.1 MHz
rigctl -m 2 -r localhost:4532 l ?          # what levels does this rig have?
rigctl -m 2 -r localhost:4532 L RFPOWER 0.5
rigctl -m 2 -r localhost:4532 U NB 1       # noise blanker on
rigctl -m 2 -r localhost:4532 G TUNE       # start an antenna tuner cycle
```

## Remote Operation from Windows

The scenario this is built for: the radio and a Raspberry Pi live at the
antenna (or at the club station, or at home while you are not), and the
operator runs Windows software somewhere else on the network. Three doors onto
the same daemon cover it, and all three work on both backends:

| What you run on Windows | How it connects | Port |
|--------------------------|-----------------|------|
| N1MM+, Log4OM, DXLab, Win4Icom — anything that opens a COM port | Native CAT gateway + a virtual COM port | 4534 |
| WSJT-X, JTDX, fldigi, QLog, Winlink Express, VARA | `rigctld` protocol, hamlib model 2 (NET rigctl) | 4532 |
| A browser — the operator's own control panel with audio and waterfall | Websocket | 8080 |

Only the browser carries audio today. Software that needs a *sound device*
(WSJT-X, VARA) still needs its audio path arranged separately — an
application-facing audio transport is not implemented yet.

### Native CAT gateway

N1MM+ has no Hamlib client: it opens a serial port and speaks the radio's own
dialect. So the daemon offers a TCP port that carries exactly that.

```ini
cat_server_enable = 1
cat_server_port  = 4534
cat_server_mode  = auto        ; auto | passthrough | emulate
```

**passthrough** — the client's bytes go straight to the rig's CAT port and the
rig's answer comes straight back, byte for byte. The logger is talking to a
real IC-7300 or FT-710, including rig-specific commands this daemon knows
nothing about. Requires the `hamlib` backend with a serial rig.

**emulate** — the gateway answers a Kenwood **TS-2000** dialect built from the
daemon's own control surface (`ID`, `IF`, `FA`/`FB`, `MD`, `TX`/`RX`, `SM`,
`PC`, `AG`, `FR`/`FT`, `RT`/`XT`, `SH`/`SL`, `KS`, `PS`, `AI`). TS-2000 is
chosen because every Windows logger ships a profile for it — this is what makes
the sBitx/zBitx, which has no CAT port at all, reachable from the same software
as a commercial rig.

**auto** picks passthrough when the backend has a real CAT rig and emulate
otherwise, so every backend is served. The mode actually chosen is logged at
startup.

On Windows, turn the TCP port into a COM port:

1. Install [com0com](https://sourceforge.net/projects/com0com/) and create a
   pair, e.g. `COM8` ↔ `COM9`.
2. Run hub4com to join `COM9` to the Pi:
   ```
   hub4com --route=0:1 --route=1:0 --octs=off \
           \\.\COM9 --use-driver=tcp 192.168.1.50:4534
   ```
   (VSPE's "TCP Client" serial device does the same job if you prefer a GUI.)
3. Point N1MM+ at `COM8`, selecting your radio in passthrough mode, or
   **Kenwood TS-2000** in emulate mode.

To check it from Linux without any of that:

```bash
socat pty,link=/tmp/cat,raw tcp:pi.local:4534 &
rigctl -m 2014 -r /tmp/cat f       # TS-2000 profile, emulate mode
rigctl -m 1042 -r /tmp/cat f       # your own rig's model, passthrough mode
printf 'FA;' | nc pi.local 4534    # raw dialect, straight at it
```

A client keying the rig through passthrough bypasses the daemon's own PTT
call; the io thread's 100 ms PTT read-back picks it up within a tick, so SWR
protection and audio routing still follow the rig. The same is true of
frequency and mode — a change made by the logger shows up in the web panel.

Every gateway transaction takes the same serial lock as the daemon's meter
poll, so a logger command can never interleave with a poll on the CAT wire.

`cat_reply_timeout_ms` (default 250) is how long a passthrough transaction
waits for the rig to begin answering. Commands that draw no reply — most
"set" commands — cost exactly this, so lower it (80–150 ms) for a snappier
logger and raise it for a rig that answers slowly.

### Finding the station on the network

`config/avahi/hermes-radio.service` advertises the rigctld port, the web panel
and the CAT gateway over mDNS. `make install` puts it in
`/etc/hermes/avahi/`; copy it to `/etc/avahi/services/` to switch it on (the
ports in it must match `core.ini`). The Pi then answers as
`<hostname>.local`, so the Windows side can be pointed at a name rather than
an address that DHCP may change.

### Exposing it beyond the LAN

The gateway and the rigctld server have no authentication — they assume a
trusted network. Reach them across the internet through a VPN (WireGuard) or
an SSH tunnel, and use `cat_server_bind = 127.0.0.1` to make that the only
route in. The websocket server terminates TLS on its own with `wss://`.

## License

GPL-3.0-or-later — see [LICENSE](LICENSE).

## Author

Rafael Diniz @ Rhizomatica
