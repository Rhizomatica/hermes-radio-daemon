# HERMES position beacon (proposal)

Status: **proposal**, not yet implemented. Mercury has checked it: packet
type `0x07` is free, and Mercury will deliver and send these frames (§1, §6).

A beacon is one Mercury broadcast frame. It says who the station is, where it
is, and whether it has an emergency. It needs no connection and no return path,
so any station that hears it can show the sender on its map, and a station in
trouble can be heard by anyone listening.

A beacon is a whole frame on its own. It doesn't use the RaptorQ carousel or
the file bundle of `BROADCAST-WIRE-FORMAT.md`.

## 1. Transport

- A beacon is one modem frame, sent as it is. Mercury doesn't add its message
  framing (a 1-byte header and a 2-byte length), so the compact layout can
  fill all 14 bytes of DATAC16.
- The frame is exactly `payload_bytes_per_modem_frame` long for the mode. The
  beacon fills the start of it and the rest is zero.
- The modem frame's own CRC protects it, so the beacon adds no checksum.
- A beacon describes itself, so Mercury delivers it from whichever decoder
  hears it, at any frame size, not only at the station's listen mode.

The mode to send in is a station setting (§6), DATAC16 by default: the one
every running Mercury hears. The layout follows from the mode's frame size. Who hears a beacon follows from the decoders a station's
Mercury already runs:
- DATAC16, the control decoder, always;
- MFSK and MFSK500, the call listeners, while the station listens for calls
  (`LISTEN ON`, as HERMES stations keep it);
- the listen mode.

| Mode | Payload bytes | Layout | Heard by | Airtime |
|---|---|---|---|---|
| DATAC16 | 14 | compact (§3) | every station running Mercury | about 3 s |
| MFSK | 98 | full (§4) | every station listening for calls | about 13 s |
| MFSK500 | 98 | full | every station listening for calls | about 26 s |
| DATAC15 | 30 | full | stations listening on that mode | about 3.7 s |
| DATAC4, DATAC3, DATAC1, DATAC17, QAM16C2 | 54 to 1184 | full | stations listening on that mode | 3.1 to 6.7 s |

- **Robustness:**
  - MFSK500 decodes 90 % of frames at −14.1 dB AWGN;
  - MFSK decodes 50 % at −11.2 dB;
  - DATAC16 works down to about −7 dB.
- **Not used:**
  - DATAC0, DATAC13 and FSK_LDPC: no station runs a decoder for them, so
    nobody would hear a beacon;
  - DATAC14: its 3 bytes are too small.

The figures are from Mercury's `docs/MODES.md`.

## 2. Header byte

Every modem frame starts with Mercury's header byte: the packet type in the
top 3 bits and a 5-bit extension.

```
 bit   7   6   5   4   3   2   1   0
     +---+---+---+---+---+---+---+---+
     |  type = 7     |    layout     |
     +---+---+---+---+---+---+---+---+
```

- **Packet type `0x07`:** a single-frame station message.
  - Mercury's framer uses `0x00` to `0x06`. Broadcast chat is `0x04` with flags
    in the extension, and RaptorQ frames are `0x03`/`0x04` with a session id.
  - `0x07` is the last free value, so it's shared by every one-frame message
    type through the extension.
- **The extension** gives the message and its version:
  - `0` = compact beacon v1;
  - `1` = full beacon v1;
  - `2` = Mercury gateway beacon v1, sent by Mercury itself (below);
  - `3` = Mercury station ID v1, sent by Mercury itself (below);
  - `31` = escape: the message type is in byte 1, for later one-frame types;
  - `4` to `30` are reserved.
- **Unknown values:** a receiver ignores a frame whose extension it doesn't
  know.

So a compact v1 beacon starts with `0xE0`, a full v1 beacon with `0xE1`, a
gateway beacon with `0xE2`, and a station ID with `0xE3`.

**Layout 2, the gateway beacon.** Mercury itself sends it (opt-in, `[beacon]`
in `mercury.ini`) every 15 minutes or so while it listens for calls. It
carries the gateway's callsign, the dial frequency it listens on, its 4-character
grid, its bandwidth and one service it offers, in one 14-byte frame on DATAC16:

```
 offset  size  field
   0       1   header 0xE2
   1       6   callsign, packed as §5
   7       4   dial frequency, Hz, uint32 little-endian; 0 = unknown
  11       2   grid: ((F1*18 + F2)*10 + D1)*10 + D2, plus 1, little-endian;
               0 = none
  13       1   bits 0-1: bandwidth (1 = 500, 2 = 2300, 3 = 2750 Hz, 0 =
               unknown); bits 2-7: one service code (below)
```

