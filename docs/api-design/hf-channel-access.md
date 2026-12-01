# HF channel access on ALE: who calls whom, and how a station asks

2026-12-01 · proposal for review · replaces the proposal of 2026-11-08 (#118)

A HERMES network shares its HF channels among one gateway and its remote stations. Every
exchange of mail, messages or files is one Mercury ARQ session, and a channel carries one
session at a time. This document proposes how the stations take turns, for UUCP and NNCP
networks alike. It is meant to replace the gateway's `caller.sh` and NNCP's call schedule for
calls over the air.

It builds on ALE 2G in radiod ([ALE-DESIGN.md](../ALE-DESIGN.md)): addresses, calls with a
handshake, AMD text, sounding, channel lists, scanning, and the hand-off of a link to voice
or to Mercury. Nothing here is built yet. §12 lists what is still to decide.

## 1. What changed since the first proposal

The first proposal had to invent a way for stations to find each other and take turns on one
frequency:
- a poll frame from the gateway;
- request frames from the remotes, in random slots after the poll;
- a colour code, to keep two networks apart.

ALE now does most of that in radiod, and it is measured on air: calls link in 16 to 19 s
between two sBitx radios and between an sBitx and a Hamlib rig, both ways, with AMD text,
reject, terminate and scanning (ALE-DESIGN §17). So this proposal uses ALE for the parts the
first one invented, and keeps the first proposal's decisions where they still apply (§11).

## 2. What the design has to live with

- **Few channels, many stations.** A network has one gateway and up to tens of remotes, on
  one channel or a short list of them.
- **A Mercury call is expensive.** It takes 30 to 60 s before data moves, and a failed one
  wastes all of it.
- **An ALE call is cheap.** A handshake takes seconds, and it tells both stations that the
  other is there and the channel is usable, before Mercury starts.
- **Hidden stations.** A remote usually hears the gateway, but often not the other remotes.
- **No common clock.** Only some stations have GPS. The ALE 2G calls of this proposal need
  no clock; the robust calls of §9 do.
- **Half-duplex radios.** A station that is transmitting hears nothing.

## 3. The rule

1. **No Mercury call without an ALE link first.** A station calls with ALE. Only when the
   handshake completes does the data session start, on the channel the link is on (§4). Two
   calls that collide cost seconds of ALE words, not a minute of Mercury.
2. **The gateway is the hub,** as decided before (§11): data between two remotes goes
   through it. A remote calls only the gateway, for data; the gateway calls any remote.
3. **A remote with traffic calls the gateway itself.** It no longer waits for a poll. Its
   call carries a short request in AMD (§6), and the gateway answers it.
4. **The gateway calls a remote it holds traffic for,** and only then: no calls to check
   that a station is there (§11).
5. **Busy means the gateway, not only the channel.** Every remote hears the gateway. A remote
   that hears the gateway in a handshake, a link or a data session doesn't call, and waits
   `busy_hold_s` after the last time it heard it. This covers the remotes that can't hear
   each other: they all hear the hub.
6. **Voice goes first.** Any station may make an ALE voice call (RADEv2, SSB or FM) to any
   other. While a voice link is up on a channel, or the station decodes digital voice on it,
   no data call starts there; data waits `voice_hold_s` after the last voice (§11).

## 4. A data session on an ALE link

The ALE caller is also the Mercury caller, as in ALE-DESIGN §5.2, so that one station starts
both and nothing waits on a third party. A UUCP or NNCP session moves traffic both ways, so it
doesn't matter which side called.

- **The caller** asks radiod's transport layer (`api/internal/transport`, `Call`) to reach a
  station. The transport layer asks ALE for a link with a data hand-off. When the link is up,
  it runs the UUCP or NNCP call (`uucico`, `nncp-call`) over Mercury on that channel, as it
  does today. When the session ends, ALE terminates the link.
- **The callee** answers the ALE call (§5), and its Mercury, already listening through
  `uucpd` or NNCP's daemon, takes the session as today.
- This settles ALE-DESIGN's open item 3 (who owns the Mercury control slot when uucp runs):
  the transport layer does. ALE only places the link and releases it afterwards.
- A "call now" from the GUI goes to the same queue. One session at a time per station.

## 5. Who answers

ALE's `auto_respond` stays off by default (ALE-DESIGN §6.6). A HERMES network needs its data
calls answered without an operator, so a station gets a list of addresses it answers
automatically:
- a remote answers the gateway;
- the gateway answers its remotes.

Anything else waits for the operator (`ale.accept`), as now.

Each station's ALE address is its base callsign (the network's stations have short base
calls). The gateway knows its remotes' addresses from the station list it already keeps.

## 6. What a call says: AMD tokens

ALE 2G carries no field for why a station calls, so the reason travels in the AMD text at
link-up, as private tokens a HERMES station reads and a stock ALE radio just displays. That
is the same convention as the voice-mode token of ALE-DESIGN §5.1 (`~V:RADE`).

| Token | Sent by | Meaning |
|---|---|---|
| `~D` | either | a data call: hand the link to Mercury (§4) |
| `~Q:<n>` | a remote | it has traffic for the gateway, about 4ⁿ kB queued |
| `~P` | a remote | priority traffic |
| `~SOS` | a remote | an emergency (§8) |
| `~B` | the gateway | busy: try again later (a reject that says why) |

The exact spelling and the size steps go into ALE-DESIGN when this is built.

## 7. Collisions, retries and channel choice

- **Listen before calling.** ALE's `listen_before_tx` stays on, together with the busy rule
  of §3 (5).
