# ALE user guide

ALE (Automatic Link Establishment) calls another station for you. You give the station's address;
the radio checks that the channel is free, calls, waits for the answer and tells you when the two
stations are linked. You then talk, or send data, on that channel.

This guide is for the people who set up and operate a station. The reference for every setting is
the README's [ALE section](../README.md#ale-2g), and for programs the
[API reference](API-REFERENCE.md#tag-ale).

- [1. Before you start](#1-before-you-start)
- [2. Set up a station](#2-set-up-a-station)
- [3. The ALE page](#3-the-ale-page)
- [4. Call a station](#4-call-a-station)
- [5. Answer a call](#5-answer-a-call)
- [6. Voice and data on a link](#6-voice-and-data-on-a-link)
- [7. 2G or 4G, Deep or Fast](#7-2g-or-4g-deep-or-fast)
- [8. Several channels: scanning](#8-several-channels-scanning)
- [9. When something doesn't work](#9-when-something-doesnt-work)
- [10. What has been tested](#10-what-has-been-tested)

## 1. Before you start

- **Antenna or dummy load.** A station that listens with automatic answering transmits by itself when
  it is called. Connect the antenna, or a dummy load, before turning ALE on.
- **A frequency you may use**, in USB, the same on every station.
- **An address for each station:** 1 to 15 capital letters and digits. The callsign without the hyphen is
  a good choice: `AB1CDE-4` becomes `AB1CDE4`.
- **A login** with the operator or admin role on the station's web pages.

**While ALE listens or scans, the radio belongs to ALE.** Nobody else can change its frequency or
transmit, and that includes ordinary Mercury calls (mail and files) that don't go through ALE. Press
**Monitor** to give the radio back.

## 2. Set up a station

### With hermes-installer

Check that your installer's `docs/station-files.md` lists the ALE settings below. If it does,
put them in the station file and run the installer. Otherwise follow the manual steps.

```sh
RADIOD_API_V2="true"        # the ALE page needs it
ALE="true"
ALE_START="listen"          # monitor, listen or scan when the station starts
ALE_AUTO_RESPOND="true"     # answer calls without an operator
ALE_GENERATION="4g"
```

The network's addresses and channels are in `conf/ale/<network>.addresses` and
`conf/ale/<network>.channels`.

### By hand

1. Stop the modem, then the radio daemon, which rewrites its files while it runs:
   `sudo systemctl stop modem radiod`.
2. In `/etc/hermes/core.ini`:

   ```ini
   [main]
   api_v2_enable = 1

   [ale]
   enable_ale = 1
   start = listen
   self_address = AB1CDE4
   auto_respond = 1
   generation = 4g
   ```

3. For 4G, list **every** station in `/etc/hermes/wale-addresses`, one a line: its address and a number
   of its own. The file must be the same on all stations.

   ```
   AB1CDE4  4
   AB1CDE7  7
   ```

4. In `/etc/hermes/user.ini`, set the frequency, `mode = "USB"` and TX power on the active profile.
   On an sBitx, ALE sends calls and replies on a data profile (`operating_mode = 1`). It uses the
   active data profile or, if you start on a voice profile, the first data profile in the file.
   **Check TX power on that data profile before enabling automatic answers.** For 4G, set
   `bpf_high = "3500"` on the same profile. The usual 3100 Hz filter costs about 2 dB on 4G.
5. Start them again: `sudo systemctl start radiod`, then `sudo systemctl start modem`.

Run `journalctl -u radiod -b` and look for `listening as AB1CDE4`. On Hamlib, also check
the `[media]` capture and playback lines for the correct codec and rates. Check for device
open errors. If an older daemon reports Listen without starting audio, set
`enable_audio_bridge = 1` under `[main]` and restart. The sBitx uses its own audio path.

## 3. The ALE page

### Try the demo

Open [ale-demo.html](../gui_interface/web/ale-demo.html) in a browser or use
**ALE demo** on the station home page. The simulator starts offline and
generates all of its own events. The illustration shows the two endpoints.
It does not measure terrain or propagation.

1. Keep **B0AB** as the destination. Switch from **Fast** to **Deep**.
   At 10.145 MHz the peer heard us at +2 dB. That clears the Deep threshold,
   so this channel moves ahead of the unmeasured one.
   Choose **Noise & use**. The strong 5.357 MHz channel has a −58 dBFS
   floor, well above the other three. This is why it is tried late.
2. Select **Simulate no answer on the first channel**, choose **RADEv2 voice**
   and press **Call B0AB**. Watch the attempt counter, setup SNR and voice
   status. End the link and check the new channel order.
3. Try **Simulate incoming call** to answer or decline. Use **2G** to try
   a voice call or **Mercury data** for a data handoff. The simulator models
   control and readiness only. It sends no audio or application data.
4. Choose **4G WALE** and set **Waveform** to **Auto**. Select 14.109 MHz
   under **Channel order** and press **Test link**. Check **Activity** for
   both SNRs. The channel now has enough information for Fast. Select
   **All 4 channels** to simulate a sweep, or **Cancel call** to stop it.

### Connect to a station

Open the station's copy over HTTPS, choose **Connect station**, and sign in
or reuse the station session. The page clears simulated data. It subscribes to
`ale.state` and `ale.events` and uses `ale.rank` to preview a destination.
Hover over an SNR or an unanswered result for its timestamp. **Refresh**
updates the preview. The scanner can move before the call starts.

Live operation follows your role. Confirm each station action carefully.
Listen and Scan can answer automatically when the station is configured to
do so. Disconnecting closes the display only. End any call separately.

### Standard controls

Open `https://<station>:8080/ale.html` and log in. The top line shows the mode, the state, whether the radio is
transmitting, and who may use the radio.

| Button | What it does |
|---|---|
| **Monitor** | Only receives. ALE never transmits, and the radio is free for other use. |
| **Listen** | Waits on the radio's current frequency, can be called and can call. |
| **Scan** | The same, going round the channel list. |
| **Sound** | Transmits the station's address once, so that others can see they hear it. |
| **Sound TWAS** | The same, saying that the station is not taking calls. |
| **Terminate link** | Release voice PTT first. If the radio is still keyed the command returns busy. Retry after releasing PTT so the peer hears the termination. |

Choosing a mode here lasts until radiod restarts; `start` in `core.ini` is the mode it starts in.

The list at the bottom shows everything heard and done, newest first. Untick **every word decoded and
every retune** to see only calls, links and messages.

## 4. Call a station

1. Press **Listen**, or **Scan** with a channel list.
2. Type the other station's address.
3. Choose what the link is for: **link only**, **voice, SSB**, **voice, RADEv2** or **data (Mercury)**. If you
   choose **link only**, the station called uses its own `handoff` setting.
4. Choose **2G** or **4G**, or leave `ale:generation`, the station's own setting.
5. Add a short message if you like. It appears on the other station's screen.
6. Press **Call**.

Both stations need RADEv2 selected as the digital voice codec for a RADE
call. A station configured for D-Star declines RADE requests without
transmitting, even with auto-answer enabled. This also applies when RADE
is the default voice handoff. Explicit SSB, data and LQA remain available.

When Mercury leaves an ARQ session, ALE releases the link after the
settling period. This also applies to failed connections. Start a new ALE
call before a UUCP redial.

On a 4G call, the radio checks that the channel is free (`LBT`), sends the call (`CALLING`) and waits
for a reply (`WAITING`). **Terminate link** cancels the entire outgoing call, including any
channels left to try. During the initial probe the radio stops immediately. If the other
station may have heard the request, the radio sends a termination before it resumes scanning.

Wait for **LINKED**. In our bench tests with three channels to scan, this took 6 to 9 seconds in 4G
and 16 to 19 seconds in 2G. When you are done, press **Terminate link**.

## 5. Answer a call

- With `auto_respond = 1` the station answers by itself.
- Without it, the page shows **Call from** with **Accept** and **Reject**. Answer quickly: a 4G caller waits
  only about 3 seconds. With nobody at the radio all the time, use automatic answering.
- To answer only some stations automatically, leave `auto_respond = 0` and list them:
  `answer = AB1CDE4, AB1CDE7`.

## 6. Voice and data on a link

**Voice.** Once linked, key the radio and talk as usual. The link ends when either station presses
**Terminate link**, or after 2 minutes with nobody talking.

**Data.** The channel goes to Mercury on both stations. The transfer has to start within 2 minutes, and the
link ends by itself when the transfer is over.

**Mail and files by themselves.** While ALE listens or scans, a call placed through the station API's queue
(`POST /api/v2/queue/call`) links by ALE first, sends what is waiting and ends the link. For this:

- the station called has to be in `auto_respond` or `answer`;
- its ALE address has to be its callsign **without the suffix**: `AB1CDE-4` is called as `AB1CDE`. So each station
  needs its own base callsign. In a network whose stations differ only in the suffix (`-4`, `-7`), this
  does not work yet: use **Monitor** mode for mail, or call by hand from the ALE page.

## 7. 2G or 4G, Deep or Fast

In **Listen** or **Scan**, a station can answer both 2G and 4G calls. For 4G, both addresses must
be in the address table. The generation you choose applies to outgoing calls. **Monitor** never answers.

| | Use it when | Time to link | Weakest signal (SNR in 3 kHz) |
|---|---|---|---|
| **4G Deep** | the normal choice | about 8.5 s | about −8 dB |
| **4G Fast** | signals are good | about 5.5 s | about +1 dB |
| **2G** | the other radio is not a HERMES one | 16 to 19 s | about −5 dB (standard receiver) |

- 4G is WALE, MIL-STD-188-141D Appendix G. Both stations need each other in `wale-addresses`.
- 2G is MIL-STD-188-141B. It needs no address table.
- Deep is the default. `wale_waveform = fast` in `core.ini` changes it, and a program can choose for each
  call with `"waveform"` in `POST /api/v2/ale/call`. The station called answers in the waveform it
  was called in.
- With `wale_waveform = auto` or `"waveform":"auto"` on a 4G call, the
  station chooses Fast only when both recent SNRs reach +10 dB and the
  channel is neither noisy nor unanswered. It uses Deep otherwise,
  including for soundings. This is separate from **Generation → Auto**,
  which chooses between 2G and 4G.

## 8. Several channels: scanning

Frequencies that work at noon may not work at night, so a network can agree on a few and let ALE find one.
List them in `/etc/hermes/ale-channels.ale`, the same on every station:

```
6978000 USB day
4500000 USB night
```

Start every station in **Scan**. A caller tries the channels in turn until the other station answers. Keep the
list short: each channel makes every call longer.

4G uses the lower of the recent receive SNR and the SNR reported by the peer.
If only one is known, it uses that one. Good channels come first, then unknown,
weak, noisy and unanswered channels. Unanswered channels retain their SNR
order. A matching confirmation, a later reception from that peer on the
same frequency or expiry clears the penalty. Set `lqa_max_age_h` in `[ale]`
to change the lifetime of each observation (1 to 720 hours, default 24).
The order stays fixed through one call. In Listen, 4G uses only the dial.

**Test link transmits on a live station.** Check the destination and the
frequencies in the confirmation. Each successful request gets the peer's
SNR report and sends a termination as soon as the peer can receive again.
It never starts voice or Mercury.
When a sweep ends, the history retains the time of the last successful
contact even if later channels failed. The frequency and result fields
describe the final attempt.
The caller also measures the reply. The called station follows its usual
answer policy. A busy channel or missing reply can leave gaps in the results.

An operator can send the following WebSocket command. The same `args` object
is the body for `POST /api/v2/ale/lqa-exchange`.

```json
{"type":"cmd","id":"q1","cmd":"ale.lqa_exchange","args":{"to":"B0AB","waveform":"auto","channels":[6978000]}}
```

Use unique frequencies in Hz from the station plan. Omitting `channels`
requests **all** ranked channels in Scan or the current dial in Listen.
Follow `ale.events` for individual results and use `ale.rank` to refresh
the measurements. To stop the sequence, send `ale.terminate` with its
`call_id`. Disconnecting alone leaves it running.

In the demo, **Noise & use** shows the local floor and how often the scanner
heard activity in the last 16 visits to each channel. A blank reading means
the receiver has no recent measurement. The sBitx reports dBFS and Hamlib
reports dB relative to S9. Compare readings from the same receiver.
By default, the scanner marks a channel noisy when the floor exceeds the
median of measured channels by more than 10 dB. Adjust `noise_margin_db`
and `noise_max_age_min` (default 30) in `[ale]`. Stopping ALE clears these
local observations. Stored SNR history survives.

The antenna has to be matched on every channel of the list. Check the SWR on each one before leaving a
station scanning.

## 9. When something doesn't work

| What you see | What to do |
|---|---|
| The page says ALE is not running | Set `enable_ale = 1` and restart radiod. |
| **Call** is grey | Press **Listen** or **Scan** first. If those are grey too, your login is not an operator's. |
| "(no ale:self_address)" | Set `self_address`. |
| 4G calls are refused, 2G ones work | Your address or the other one is missing from `wale-addresses`, or the file was changed and radiod was not restarted. |
| A station shows as `#12` | That number isn't in this station's `wale-addresses`: the files differ. |
| "the channel is busy" | Someone is transmitting, or there is noise on the frequency. Wait and call again. |
| "no response" | Check that the other station is in Listen or Scan, on the same frequency and in USB. Ask it to press **Sound** and see if you hear it. Then check power and SWR. |
| Mail stopped going out | The station is in Listen or Scan, and ALE has the radio. Press **Monitor**. |
| The frequency can't be changed | The same: press **Monitor**. |
| ALE went back to Monitor by itself | Check for an unconditional PTT off request while ALE owned the radio. A client releasing only its own transmission does not stop ALE. Press **Listen** again. |

`journalctl -u radiod | grep '\[ale\]'` has the details, with the signal strength of each 4G call.

## 10. What has been tested

Bench tests with sBitx radios and an IC-7100 on dummy loads covered calls, answers,
messages, voice and Mercury transfers. The timings and signal levels above come from
the bench and simulation.

On 19 December 2026, stations on antennas established 17 of 19 Deep links and 8 of 30
Fast links. Conditions varied during the trial, so these counts cannot predict the success
rate on another path. A later data test delivered a verified 519-byte UUCP file and returned
control to ALE.

Details: [ALE-DESIGN.md](ALE-DESIGN.md) for 2G, [WALE-PLAN.md](WALE-PLAN.md) for 4G.