The service code, one per beacon. A station offering several sends them in
turn, one per beacon, so a receiver that lists stations collects each
callsign's services across its beacons:

| Code | Name | Service |
|---|---|---|
| 0 | | not said (no services set, or a first-release beacon) |
| 1 | `hermes` | HERMES station, serving other than UUCP or NNCP |
| 2 | `uucp` | plain UUCP |
| 3 | `nncp` | NNCP |
| 4 | `chat` | keyboard chat |
| 5 | `rms` | Winlink RMS gateway |
| 6 | `p2p` | Winlink peer to peer |
| 7 | `bbs` | BBS (BPQ32, LinBPQ, ...) |
| 8 | `other` | something else |
| 9 | `dtn` | delay-tolerant networking (VA3NB, F4JXQ) |
| 10-63 | | free |

A new code is added here and in Mercury's `docs/GATEWAY-BEACON.md` together,
so that every decoder reads the same numbers. A decoder shows a code it has no
name for as its number. Mercury development builds between #760 and #764
read the six bits as one flag per service; that layout was never released.

Mercury's `docs/GATEWAY-BEACON.md` defines it
([Rhizomatica/mercury#733](https://github.com/Rhizomatica/mercury/pull/733);
the service codes, [#764](https://github.com/Rhizomatica/mercury/pull/764);
`dtn`, [#778](https://github.com/Rhizomatica/mercury/pull/778)).
It isn't a position beacon. radiod decodes it apart (`beacon_gateway_decode`),
lists the gateways heard at `GET /gps/gateways` with the services each one
named in the 48 hours up to its last beacon, and keeps them in
`beacon-gateways.tsv`. They never join the position stations of §8.

**Layout 3, the station ID.** Mercury itself sends it, as its regulatory
identification. It says "this station is X" and nothing more: no position, no
services. It is one 14-byte frame on the control mode, never encrypted:

```
 offset  size  field
   0       1   header 0xE3
   1      13   callsign, 7-bit ASCII, NUL-padded
```

- **The callsign:** 1 to 13 characters of `A-Z`, `0-9`, `-` (the SSID) and
  `/` (a portable prefix or suffix); a sender upper-cases lower case. Plain
  ASCII, so that the frame identifies the station in a digital code the
  regulations accept (47 CFR 97.119(b)(3) and 97.309(a)). A longer callsign
  can't be sent.
- **Validation:** a receiver accepts the frame only if the 13 bytes are 1 to
  13 characters of that alphabet followed only by NULs. That stops a corrupt
  or foreign frame from naming a station.
- **When it is sent:** not yet. Mercury builds and parses the frame, and a
  later switch, `[arq] station_id = disabled | allow | always_on` (default
  `disabled`), will send it. There is no CW identification.

Mercury's `modem/station_id.c` (`station_id_build`, `station_id_parse`) is the
reference code
([Rhizomatica/mercury#759](https://github.com/Rhizomatica/mercury/pull/759)).
It isn't a position beacon either, so radiod's decoder rejects it
(`BEACON_E_LAYOUT`) and §8 drops it.

## 3. Compact layout (14 bytes)

```
 offset  size  field
   0       1   header 0xE0
   1       6   callsign (§5)
   7       7   position and emergency code, one 56-bit little-endian integer
```

The 56-bit integer packs three fields, from bit 0 up:

| Bits | Field | Value |
|---|---|---|
| 0-24 | latitude | `round((lat + 90) × 10⁵)`, 0 to 18 000 000 |
| 25-50 | longitude | `round((lon + 180) × 10⁵)`, 0 to 36 000 000 |
| 51-55 | emergency code | 0 to 31 (§7) |

- A step of 10⁻⁵ degrees is about 1.1 m of latitude, finer than a GPS fix's
  accuracy.
- A value out of range makes the beacon invalid.
- The compact layout has no time field. The receiver uses the time it heard
  the frame.

## 4. Full layout (26 bytes)

All integers are little-endian.

```
 offset  size  field
   0       1   header 0xE1
   1       6   callsign (§5)
   7       4   time of the fix, uint32, Unix seconds (UTC)
  11       4   latitude, int32, 10⁻⁷ degrees, −900 000 000 to 900 000 000
  15       4   longitude, int32, 10⁻⁷ degrees, −1 800 000 000 to 1 800 000 000
  19       2   altitude, int16, metres above mean sea level
  21       1   fix: bits 7-6 type, bits 5-0 horizontal accuracy
  22       1   emergency code (§7)
  23       1   sequence number
  24       1   speed, km/h, 255 = unknown
  25       1   course, 360/256 degrees, from true north
```

- **Latitude and longitude** are in 10⁻⁷ degrees, the units GPS receivers
  report: about 1 cm.
- **Fix type:**
  - `0` = no fix (the position is the last known one);
  - `1` = 2D;
  - `2` = 3D;
  - `3` = set by hand (a fixed station).
- **Horizontal accuracy:** in metres, 1 to 62. `0` means unknown and `63`
  means worse than 62 m.
- **Sequence number:** goes up by one with each beacon a station sends,
  wrapping at 255. A receiver uses it to drop repeats and to count lost
  beacons.
- **Speed and course:** for moving stations; `0` and `0` for a fixed one.

Bytes 26 and up are zero. On MFSK's 98-byte frame, 72 bytes stay free. That
is enough for an Ed25519 signature (64 bytes) in a later version (§8).

## 5. Callsign

The callsign is packed in base 40, as M17 does it, into 48 bits, little-endian.

- **Alphabet:** index 0 is a space, 1-26 are `A`-`Z`, 27-36 are `0`-`9`, 37
  is `-`, 38 is `/` and 39 is `.`.
- **Packing:** `value = Σ cᵢ × 40ⁱ`, with the first character as `c₀`.
- **Length:** up to 9 characters, including an SSID such as `-2`.
  40⁹ = 2.6 × 10¹⁴ fits in 48 bits (2.8 × 10¹⁴).
- **Lower case** is upper-cased before packing.
- **No spaces:** a callsign has none. A sender refuses one with a space.
- **Invalid:** a receiver drops a callsign that is:
  - 0 (no callsign);
  - 40⁹ or more (more than 9 characters);
  - one that unpacks with a space (index 0) before its last character.

## 6. Sending

These station settings live in `core.ini` (`[main]`), and the API's
`GET`/`PATCH /gps/beacon` has them:

| Setting | Meaning |
|---|---|
| `beacon_enable` | send beacons (default off) |
| `beacon_interval_s` | seconds between beacons (at least 60, default 900); mind the mode's airtime (§1): a beacon holds the channel for 3 s on DATAC16 and 26 s on MFSK500 |
| `beacon_emergency_interval_s` | seconds between beacons while an emergency code is set (at least 30, default 120) |
| `beacon_emergency` | the emergency code set, 0 for none (set over the API) |
| `callsign` | the station's callsign, sent in each beacon; without it no beacon goes out |
| `station_latitude`, `station_longitude` | the station's fixed position, in degrees, for when there is no GPS fix |
| `beacon_mode` | planned: the broadcast frame mode, from §1's table; DATAC16 (Mercury's mode index 8) by default |

radiod sends the compact layout on DATAC16, either way Mercury runs. With
Mercury as its own process, radiod reaches it through its broadcast port only
(`broadcast_enable`, `broadcast_host`, `broadcast_port`), and Mercury sends a
beacon from that port on DATAC16. With Mercury inside radiod
(`enable_mercury`), radiod calls `mercury_host_beacon_send()`, which also
takes the other modes of §1; `beacon_mode` will choose among them there.

- **Layout:** the compact one in a 14-byte mode, the full one in every larger
  mode.
- **Position:** the one radiod already reads from gpsd (`GET /gps`), or the
  station's fixed position when it has no GPS fix. With neither, no beacon
  goes out.
- **Emergency:** `POST /gps/sos` sets the emergency code. The station then
  beacons at the emergency interval, whether reports are on or not, until the
  code is cleared. Clearing it sends one beacon with code 31 (emergency over).
  The station still also sends the SOS message to `settings.sos_recipients`,
  as `api-rest.yaml` says.
- **Transmitter access:** a beacon goes out only when the radio is free.
  - It never interrupts a transmission, an ARQ session or a carousel. It
    waits for them to end, and for the channel to be clear like any other
    keying.
  - While it is on the air, a listening station can miss an incoming CALL,
    as with any broadcast.

### The Mercury interface

The beacon mode is usually not the listen mode, and DATAC16 can't be one.
Retuning the listen mode for each beacon would change what the station
hears, so Mercury sends each beacon on the mode it's given. Mercury stores no
beacon setting: `beacon_mode` is radiod's. Mercury's framer names packet type
`0x07` `PACKET_TYPE_STATION`.

- **Sending, both interfaces:**
  - The modes accepted, by Mercury's mode index:
    - 8 DATAC16, 7 DATAC15, 3 DATAC4, 1 DATAC3, 0 DATAC1;
    - 9 DATAC17, 10 QAM16C2, 11 MFSK, 12 MFSK500.
  - The frame must be type `0x07` and no longer than the mode's frame. Mercury
    zero-pads it.
  - Mercury holds a beacon while an ARQ session is up (calling, accepting,
    connected or disconnecting) or a carousel sends, and sends it after.
  - It keys when no decoder is on a frame, or after about 10 s of a busy
    channel.
  - Up to 4 beacons wait their turn.
- **Mercury inside radiod (host API):**
  - `int mercury_host_beacon_send(const uint8_t *frame, size_t len, int mode_index)`
    returns:
    - `MERCURY_HOST_OK`;
    - `MERCURY_HOST_FULL` when 4 are already waiting (try again later);
    - `MERCURY_HOST_BAD` for a mode, header or size it refuses.
  - Received frames come through the host's `on_frame` callback, with
    Mercury's own mode number and the SNR. The mode number is FreeDV's for
    the OFDM modes (23 for DATAC16), 100 for MFSK and 103 for MFSK500.
- **Mercury as its own process (the KISS broadcast socket):**
  - A frame goes both ways as KISS `CMD_MODEM_FRAME` (`0x03`).
  - On the control port:
    - `BEACONMODE <index>` sets the mode for the frames of type `0x07` the
      broadcast socket sends, answering `OK` or `WRONG`;
    - by default they go on DATAC16; `BEACONMODE -1` sends them at the
      listen mode instead;
    - `BEACONMODE` alone answers with the current one, e.g. `BEACONMODE 8 DATAC16`
      or `BEACONMODE -1 LISTEN`.
  - When 4 beacons are waiting, the socket's reader waits instead of dropping
    one.
- **Receiving, both interfaces:**
  - A beacon arrives whole, header included, padded with zeros to the mode's
    frame size (14 or 98 bytes, for example).
  - It never goes into Mercury's chat store.

## 7. Emergency codes

`0` means no emergency. A draft set, to be decided:

| Code | Meaning |
|---|---|
| 0 | none |
| 1 | distress, unspecified (SOS) |
| 2 | medical |
| 3 | fire |
| 4 | flood or water |
| 5 | violence or security |
| 6 | missing person, search |
| 7 | communications or power down |
| 8 | exercise (a drill: show it, raise no alarm) |
| 9-30 | reserved |
| 31 | emergency over (cancels the station's last code) |

The compact layout carries codes 0-31 only; the full layout keeps 32-255 for
later.

## 8. Receiving

- **Source:** type-`0x07` frames from Mercury (§6), from any of its decoders.
  Mercury keeps them out of its chat store.
- **Validation:** a frame is dropped, never partly used, if:
  - its layout is unknown;
  - the callsign is invalid;
  - the position is out of range.
- **Storage:** every valid beacon goes into the digital-message log with mode
  `BEACON`:
  - the callsign as `from`;
  - the position, emergency code, fix, the frame's mode and its SNR.
- **The map:** the last beacon from each callsign becomes that station's
  last-known position in `GET /gps/stations` and on the map.
- **Alerts:** a non-zero emergency code, other than 8 and 31, raises an
  alert in the web UI.
- **Duplicates:** two beacons from the same callsign with the same sequence
  number within a minute are one beacon.

Version 1 beacons are not authenticated: the callsign and position are as the
sender reports them. A receiver shows them as reported. Signed beacons, on the
modes with room for a signature, are left for a later version.

## 9. Worked examples

`N0CALL` at 51.4779 N, 0.0015 W, emergency code 1:

Compact (14 bytes):

```
e0 06 d1 13 4b 00 00 ce e0 d7 d4 4f 25 0a
```

Full (26 bytes), fix time 2026-11-06 00:00:00 UTC, altitude 46 m, 3D fix with
4 m accuracy, sequence 7, not moving:

```
e1 06 d1 13 4b 00 00 80 18 ed 6a 78 e7 ae 1e 68
c5 ff ff 2e 00 84 01 07 00 00
```

## 10. Open points

- **Mercury:** the sending and receiving above are written, on a branch not
  yet published.
- **To decide:**
  - the emergency code list (§7);
  - whether stations relay emergency beacons, and how far;
  - on stations where Mercury is its own process, Mercury takes one client on
    its broadcast port, and hermes-broadcast's `broadcast_daemon` may already
    hold it. Beacons then need `broadcast_daemon` to carry them, a second
    broadcast client in Mercury, or Mercury inside radiod (the host API).