- **Retries.** A call that isn't answered is tried again after a random, growing wait:
  `retry_interval_s` grows by `retry_backoff` each time, with `retry_jitter` spread, up to
  `retries` attempts. Then the station gives up until it has new traffic, and the traffic
  stays queued. Two remotes that collided once then don't keep colliding.
- **Soundings show the gateway and the channels.** The gateway sounds on each channel of the
  network's list every `sounding_interval_s`. A remote measures each sounding and keeps an
  LQA table: it calls the gateway on the best channel, and it knows the gateway is alive
  without being called. On a network with one channel there is nothing to choose, and the
  sounding is only the gateway's presence. The position beacon can do the same job on
  Mercury's waveforms (ALE-DESIGN §14.3).
- **Scanning.** On a network with several channels every station scans the list, and calls
  carry the scanning preamble. The list stays short, so calls stay short. On a network with
  one channel the stations listen on it, which is how they work today.
- **Invitations, if needed later.** If measurements on a busy network show remotes colliding
  on calls to the gateway, the gateway can invite them instead: a sounding with an AMD
  token opening a short window, which is the first proposal's poll. It is left out until
  collisions show up.

## 8. SOS

- **A remote with an SOS doesn't wait.** It calls the gateway at once with `~SOS`, ignoring
  `busy_hold_s` but not a transmission in progress, and repeats with a short random wait
  until it links.
- **The gateway answers an SOS first,** ahead of any queued call, and outside the time
  windows too.
- The position beacon still carries the emergency code on the air, and the SOS still goes
  through the store-and-forward layer ([store-and-forward.md](store-and-forward.md)).

## 9. Below the floor of ALE 2G

The stock ALE 2G receiver holds calls to about −5 dB in 3 kHz, and radiod's combining
receiver to about −14 dB (ALE-DESIGN §16, measured between two sBitx radios). Mercury's
robust modes work in that range too (MFSK500: 90 % of frames at −14 dB, ALE-DESIGN §14.1),
and on links where a 2G call fails. There, the same rules apply with
ALE's robust call layer (ALE-DESIGN §14): calls and replies as one-frame station messages
(packet type `0x07`, extension `31`) on Mercury's robust waveforms, with a rendezvous
schedule. That needs a station clock good to about a second: GPS or radiod's band clock. It
is a later phase. The first proposal's request and poll frames aren't needed for it: the
call and its accept do their job.

## 10. What stays the same

- **Time windows** set in the GUI limit when the gateway calls, except for an SOS. Remotes
  may call at any time.
- **Periodic frames get jitter.** Every periodic transmission gets a random spread per
  interval, from a generator seeded with the station's callsign: the soundings, the position
  beacon, any later broadcast. The first one after start waits a random delay too, so
  stations that power up together don't stay in step. `modem/beacon_tx.c` still sends at a
  fixed interval: that is a change to make.
- **The gateway's TCP calls** to the central server stay as they are.
- **Mercury doesn't change.** It is placed and released through ALE's hand-off.

## 11. Decisions kept from the first proposal

Decided on 2026-11-11, and still valid:
1. **The gateway is the hub.** On NNCP networks mail stays addressed to the final station,
   and is relayed through the gateway with NNCP's `via`, so it stays encrypted end to end.
2. **No idle calls.** The gateway doesn't call a station that has nothing waiting and didn't
   ask. Soundings and position beacons show that a station is there.
3. **Voice first:** §3 (6).

Dropped, because ALE does the job:
- the poll and request frames, and their slots;
- the colour code. ALE calls carry addresses, and a station answers only its own; the
  gateway answers only its remotes (§5). Two networks on one channel still share its airtime;
  separate channel lists keep them apart.

## 12. Parameters

Network-wide, with per-station overrides. Each gets a named default with its reason when it
is built.

| Parameter | Meaning |
|---|---|
| `channels` | the network's channel list (ALE's channel file); one channel means listen, more means scan |
| `answer` | addresses answered automatically (§5) |
| `retries`, `retry_interval_s`, `retry_backoff`, `retry_jitter` | call attempts and the waits between them (§7) |
| `busy_hold_s` | how long a remote waits after last hearing the gateway (§3) |
| `voice_hold_s` | how long data waits after the last voice on a channel (§3) |
| `sounding_interval_s`, `sounding_jitter` | the gateway's soundings (§7) |
| `windows` | the gateway's time windows (§10) |

## 13. Order of work

1. **The data hand-off** of ALE-DESIGN §5.2, driven by the transport layer (§4), and the
   automatic answer list (§5).
2. **The gateway calls through it:** the transport layer replaces `caller.sh` and NNCP's call
   schedule for calls over the air; the gateway calls remotes it holds traffic for.
3. **Remotes call the gateway** with `~Q`, `~P` and `~SOS`, with the busy rule and the
   retries.
4. **Jitter** for the beacon and the soundings; soundings and LQA for channel choice.
5. **The robust call layer** for links below the ALE 2G floor (ALE-DESIGN §14).

Each step is measured on the bench before the next.

## 14. Open questions

1. **Remotes call directly (§3 (3)), or wait for an invitation (§7)?** This proposal lets
   them call and keeps invitations for when collisions show up.
2. **Who sends the Mercury call:** the ALE caller (this proposal), or always the gateway?
3. **Scanning:** every station scans a short list (this proposal), or the gateway listens on
   one channel and only the remotes scan?
4. **AMD tokens:** the spelling in §6, and whether they clash with AMD usage on the networks
   that matter.
5. **ALE addresses:** the base callsign, or a separate ALE address per station?
6. **Remote-to-remote voice:** allowed while the gateway is busy on the same channel, or held
   like data?
7. **Defaults** for the parameters in §12.
