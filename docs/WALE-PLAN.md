# 4G ALE (WALE) in radiod: a plan

2026-12-06 · plan for review · builds on [ALE-DESIGN.md](ALE-DESIGN.md) §13 and §14

MIL-STD-188-141D Appendix G specifies fourth-generation ALE, "Wideband ALE" (WALE). This note
plans implementing both its waveforms, the robust Deep WALE and the quick Fast WALE, and its
asynchronous link setup in radiod, beside the 2G ALE we have. It records what the standard says, what we would build, how we would
know it works without a peer radio, and in which order.

## 1. Why, and why not

**For it:**
- **It's a standard, and it's current.** WALE is fielded in L3Harris Falcon III and Collins
  HF-9500M radios. A HERMES station that speaks it can link with those radios, as a 2G station
  links with 2G radios today.
- **It needs no common clock.** WALE scans asynchronously as well as synchronously (G.4.1.2). An
  asynchronous call is a capture probe of short known blocks, then the request. 3G is best only
  in its synchronous mode, and many of our stations have no GPS fix.
- **It links fast.** With 200 ms dwells, a 10-channel asynchronous network links in about 3.5 s
  (Johnson, *Wideband ALE*, HF'16), against 10 s or more for a 2G scanning call.
- **It includes 2G.** A WALE station must accept 2G calls (G.4.1.7); we have those (PC-ALE).
- **We have the specification.** Appendix G is complete in MIL-STD-188-141D (§8). 3G is not:
  141D only points to STANAG 4538, which we don't have.

**Against it, or at least not for this reason:**
- **It is not more sensitive than what we can build on Mercury.** Table G-III requires Deep WALE
  to link 50 % of the time at −8 dB SNR (3 kHz) on AWGN, −5 dB on the "good" channel and −2 dB
  on the "poor" one; 95 % at −6, +2 and +4 dB. Our combining 2G receiver detects calls at
  −14 dB (ALE-DESIGN §16), and Mercury's MFSK500 decodes 90 % of frames at −14 dB (§14.1). So
  for links between our own stations, the robust call layer on Mercury (ALE-DESIGN §14) is
  still the deeper one. WALE's value is the standard and the fast asynchronous linking.
- **There is no open implementation to compare against** (searched 2026-12-06: none for 3G or
  4G; open 2G ones exist). Proving it right needs the standard's own performance table and,
  in the end, a real WALE radio (§6).

## 2. What WALE is (from 141D Appendix G)

### 2.1 Deep WALE

| Part | Specification | Section |
|---|---|---|
| Modulation | 8PSK on an 1800 Hz subcarrier, 2400 symbols/s, both to 10 ppm | G.5.1.3 |
| PDU | 96 bits: 10 octets and a CRC-16 (polynomial 0x9299 in STANAG 5066's reflected form, initial 0xFFFF, final XOR 0xFFFF) | G.5.2 |
| Coding | convolutional, K=9, rate ½, tail-biting (preloaded with the first 8 bits, flushed with them): 192 coded bits | G.5.1.1 |
| Interleaving | the 192 bits loaded at (n × 25) mod 192, read out in order | G.5.1.2 |
| Data symbols | 4 coded bits pick one of 16 Walsh sequences of 16 elements, repeated 4 times: 64 symbols per 4 bits, scrambled by a 159-bit shift register with a tap after bit 31 | G.5.1.7.2 |
| Preamble | 240 ms: 18 Walsh symbols of 32 chips; 14 fixed di-bits, then the waveform (Deep = 0), more-PDUs bit and a 4-bit countdown | G.5.1.7.1 |
| Capture probe | blocks of 96 known symbols (40 ms), repeated, ahead of an asynchronous call or termination | G.5.1.5 |
| TLC blocks | 32 known symbols (13.3 ms) each, optional, for the transmitter's level control and the receiver's AGC | G.5.1.4 |
| Air time | 576 preamble + 48 × 64 data = 3648 symbols: 1.52 s a one-PDU transmission (Johnson: about 1.55 s), plus any capture probe | |
| Linking (Table G-III) | 50 %: −8 dB AWGN, −5 dB good, −2 dB poor; 95 %: −6, +2, +4 dB | G.4.3.3 |

Deep WALE thus carries 192 coded bits as 48 groups of 64 symbols: 75 bps of PDU data.

### 2.2 Fast WALE

Fast WALE (G.5.1.8) is for "relatively benign channels (voice quality or better)". It shares the
modulation, the PDU, CRC, code, interleaver, capture probe and TLC blocks with Deep WALE; only the
preamble and the data symbols differ.

| Part | Specification | Section |
|---|---|---|
| Frame | TLC blocks or capture probe, preamble (288 symbols), then K32 U96 K32 U96 K32: known blocks (K) around two blocks of 96 data symbols (U) | G.5.1.8.1, Figure G-9 |
| Preamble | 120 ms: 9 Walsh symbols of 32 chips; 5 fixed di-bits {3, 3, 1, 2, 0}, then the waveform (Fast = 1), more-PDUs bit and two unused di-bits (0) | G.5.1.8.2 |
| Data symbols | BPSK: each coded bit is 8PSK symbol 0 or 4, scrambled by modulo-8 addition with a 9-bit register (OCR reads x⁹ + x⁴ + 1), set to 1 at each data frame and shifted 3 times a symbol | G.5.1.8.3.2 |
| Known blocks | {0, 0, 0, 0, 0, 2, 4, 6, 0, 4, 0, 4, 0, 6, 4, 2}, sent twice, not scrambled | G.5.1.8.3.1 |
| Air time | 288 + 3 × 32 + 2 × 96 = 576 symbols: 0.24 s a one-PDU transmission, plus any capture probe | |
| Linking (Table G-IV) | 25 %: 0 dB AWGN, +3 dB good, +3 dB poor; 50 %: +1, +5, +5; 95 %: +2, +10, +10 | G.4.3.3 |

### 2.3 Both at once

- **One detector catches either preamble.** Fast's 5 fixed di-bits are Deep's last 5
  ({…, 3, 3, 1, 2, 0}). A correlator on those 5 and the 4 final di-bits finds either preamble, and
  the first final di-bit (0 Deep, 1 Fast) says which. This holds on air: G.5.1.6 scrambles every
  32-chip preamble symbol with the same fixed 32-symbol sequence, so equal di-bits are equal
  symbols in either preamble.
- **What Fast adds is an equaliser.** Deep's long Walsh symbols are decoded by correlation; Fast's
  data symbols are single 8PSK symbols (0.42 ms), so multipath of a millisecond or two spreads each
  over several. The known blocks give the channel estimate, and an equaliser (as in MIL-STD-188-110
  serial-tone modems) undoes it. That is the one new block; the rest is a second framing of shared
  parts.
- **Why both.** Fast needs about 9 dB more signal than Deep, but Mercury's data modes need more
  than Fast anyway. On a channel good enough for the transfer that follows, Fast sets the link up in
  a sixth of the air time a PDU: request and confirm in about 0.5 s of PDUs, against about 3 s. Deep
  is for the channels where only a link, voice or a short message gets through.

## 3. The link setup we would build

The asynchronous two-way point-to-point link setup (G.5.5.5), on our channel lists:

1. **Listen before transmitting** on the calling channel.
2. **Capture probe** for at least *d*min × (*C* + 2): *d*min the asynchronous dwell, *C* the
   channels scanned. With our three channels and a 200 ms dwell, 1 s.
3. **Preamble and LSU_Req** (Figure G-13): caller and called addresses, traffic type,
   sub-channels. Sent in the channel's waveform (§4).
4. **LSU_Conf** from the station called, after *T*Confirm, in the waveform it was called in. Other scanning stations that heard the
   probe go back to scanning once the request isn't for them.
5. **Traffic**, handed to voice or Mercury as today (ALE-DESIGN §5, §18, §20); a termination
   PDU, preceded by a capture probe, ends the link.
6. **Timeouts:** the caller sends LSU_Term(NO_RESPONSE) and returns to scanning without a confirm
   in *t*response + *t*tune; the called station does the same if no traffic starts in *t*traffic
   (G.5.5.4.1, timing in G.5.5.11).

**Addresses** (G.5.3) are 16-bit numbers; the 3–15 character names are for people. A network
assigns them: radiod would take a table from the channel-list file or `core.ini` (callsign to
number), as the hand-off already maps callsigns to stations.

**Left out of the first version:** synchronous scanning and its time distribution (G.5.7), the
wideband sub-channel negotiation (G.5.5.3: we use 3 kHz channels), point-to-multipoint and
one-way setup, sending binary or stand-alone messages (G.5.6; a call's text message is in, §16),
and linking protection (G.5.8, NATO HALFLOOP).
The PDU fields they use are sent as the standard says for "none".

## 4. How it fits radiod

- **A second engine.** ALE-DESIGN §13 already keeps a generation-agnostic boundary: start, call,
  terminate, state, events. A `wale_engine` sits beside `ale_engine` (PC-ALE) behind it, chosen
  by the channel's or the call's `generation` (`2g`, `4g`). Both receivers listen at once while
  scanning: a 2G call and a WALE capture probe are both caught.
- **The waveform.** `core.ini`'s `wale_waveform = deep | fast` (default `deep`, read at start) says
  which waveform our calls and soundings use; a call or a sounding may give its own (the API's
  `waveform`, 2026-12-14). Answers use the waveform of the call; a station receives both always. A
  setting per channel in the channel list is not built. Choosing by the channel's last measured SNR
  (`auto`) waits for LQA (§5, phase 5; §17).
- **The modem, in C, from scratch.** Nothing we have does serial-tone 8PSK: Mercury's PSK is OFDM.
  - **Sample rate:** 2400 symbols/s doesn't divide 8 kHz, so the modem runs at 9600 Hz (4 samples
    a symbol) behind a 6:5 resampler to `modem_audio`'s 8 kHz.
  - **TX:** PDU → CRC → convolutional code → interleave → (Deep) Walsh → 159-bit scrambler, or
    (Fast) BPSK → 9-bit scrambler between known blocks → 8PSK → RRC-shaped (G.5.1.9) → 1800 Hz.
  - **RX:** capture-probe and preamble correlators, one for both waveforms (§2.3), with a frequency
    search for the radios' offset and Doppler → timing → (Deep) descramble and Walsh correlation per
    64-symbol group, or (Fast) channel estimate from the known blocks, equaliser, descramble → soft
    bits → deinterleave → Viterbi (K=9, tail-biting: wrap-around decoding) → CRC.
  - **Size:** a few thousand lines. The heavy parts are the Viterbi decoder (256 states, 192 bits
    a PDU: light for a Pi) and Fast's equaliser (192 data symbols a PDU: also light).
- **The link layer** follows §3's state machine; the hand-off to voice and data, the answer list,
  the busy rule and the tokens' meaning carry over. WALE has no AMD in its link setup; the
  traffic type field of LSU_Req says voice or data instead.
- **The API:** `generation` on `ale.call` and in the channel list; WALE events in `ale.events`
  (`call`, `linked`, as today, with `generation: 4g`).

## 5. Phases

Each phase is measured before the next.

| Phase | Work | Done when |
|---|---|---|
| 0 | **The specification, clean.** Our 141D PDF has scanned pages: the tables (TLC, capture probe, Walsh, the Deep scrambler's start, Fast's known block and scrambler polynomial) come only through OCR, which garbles them. Type them in by hand from the page images, cross-check against Johnson's book, and write them as C tables with their sources. | every table checked twice, by two different readings. **Done** 2026-12-08: §9 |
| 1 | **TX and blocks, both waveforms:** CRC, encoder, interleaver, Walsh, both scramblers, modulator, both preambles, Fast's framing, capture probe. Unit tests per block (CRC against STANAG 5066's code; encoder against the polynomials). | a PDU on air at the right length and spectrum, checked on the Airspy. **Done** 2026-12-08: on air between two sBitx (§10) |
| 2 | **RX, both waveforms:** the shared detector, synchronisation, Deep's Walsh demodulation, Fast's channel estimate and equaliser, Viterbi, CRC. Loopback through `utils/hf_channel.c`, which already has MIL-STD-188-110D's channels. | Tables G-III and G-IV met in simulation (Deep 50 % at −8 dB AWGN, −5 good, −2 poor; Fast at +1, +5, +5). **Done** 2026-12-12: §11 |
| 3 | **Link layer:** asynchronous scanning with the capture probe, LSU_Req/Conf/Term, timeouts, addresses, `wale_waveform`, hand-off; both engines listening. | two sBitx on dummy loads link with WALE, scanning three channels, in each waveform, and run a data call over it. **Done** 2026-12-12: §12 (and the IC-7100 over Hamlib) |
| 4 | **A peer.** A WALE-capable radio (Falcon III, Collins) to call and be called by, or recordings of real WALE calls to decode. | linked with a radio we didn't write |
| 5 | **Link quality and channel noise** (§17) covers shared measurements, best-first calling, local noise, two-way LQA exchange and `wale_waveform = auto`. The REST report is pending. | the tests of §17.5, and on air the call going first to the channel that worked |
| 6 | Re-linking on a fading link, synchronous scanning (with GPS or the band clock), point-to-multipoint. | |

Phases 0–2 need no radio and settle whether our reading of the standard is right; phase 4 is
the only real proof of interoperability.

## 6. Risks

- **Misreading the standard** with nobody to compare against: a bit order, a scrambler start,
  a Walsh table entry. Phase 0's double reading and phase 2's performance target catch much of
  it; only phase 4 catches all of it.
- **No peer.** Without one, WALE between our own stations works but isn't known to interoperate,
  and between our own stations the Mercury-based robust layer is deeper (§1). Worth finding a
  peer (a partner organisation's Falcon III, an HFIA test event) before phase 3.
- **The equaliser.** Fast WALE's "poor" channel spreads each symbol over about 5 more (2 ms at
  2400 symbols/s). The equaliser has to settle on the known blocks alone; phase 2's Table G-IV
  target says whether it does. *It does (§11).*
- **CPU.** A second receiver beside PC-ALE's and the combining one, on a Pi 4 that runs Mercury
  too. The correlators run only while scanning or calling; to measure in phase 2. *Measured: 3 % of a Pi 4 core while listening (§11).*

## 7. Open questions

1. ~~**Scope of the first version:** Deep WALE only, or Fast WALE too?~~ Both (2026-12-06): Fast
   shares nearly every part and the detector (§2.3); it adds the equaliser.
2. ~~**Addresses:** a per-network table of 16-bit numbers, or a rule from the callsign (a hash
   collides; a table doesn't)?~~ A table only (2026-12-12): `ale:wale_address_file`, the same on
   every station of a network; a station not in it can't be called or answered in 4G (§12).
3. **A peer:** is there a WALE radio we can get time on?

## 8. Sources

- MIL-STD-188-141D, Appendix G (and Appendix A for 2G, Appendix C pointing to STANAG 4538):
  `uucp-hf/ale/standards/MIL-STD-188-141D.pdf` in the project's files; pages 305–316 are images.
- MIL-STD-188-110D (serial-tone equalisation, as for Fast WALE; Appendix E for the channel
  simulator).
- E. E. Johnson, *Wideband ALE — the next generation of HF*, HF'16, 2016; and *Third-generation
  and wideband HF radio communications* (book).
- STANAG 5066 Ed. 3 (the CRC).
- ITU-R Handbook *A tutorial on frequency adaptive communication systems in the HF bands*
  (HDB-64, 2022), and Recommendations ITU-R F.1110 and F.1778 (link quality and channel use, §17).

## 9. Phase 0: the tables

The tables are in `modem/wale_tables.c` and `modem/wale_tables.h`, with the page each comes
from. `tests/modem/test_wale_tables` checks them.

**How they were read.** In the standard's Appendix G, printed pages 304–306 and 309–312 are
scanned images, as are Figures G-7 and G-10; pages 307 and 308 (the Deep preamble, the Deep
scrambler's 159-bit start) are text. Each table on a scan was read twice:
- by eye, from a 400 dpi render;
- by OCR (tesseract), from the same render.

The two readings differed only where the OCR read a 7 as 1, a 0 or a 5 as 9, or ran digits
together. Every difference was settled on a zoomed crop, and each time the crop agreed with the
reading by eye. Johnson's book (2013) predates WALE and has none of these tables.

**What the structure confirms.** Where a table follows a rule, the test checks it against the
rule as well:
- **Table G-IX** (Deep data Walsh): row *q*, chip *j* is 4 when *q* AND *j* has odd parity.
  That is the 16 × 16 Sylvester–Hadamard matrix.
- **Table G-VIII** (preamble Walsh): the normal sets are the first 4 chips of G-IX rows 0–3,
  and the exceptional sets the first 8 chips of rows 4–7. All eight are orthogonal over 32 chips.
- **Fast WALE's probe K:** the 4 × 4 Frank sequence (symbol 2*rc* mod 8), whose periodic
  autocorrelation is zero off the peak.
- **Preambles:** Fast's fixed di-bits {3, 3, 1, 2, 0} are Deep's last five.
- **Lengths and timings:** 240 ms and 120 ms preambles; a Fast frame of 576 symbols.
- **Interleaver:** (25 *n*) mod 192 is a permutation.
- **Fast scrambler:** x⁹ + x⁴ + 1, as drawn in Figure G-10, has period 511.

**What only the readings support:**
- TLC (256 symbols) has no structure to check against, and no recording has confirmed it yet
  (below). None of it is a run of the Deep scrambler's output.
- In TLC, symbols 1 and 7 are rare (16 and 18 of 256, against 34–40 for the others). Both
  readings agree on every one, so this seems to be by design.

**Checked against recordings** (2026-12-12). Two public sample recordings of another WALE
implementation, on the Signal Identification Wiki's "4G ALE WALE" page: an asynchronous call
in Deep WALE (150 capture probe blocks, the preamble, one PDU) and a confirm in Fast WALE (the
preamble, K, one PDU). Both are clean, 4 samples a symbol, so every symbol was read without
error:
- **Capture probe:** all 150 blocks equal our 96 symbols. A third recording, of an on-air
  call at 6950 kHz, has them too (0 to 2 errors a block, from noise).
- **Deep:** the preamble equals ours for one PDU (M = 0, counter 0), so nScramble, the
  preamble Walsh sets and the fixed di-bits are right. Under our 159-bit scrambler, its
  start and Table G-IX, the data is 48 exact Walsh words, each sent 4 times.
- **Fast:** the preamble and the K blocks equal ours.
- **The code:** both PDUs decode, with our bit order, interleaver and taps, to exact
  codewords; any other reading leaves 22 to 24 coded bits wrong.
- **The CRC** of neither PDU checks. Their contents are protected (linking protection,
  Appendix H, covers all 96 bits) or made up; nothing about our CRC follows from that.
- `tests/modem/test_wale_tx` builds both transmissions again from the decoded PDUs and must
  give the recordings' symbols exactly.

The on-air call has a standard capture probe, but no part of our preambles or TLC after it,
even in 32-symbol pieces. That agrees with published analyses of these on-air calls, which
find a longer preamble than G.5.1.7.1's (a proprietary variant). So that call confirms only
the capture probe.

**What the standard leaves open**, and how each point was settled:
1. **Fast scrambler bit order.** Figure G-10 takes the symbol from x², x¹ and x⁰, but doesn't
   say which is the MSB. We read x² as the MSB, in the order drawn. **The recording
   agrees:** of every 9-bit LFSR, phase and bit order, only ours descrambles it.
2. **Fast scrambler reset.** It "shall be initialized to 1 at the start of each data frame".
   We read a frame as one PDU's K U K U K (Figure G-9). **The recording says otherwise:** the
   scrambler starts again at each 96-symbol data block U. With that, all 192 data symbols
   descramble to 0 or 4 (115 of 192 with one start per PDU). Fixed in `wale_fast_pdu()`.
3. **CRC bit order.** The register method, preset and inversion are given, and so is where the
   CRC's bits go. **G.5.2.2 settles the rest:** it gives STANAG 5066's C code for the CRC (the
   reflected polynomial 0x9299, each octet LSB first, preset and inverted), and ours fills the
   same octets for any PDU (`test_crc_standard_code`).
4. **Encoder taps.** T1 and T2 are given as polynomials, so their direction depends on the
   figure. Figure G-7 feeds the input into the x⁸ cell, so x*ᵏ* is the input delayed 8 − *k*.
   The masks are written that way. **The recordings agree** (the code, above).

## 10. Phase 1: the transmit chain

`modem/wale_tx.c` covers every block from a PDU's octets to the audio:
- the PDU's bits and its CRC;
- the tail-biting code and the interleaver;
- both preambles;
- Deep's Walsh data with the 159-bit scrambler;
- Fast's U K U K data with its own scrambler;
- capture probe and TLC blocks;
- the 8PSK modulator: RRC with 0.35 roll-off, 1800 Hz, 48 kHz.

`wale_tx_symbols` puts a whole transmission together. `wale_tool gen` writes one as raw audio,
at 48 kHz or 8 kHz, for playing through a radio.

`tests/modem/test_wale_tx` undoes each block:
- **CRC:** sent MSB first, with a fixed residue over the 96 bits; any single flipped bit is caught.
- **Encoder:** equal to the circular code, pair *n* having bit (*n* + 8) mod 96 the newest.
- **Preambles:** descrambled and matched back to their di-bits. Fast's fixed part is the end of
  Deep's, symbol for symbol.
- **Data:** Deep descrambled and Walsh-correlated back to the interleaved bits across two PDUs;
  Fast back to its bits.
- **Modulator:** a matched filter recovers every symbol's phase within 3°. The power outside
  1800 ± 1720 Hz is under −30 dB (measured: −47 dB).

**Measured:**
- **Air time:** with two capture probe blocks, a one-PDU call is 1.61 s in Deep and 0.33 s in Fast.
- **Level:** the audio peaks 6.3–6.6 dB over its RMS, more than random 8PSK, because the Walsh
  chips are 0 and 4 only. `WALE_TX_LEVEL` is 0.5, so a call peaks at about 0.75.

**Readings taken** (the open points of §9, as coded):
- the Fast scrambler's x² is the MSB, and it restarts with each PDU;
- the CRC runs over the bits in the order they are sent;
- several Fast PDUs share their K blocks (K U K U K U K U K);
- the M di-bit is set when more than one PDU follows.

**On air (2026-12-08).** Two sBitx on dummy loads, 7.050 MHz USB, data profile, 20 %. The
sender played a Deep and a Fast call (`wale_tool gen`, two capture probe blocks, one PDU each)
into radiod's loopback. The receiver recorded its speaker output. An offline analysis found each
call by correlation and followed it in 0.1 s pieces (timing, phase and gain from the known
symbols), standing in for the phase 2 receiver.
- **Length:** 1.600 s and 0.320 s of symbols, 2.306 s apart, as sent. Offset −3 Hz, no
  measurable clock drift.
- **Spectrum:** centred on 1800 Hz, flat across the band, nothing above 3.6 kHz.
- **Symbols:** the link was 15.6 dB SNR. With 0–3500 Hz filters on both radios, the received
  symbols came out at 15.5 dB, with 2 of 3840 (Deep) and 2 of 768 (Fast) in error: only the link's
  own noise.
- **Filters:** with the data profile's default 0–3100 Hz, the received symbols came out at 13.1 dB
  and 1 % of symbols were in error. The filter cuts the top of WALE's 180–3420 Hz band. A WALE
  profile needs `bpf_high` of at least 3450 Hz (phase 3).

The Airspy was not needed: the receiving radio did the check.

## 11. Phase 2: the receiver

`modem/wale_rx.c` takes audio at 9600 Hz (4 samples a symbol) and reports capture probes and PDUs
through a callback:
- **Front end:** mixed down from 1800 Hz, the same root raised cosine as the transmitter.
- **Detector:** the 5 di-bits both preambles share (§2.3) and Deep's 14, scored in 16-symbol
  pieces summed without their phase, in three 40 Hz frequency bins (offsets to ±60 Hz). Every
  preamble Walsh symbol is one of 4 patterns, so each 16-symbol window is correlated once and the
  scores are sums from a ring. The scores are normalised by the signal's energy, floored at a share
  of the long-term average so that silence (exact zeros) matches nothing. A detection becomes a
  transmission only if the channel measured over the whole preamble has an SNR a real one would
  have (−12 dB Deep, −6 dB Fast; noise measures about −16 dB).
- **Preamble:** frequency and phase fitted on the known Walsh symbols; the 4 exceptional di-bits
  read coherently (waveform, M, counter); the channel's taps (2 ms of delay spread and more) and the
  noise measured on the whole preamble. (Since §14: the di-bits are decided together, among the
  values a preamble can carry, and Deep against Fast also weighs Deep's 9 fixed di-bits before the
  shared part.)
- **Deep:** a RAKE over those taps, the 16 Walsh words' correlations per 64-symbol group (the 4
  repeats summed after descrambling), max-log soft bits; each decision refreshes the taps, so the
  RAKE follows fading through the 1.28 s of a PDU. (Since §13: the taps reach 8 symbols each side of
  the timed path, and each tap's correlations are combined without their phase, weighted by its
  power.)
- **Fast:** the second half of each K block, against the Frank sequence, is a cyclic correlation:
  it gives the channel's taps directly. Taps are interpolated between K blocks, and a max-log
  BCJR (an MLSE equaliser with soft output, 32 states over the strongest 6 taps) gives each bit's
  soft value, the K symbols closing the trellis at both ends.
  Each tap is weighted by the share of its power that is signal, going by the preamble, which
  measures it on 280 symbols against a K block's 16. A path can come up after the preamble, so a
  tap whose power in the K blocks is over 8 times the noise's counts by that. Leaving weak taps
  out altogether did well in simulation but not on the radios, whose filters spread each symbol
  over several weak taps that carry signal. A window of 7 or 9 taps, unweighted, did worse than 6.
- **Both:** deinterleave, soft tail-biting Viterbi (wrap-around, 48 steps each side), CRC.
- **Several PDUs:** M says more follow but not how many, so PDUs are read until one fails its CRC
  (the slot after the last). The search goes on from that slot's start, so a call answered right
  away is still heard. One PDU lost to a fade therefore ends the transmission for the receiver;
  the link layer's PDUs are mostly single.

`tests/modem/test_wale_rx` checks the decoder alone (clean, 8 hard errors, damaged), each waveform
through audio on AWGN, with a 40 Hz offset and on the poor channel, a Deep transmission of 3 PDUs
followed 0.3 s later by a Fast one of 2, and 20 s of noise followed by silence (nothing found).

**Simulation** (`wale_sim`: the transmitter at 48 kHz, down to 9600 Hz, `hf_channel.c`, noise in
3 kHz; 100 transmissions a point, two capture probe blocks, one PDU; "poor" is two paths 2 ms
apart fading at 1 Hz, "good" 0.5 ms at 0.1 Hz):

| | AWGN | good | poor |
|---|---|---|---|
| Deep, 50 % required at | −8 dB: **90 %** (−10 dB: 48 %) | −5 dB: **93 %** | −2 dB: **77 %** |
| Deep, 95 % required at | −6 dB: **100 %** | +2 dB: **100 %** | +4 dB: **95 %** (381 of 400) |
| Fast, 50 % required at | +1 dB: **100 %** | +5 dB: **100 %** | +5 dB: **95 %** |
| Fast, 95 % required at | +2 dB: **100 %** | +10 dB: **100 %** | +10 dB: **99 %** |

Fast's 25 % points (0, +3, +3 dB) came out at 99, 100 and 88 %. Offsets up to ±55 Hz cost nothing;
at 75 Hz (outside the bins) Deep drops to 80 % at −6 dB. Transmissions of 16 PDUs (20 s of Deep)
decode whole. In 300 s of noise: no detection.

**Recordings:**
- the sigidwiki Deep call and Fast confirm (§9) give the same PDUs as the analysis did, the probe
  6.0 s (150 blocks) before the preamble; their CRCs still fail, as found then;
- the on-air capture of phase 1 (§10): the Deep call decodes with its CRC good. The Fast one
  was sent before the scrambler fix and fails; a receiver with the old scrambler decodes it, CRC
  good.

**CPU:** listening (the detector) takes 1.9 s per minute of audio on a Pi 4 (`-Ofast`): 3 % of a
core. Decoding is light beside it: the Viterbi decoder takes 0.4 ms a PDU on a PC.

**Next (phase 3):** the 8 kHz input from `modem_audio` (a 5:6 resampler), the link layer of §3,
both engines listening at once.

## 12. Phase 3: the link layer

**PDUs** (`modem/wale_pdu.c`, Figures G-13 to G-16): LSU_Req, LSU_Conf, LSU_Term and LSU_Status
packed to and from their 12 octets (the CRC is the codec's). The protocol, type, V and M bits; the
6-bit field (traffic type, SNR, reason or status) and EC; caller, called; the two sub-channel
vectors. Ours are always EC 00 (3 kHz) with the vector of a 3 kHz channel (0x0180). Traffic types
(Table G-XII): 1 analog voice (SSB), and in the vendor range 51 Mercury data and 52 RADEv2 voice.

**Addresses:** `ale:wale_address_file` (default `/etc/hermes/wale-addresses`, an example in
`config/`), "NAME number" a line. The names are ALE addresses (1–15 of A-Z 0-9 @ ?), so the same
name calls a station in 2G and 4G; 0 and 0xFF00–0xFFFF (Fill_Req's) are refused, and so are
duplicates of either. A station whose `ale:self_address` isn't in its table has no 4G: it neither
calls nor answers, and says so at start. PDUs from numbers not in the table are shown as `#n`.

**The state machine** (`modem/wale_link.c`, one channel, no radio and no clock of its own; its
header gives the handshake in full):
- caller: LBT (400 ms; anything heard and the channel is busy), capture probe and LSU_Req, then
  `ale:wale_response_ms` (default 4 s) for the LSU_Conf; without it, LSU_Term(NO_RESPONSE) with the
  call's probe. Table G-II's 2 s is T_confirm plus a Deep LSU_Conf with 0.3 s to spare; the
  radios' key-up, the TX tail and the receiver's decoding take more.
- called: a probe stops its scan for up to 16 s (a probe for 16 channels at the 2G dwell, and a
  Deep request); an LSU_Req for it is answered T_confirm (t_tune + T_handshake) after the
  request, in the request's waveform. t_tune is `ale:wale_tune_ms`, default 300 ms: Table G-II's
  40 ms is a synthesiser's, and a radio keyed over CAT is still unkeying then (see the bench below); a request for another station, or a probe with nothing
  after it, sends it back to scanning. A repeated request (our confirm lost) is answered again.
- the capture probe lasts `ale:scan_dwell_ms` × (channels + 2), as G.5.5.4.1 gives it.
- soundings: a probe and LSU_Status (3 = normal, or a vendor status 32 for TWAS).
- the link ends with LSU_Term(NO_MORE_TRAFFIC) from either side, without a probe: its peer is on
  the channel. Both the Caller and Called fields are the link's, whoever sends it.

**In radiod** (`modem/ale_link.c`):
- **Audio:** `modem/wale_audio.c` resamples `modem_audio`'s 8 kHz to the receiver's 9600 Hz (6:5)
  and renders transmissions at 48 kHz down to 8 kHz, flat to 3 kHz and 83 dB down at 4 kHz. The
  peak is the sBitx's full-scale tone (0.87, as 2G), or PC-ALE's 0.30 on a Hamlib rig.
- **Both generations listen:** the WALE receiver is fed the same audio as PC-ALE's, always. While
  4G is busy (a probe heard, a call, a link, a sounding) PC-ALE is held: its scan stops and its
  words aren't taken. 4G waits while PC-ALE is in a call of its own. Our own transmissions, and
  anything heard before a retune, aren't fed to the link layer.
- **Calls:** `ale:generation` (`2g`, `4g`) says which our calls and soundings are; `ale.call`
  and `ale.sound` may say otherwise (`generation`). In scan mode an unanswered 4G call goes round
  `ale:channel_file`, one try a channel. Calls of both generations are answered, as `ale:auto_respond`
  and `ale:answer` say.
- **Hand-off:** the traffic type maps to it as AMD tokens do in 2G: Mercury data (51) → data,
  voice (1) → SSB, RADEv2 (52) → RADE, anything else → `ale:handoff`. The hand-off, its owner
  rules and its end on a quiet channel are 2G's (ALE-DESIGN §18, §20), shared code.
- **API:** `generation` in `ale` state and events, `calls_generation`; WALE's own states while 4G
  has the channel; a `wale_pdu` event for every 4G PDU heard. The web page `ale.html` has a 2G/4G
  choice for calls and soundings.

**Tests:** `test_wale_link` (18: the PDUs octet by octet, the table and its errors, Deep and Fast
links between two machines, a call refused, nobody there, a lost confirm, a busy channel, a
request for another station, a probe alone, soundings), `test_wale_audio` (7: the filters, and
each waveform and a whole call through 8 kHz), and `test_wale_rx`'s M-bit stop.

**Retunes and the end of our TX.** The audio still in radiod's ring when the radio retunes or
unkeys, and the next 100 ms, belong to the channel before: the receiver is told
(`wale_rx_retune`: what is under way is dropped, the search starts afresh), and the activity
detector that listening before transmitting uses doesn't read them.

**Bench** (2026-12-12; two sBitx and an IC-7100 over Hamlib, on dummy loads; all three scanning
7050/7060/7070 kHz at the 784 ms dwell; the sBitx at 20 %, the IC-7100 at 10 %):

| Calls | Linked | Time to link |
|---|---|---|
| sBitx → sBitx, Deep | 6/6 | 8.5 s |
| sBitx → sBitx, Fast | 6/6 | 5.5 s |
| sBitx → IC-7100, Deep | 6/6 from the sBitx it hears at +12 dB; 2/2 from the other (−7 dB), one on its second channel | 8.3–9.0 s; 25 s |
| IC-7100 → sBitx, Deep | 4/4 | 8.7–9.0 s |
| IC-7100 → sBitx, Fast | 0/4: that sBitx hears it at −7 dB, below Fast's range (Table G-IV: +1 dB) | |

- A UUCP call over Mercury on a 4G link, in each waveform: Fast 2704 bytes (217 s), Deep 2027 bytes
  (114 s); each link ended with LSU_Term once the call was over, and both stations went back to
  scanning.
- 10 minutes of all three scanning with no calls: no 4G event on any (one false probe was seen
  before the retune fix, held its station's channel for 9 s).
- Forward power at most 8.6 W on the sBitx (Mercury's data), 11.8 W on the IC-7100, SWR 1.0.
- Found and fixed on the bench: a scanning station missed most visits to a channel carrying a
  probe (the receiver's first report straddled the retune and was dropped, and its 0.5 s hold kept
  back the rest); retries were refused as "channel busy" by the transients after our own TX and the
  retune; the IC-7100 missed every confirm sent 140 ms after its request (hence `wale_tune_ms`).


## 13. Robustness next to Mercury's modes

WALE and Mercury's most robust modes were put through the same simulated channels at the same SNRs,
so their curves can be read side by side.

**Harness.** `utils/hf_chan.c` puts an 8 kHz recording through one of `utils/hf_channel.c`'s channels
(the definitions `wale_sim` uses: MIL-STD-188-110D Appendix E, fading bandwidth = 2σ of a Gaussian
Doppler spectrum, as ITU-R F.1487) with white noise at an SNR in 3 kHz: the signal's mean power, measured
on the bare transmission, over the noise power in 3 kHz. `utils/chan_sweep.sh` runs one transmission
through it at each SNR, seed 1 to 100, and counts what the receiver prints 1 for; each receiver decodes
the whole file, acquisition included, and checks the exact payload (`wale_tool rx` for WALE). Every
transmission was a bare burst, without capture probe or silence. Channels: AWGN; "good" (2 paths,
0.5 ms, 0.1 Hz); "poor" (CCIR Poor, 2 ms, 1 Hz); and 2 paths, 5 ms, 5 Hz (MIL-STD-188-110D Table XVI,
outside WALE's Tables G-III and G-IV).

**Results** (100 trials a point; SNR in dB, in 3 kHz, for 50 % / 95 % delivery, interpolated between
points; "n/r": not reached, the best delivery in brackets). Payload bits exclude the CRC-16 every frame
carries; air time is the whole burst, preamble included.

| Mode | Payload bits | Air time (s) | AWGN | Good | Poor | 5 ms, 5 Hz |
|---|---|---|---|---|---|---|
| Deep WALE | 80 | 1.53 | −9.7 / −8.1 | −8.6 / −2.0 | −7.2 / 0.0 | −4.3 / −0.6 |
| Fast WALE | 80 | 0.25 | −1.9 / −0.3 | −0.7 / +5.4 | +0.2 / +7.6 | n/r (52 %) |
| Mercury MFSK (1 kHz) | 784 | 13.12 | −11.8 / −10.4 | −9.5 / −3.2 | −8.9 / −5.8 | below −8 / −5.0 |
| Mercury MFSK500 | 784 | 26.24 | −15.4 / −14.2 | −12.7 / −8.2 | −12.5 / −10.0 | below −12 / −9.6 |
| Mercury MFSK2K | 784 | 6.56 | −9.5 / −8.7 | −6.7 / −1.7 | −6.4 / −3.5 | −6.0 / −4.1 |
| Mercury DATAC16 | 112 | 3.74 | −12.2 / −10.0 | −10.4 / 0.0 | −7.8 / n/r (94 %) | −1.3 / n/r (65 %) |
| Mercury PSKC | 112 | 1.44 | −8.9 / −7.8 | −8.1 / −1.5 | −7.2 / −2.6 | −5.1 / −3.0 |

The WALE rows are from the receiver after the fixes below and §14's header decision. Before the fixes, Deep WALE stayed at 92–94 % from
+2 to +15 dB on the poor channel (−6.4 dB at 50 %), and neither waveform got through the 5 Hz channel
(Deep 17 %, Fast 36 % at best).

**What lost those transmissions** (Deep at +15 dB on the poor channel, each miss traced Walsh group
by Walsh group against the transmitted words):

- *The window of taps was one-sided.* The receiver times itself on the strongest path in the
  preamble, which on a two-path channel is often the later one; the RAKE looked only 2 symbols before
  it (Fast's estimate 4), and the earlier path, 4.8 symbols before, was left outside. When the timed
  path faded and the earlier one took over, it was pure interference, and wrong words won with more
  energy than the right one. Now both look 8 symbols each way (`RAKE_PRE`, `K_PRE`).
- *Deep's taps were followed coherently from past decisions.* A fade that left their phases wrong
  made every decision after it wrong, for the rest of the PDU. Each tap's Walsh correlations are now
  combined without their phase, weighted by the tap's power against the noise; the taps are still
  updated from the decisions, but only their power is used. This is also what makes 5 Hz fading
  workable.
- *An early detection on part of the preamble used up the transmission.* A detection a few Walsh
  symbols early can pass the gate at about −12 dB; its PDU failed its CRC, and the search went on
  after the whole slot, past the real preamble. After a failed first PDU the search now goes on from
  just after the detection.
- The SNR, the noise and the gate on them still count the taps from 2 symbols before the timed path
  only (`SNR_PRE`): with all 8, the earliest taps catch the preamble's sidelobes off the data at a
  transmission's end, and about 10 % of transmissions left a junk event behind them.

On AWGN and the good channel these fixes changed nothing (within 2 % at every point); §14's header
decision then moved Deep 0.3–0.7 dB at 50 % and 0.9–2.0 dB at 95 %, on every channel. In 10 minutes of noise
alone, neither receiver reported anything.

**Per delivered bit** (AWGN, at 50 %: the SNR plus 10·log10(3000 Hz × air time / payload bits), an
Eb/N0 that counts the preamble's energy): Deep WALE 7.9 dB, Fast WALE 7.7, Mercury MFSK 5.2, MFSK500
4.6, MFSK2K 4.5, DATAC16 7.8, PSKC 7.0.

What it shows:

- **Per transmission, WALE is the quick one.** Deep WALE gets 80 bits through at −9.7 dB AWGN in 1.5 s;
  Mercury's MFSK floor needs 2.1 dB less but sends 13 s, and its shortest robust control frames
  (PSKC 1.4 s, DATAC16 3.7 s) sit 0.8 dB worse and 2.5 dB better than Deep WALE. A link-setup PDU is
  short, so WALE's short frame is what it is for.
- **Per bit, Mercury's MFSK modes are about 3 dB more efficient** than either WALE waveform, which
  is what long frames with a strong code buy; WALE's preamble is a large part of each transmission.
- **On fading, Deep WALE holds up**: −8.6 dB (good) and −7.2 dB (poor) at 50 %, 0.9 and 1.7 dB behind
  the floor MFSK's in a ninth of its air time, and 95 % from −2.0 and 0.0 dB.
- **On the 5 ms / 5 Hz channel Deep WALE gets through** (−4.3 dB at 50 %, 95 % from −0.6 dB), which
  the standard doesn't ask of it: better than DATAC16, 0.8 dB behind PSKC at 50 % and 2.4 dB at 95 %. Fast WALE doesn't
  (52 % at best): its equaliser follows the channel from K block to K block, 53 ms apart.
- **Fast WALE fits where Mercury's data modes will run anyway**: it delivers 95 % at about 0 dB AWGN
  and +6 dB good, about what Mercury's faster data modes need anyway (DATAC3: 90 % at +0.2 dB AWGN,
  measured on Mercury's own channel model), in a sixth of Deep's air time.

The same comparison over the air: §14.

## 14. Over the air

**Setup.** Two sBitx stations and an IC-7100, all on dummy loads, on 7050 kHz LSB; the sBitx at 20 %
power, with their receive passband at 0–3500 Hz. One file carried every mode of §13, each burst
scaled to the same peak (0.7 of full scale, as a transmitter's peak limit would leave them), in 20
interleaved cycles (the MFSK floor and MFSK500 in every second one) with 1 s gaps: 785 s. One sBitx
played it through its audio loopback while the other sBitx (its receive audio) and the IC-7100 (its
loopback) recorded; then the other sBitx sent it. The tools are in `utils/`: `ota_mk_tx.py` builds
the file, `ota_cut_rx.py` finds each burst in a recording, cuts it out and measures the link's SNR
against the noise in the gaps, and `ota_sweep.sh` adds white noise to each received burst with
`hf_chan` at stepped SNRs (the power measured on that burst) and runs the mode's receiver on it.

**The links** (SNR in 3 kHz as received; at the same peak the MFSK bursts arrive about 3 dB above the
PSK ones, their crest factor being lower):

| Link | Real SNR | Carrier offset |
|---|---|---|
| sBitx A → IC-7100 | 32–37 dB (WALE's decoder measures 12–14 dB: the radio chain's own distortion) | −15 Hz |
| sBitx A → sBitx B | 4–8 dB | +3 Hz |
| sBitx B → IC-7100 | 7–11 dB | |
| sBitx B → sBitx A | 0–4 dB | |

As received, every burst of every mode decoded on all four links (20 of 20, and 10 of 10 for the
MFSK floor and MFSK500). None of the links was near a threshold: the dummy loads leak too much.

**Thresholds** on the sBitx A → IC-7100 recordings with noise added (5 seeds a burst: 100 trials a
point, 50 for the MFSK floor and MFSK500), AWGN, 50 % / 95 %:

| Mode | Over the air | Simulation (§13) | Eb/N0 at 50 %, over the air |
|---|---|---|---|
| Deep WALE | −9.3 / −7.6 | −9.7 / −8.1 | 8.3 dB |
| Fast WALE | −1.0 / +0.9 | −1.9 / −0.3 | 8.7 dB |
| Mercury MFSK (1 kHz) | −11.5 / −9.5 | −11.8 / −10.4 | 5.5 dB |
| Mercury MFSK500 | −14.7 / −13.1 | −15.4 / −14.2 | 5.3 dB |
| Mercury MFSK2K | −9.3 / −7.8 | −9.5 / −8.7 | 4.7 dB |
| Mercury DATAC16 | −11.9 / −9.6 | −12.2 / −10.0 | 8.1 dB |
| Mercury PSKC | −8.5 / −7.3 | −8.9 / −7.8 | 7.4 dB |

- **The real radios cost every mode a little**: 0.2–0.9 dB at 50 % and 0.4–1.2 dB at 95 %, Fast WALE
  the most. Per bit, Mercury's MFSK modes stay about 3 dB ahead of both WALE waveforms, as in
  simulation.
- **The bench found a receiver fault simulation had not.** On these recordings Deep WALE stayed at
  97 % from −7 dB up. The 4 exceptional di-bits were decided one at a time: a value no preamble
  carries (M = 3) dropped the transmission, and the waveform di-bit read as Fast lost it. They are now
  decided together, among the values a preamble can carry, and Deep against Fast also weighs Deep's 9
  fixed di-bits before the shared part, a Walsh symbol at a time without their phase, added to the
  di-bits' evidence as log-likelihood ratios with the signal and noise powers measured on the shared
  part. (Taking those 9 coherently, with the phase fitted on the shared part, lost transmissions on
  the 5 Hz channel: the phase doesn't reach back 120 ms through fading.) With it Deep WALE delivers
  100 % from −7 dB on the bench, and in simulation it gained on every channel (§13); 10 minutes of
  noise alone still gave no detection.

Not done yet: the same over real antennas, where the links come near the thresholds.


## 15. Live calls with the new receiver

**Bench** (2026-12-13; the same two sBitx and IC-7100 on dummy loads, all three scanning
7050/7060/7070 kHz at the 784 ms dwell; the sBitx at 20 %, the IC-7100 at 10 %; calls for no traffic,
the link ended 2 s after it came up):

| Calls | Deep | Fast |
|---|---|---|
| sBitx A ↔ sBitx B | 12/12 first try, 8.4–8.9 s | 10/10 first try, 5.8–6.1 s |
| sBitx A ↔ IC-7100 | 7/7 first try, 8.6–9.4 s | 6/6 first try, 5.8–6.5 s |
| sBitx B → IC-7100 | 3/3 first try, 8.5–8.8 s | 0/2: the confirm back is below Fast's range (as §12) |
| IC-7100 → sBitx B | before the fix below 8/8, 4 of them on a later channel (25 s); with it 10/10 first try, 8.7–8.9 s | |

- **Found on the bench: a confirm that began before the caller was back on receive was dropped.**
  The IC-7100, keyed over CAT, stays keyed 70–350 ms after its request's audio ends; when it stayed
  past about 190 ms, the called station's confirm (sent T_confirm after the request) began before the
  caller's receiver was back. The receiver found and decoded it (the detector needs only the
  preamble's shared part after the retune), but the link layer dropped any PDU whose preamble began
  before the retune: of the 11 tries sBitx B answered, 3 were lost so, all with the IC-7100 keyed
  274–345 ms past its audio (none at 178 ms or less). In a recording of the IC-7100's receive audio, the failed confirm's preamble
  began 69 ms after the radio was back (241–341 ms in the ones heard), and decoded offline. Now the
  link layer takes such a PDU, and the receiver leaves the symbols before the retune out of the
  header's evidence and the channel's estimate (a T/R transient there spoiled the taps). With the
  called station answering 200 ms early (`ale:wale_tune_ms` = 100), the IC-7100's calls still linked
  5 of 6 first try; in phase 3 it missed every confirm sent 140 ms after its request.
- **Open:** sBitx B, which hears the IC-7100 at −5 dB, missed a whole capture probe and request on 3
  of 24 first tries, with and without the fix (no probe reported on its visits to the channel). The other links,
  6 dB and more above it, missed none. It may be the probe detector's margin at −5 dB in one dwell;
  the retry on the next channel linked each time.
- Forward power at most 6.7 W on the sBitx, 10.2 W on the IC-7100 (one 19.2 W reading as it keyed
  up), SWR 1.0 throughout.

## 16. The ALE API, 2G and 4G alike

The operator's calls work in both generations: `ale.call` with AMD text, `ale.accept`, `ale.reject`,
`ale.terminate` and `ale.sound`, and the events report a 4G call as a 2G one.

**AMD in a 4G call** (G.5.6): the LSU_Req's M bit is set and a text message follows it in the same
transmission: Text_Msg PDUs of 8 characters, each 7-bit ASCII with odd parity, with a countdown of
the PDUs still to come, SOM and EOM, and the last one's padding. The hand-off tokens (`^D`, `^V:…`)
are left out, as the traffic type says them; the rest goes. 2G's longest AMD (90 characters) is 12
PDUs, so a call is at most 13 (the transmitter's limit is 16): in Deep WALE 1.28 s a PDU, in Fast
0.11 s.

- **The station called reads the whole transmission before it answers:** T_confirm counts from its
  last PDU, not from the LSU_Req, or the confirm would go out while the caller still transmits.
  Its scan is held meanwhile (CAPTURED).
- **A message PDU lost to its CRC:** the receiver reads on while the last good PDU's countdown says
  more come (before, it stopped at the first failure), and its 8 characters are reported as `~`
  (G.5.6.3's "distinctive error indication"; `~` is not in ALE's character set). The last one lost:
  the countdown before it said it was coming, so the call is answered once its slot has gone by.
  The first one lost leaves the count unknown, and the receiver stops there: the call is answered
  once nothing more has been heard for a PDU's air time and 0.5 s, which is early for a message of
  more than two PDUs (the caller is still sending, misses the confirm, and tries again).
- **Reported as 2G's:** the `call` event's text is the AMD, and an `amd` event carries it too. Any
  station's message heard is reported, a call's or one sent stand-alone after a Msg_Hdr (G.5.6.2):
  as an `amd` event when it is for this station (or its recipient is unknown); one for another
  station as a `wale_pdu` event naming it ("a text message to B0AH: ...", cut to the event's 90
  characters); a binary message as a `wale_pdu` event with its length.

**Answering by hand:** without `ale:auto_respond`, and from a caller not in `ale:answer`, a 4G call
rings (state RINGING) until `ale.accept` or `ale.reject`, as a 2G call waits for them. A 4G caller
waits only `ale:wale_response_ms` + `ale:wale_tune_ms` after its transmission for the confirm, so
the call rings for that, less the confirm's own air time and 300 ms for key-up and decoding: with
the defaults about 2.5 s in Deep WALE, 3.7 s in Fast (or `ale:accept_timeout_s`, if sooner). That
suits a program answering through the API more than a person; a network that answers by hand can
give its callers a longer `ale:wale_response_ms`. `ale.reject` sends LSU_Term with a vendor reason,
32 (REFUSED, Table G-XIV's 1xxxxx), in place of the confirm: the caller ends the call and does not
try the next channel, as after 2G's TWAS. A call not answered in time is dropped without a reply,
as 2G's.

**Tests:** `test_wale_link` (28: the message PDUs, parity and padding; calls with AMD in each
waveform, the confirm after the whole transmission; a message PDU lost, and the last one; 2G's
longest AMD; ringing calls accepted at the end of the window in each waveform, refused, and not
answered; a stand-alone message), `test_wale_rx` (21: a spoiled message PDU stepped over, in each
waveform), `test_ale_handoff` (the tokens left out). Not yet on the air.

## 17. Phase 5: link quality and the channel noise floor (in progress)

ITU-R's tutorial on adaptive HF (Handbook HDB-64, 2022) puts link quality analysis at the
centre of an adaptive system: a memory of how well each station was heard on each channel, kept
up to date by soundings and by every call, and used to call on the best channel first. It also has
each station measure its own channels' noise and interference, so the ones a station can't use are
tried last. 141D asks for the same: the Other Station Table (G.4.2.3) holds link quality measured
whenever a PDU is received (G.4.1.5), soundings feed it (G.5.5.10.1), a two-way LQA exchange
refreshes it on command (G.5.5.10.2), and the Automatic Channel Selection picks calling channels
from it (G.5.4.1). Recommendation ITU-R F.1778 adds that an adaptive system should use as few
channels as it can.

**What we have.**
- **2G:** PC-ALE keeps link quality per station and channel (`LQADatabase`: SNR, BER, SINAD and a
  noise floor, time-weighted, newest heaviest), saves it in `ale:lqa_file`, and orders a 2G call's
  channels best first (`ALEController::initiate_call`). `ale:auto_sounding` sounds the channels
  whose entries are stale.
- **4G:** the receiver measures every PDU's SNR in 3 kHz (`wale_rx`), and the confirm carries the
  SNR of the request (`wale_snr_field`). The daemon now records receive SNR for
  decoded message headers, requests, confirms and soundings with a known sender in PC-ALE's
  station database. A decoded PDU counts as one successful word. Termination alone
  cannot identify the sender. The 4G caller freezes its order through retries.
  Listen mode stays on the dial.
  The current call and its history expose the waveform, outgoing attempt number
  and both setup SNRs when available under `call.wale`. The peer's measurement
  comes from a matching confirm. It stays separate from the local receive history.
  The read-only WebSocket command `ale.rank` previews the same selection routine.
  The preview reserves nothing. Measurements or the scanning dial can change before a call.
- **Noise and occupancy** are local to the station. The scanner records them
  separately from a peer's SNR and exposes both via `ale.rank`.

### 17.1 One link quality store for both generations

Both generations key measurements by ALE address and frequency. WALE resolves the
16-bit number through `ale:wale_address_file`. PC-ALE keeps its ordinary local
measurements and 2G selector. The ALE worker keeps an additional 4G history for up
to 10,000 station/frequency pairs. Each new sample gets half the weight in its
direction. The first sample after expiry starts a fresh average.

The local SNR, the peer SNR from a matching confirm (G.5.5.2) and the last
unanswered attempt each have their own UTC timestamp. Each expires after
`ale:lqa_max_age_h` (1–720 hours, default 24). A matching confirm or
later reception from the same peer on the same frequency clears the
unanswered flag. A cancellation, busy channel or refusal to key does not set it.

On link engine shutdown, radiod writes the counted PC-ALE v1 database and an
optional length-tagged `WALE-LQA1` trailer to a temporary file, then renames
it to `ale:lqa_file`. PC-ALE readers stop after the counted entries. Older
writers discard the extension on their next save. A legacy file starts with
no directional WALE history. Extending 2G reports with reverse SNR is future work.

### 17.2 Calling on the best channel first

The score is the lower of the two recent SNRs, or the only measured direction.
The waveform threshold is −5 dB for Deep and +5 dB for Fast (Tables G-III and
G-IV). The caller and `ale.rank` use the following order.

1. **Good** channels meet the threshold, highest score first.
2. **Unknown** channels have no recent WALE SNR. Recent PC-ALE composite
   scores break ties here only. A composite score is never displayed as dB.
3. **Weak** channels fall below the threshold, highest score first.
4. **Noisy** channels exceed the local margin below. A strong older SNR
   cannot move them ahead of quieter channels.
5. **Unanswered** channels come last. They retain their SNR order, with
   measured paths ahead of those without a recent WALE measurement.

Ties keep the scan list order starting at the current channel. With no
history, the station still tries every channel. With `wale_waveform = auto`
the ranking uses the Deep threshold. Each good channel with fresh measurements
of at least +10 dB in both directions gets Fast. All others get Deep.
The caller freezes both order and waveform choices before listening for a
clear channel. The top-level `ale.rank` waveform is the policy and each row
contains the waveform the station would actually use.

### 17.3 The noise floor of each channel

The ALE worker tracks the last 16 receive dwells per scan entry in memory.
The measurement starts after the receiver settles. Each retune ends the
previous measurement. The meter uses a different epoch for each dwell so a
CAT response arriving after a frequency change cannot update the new channel.
A call, a transmission or an interrupted scan can invalidate a dwell.

- **sBitx** supplies the last filtered SSB audio block before noise reduction
  and AGC. RMS is relative to full scale (dBFS), accounting for the half
  amplitude of the selected sideband. A full-scale sine gives −3.01 dBFS.
- **Hamlib** supplies the last successful RX S-meter reading in the dwell
  (`RIG_LEVEL_STRENGTH`, dB relative to S9). This uses the existing CAT poll.
  There is no extra rig access in the scanner. A missing reading stays unknown.

The floor is the median of the available dwell levels with no ALE decode.
This includes persistent interference. Activity detected by energy, a 2G word
or a WALE detection counts towards occupancy. Occupancy is the percentage
of observed dwells with activity, rounded to the nearest percent. It can be
available even without a meter. The time limit applies to each observation
independently. `ale:noise_max_age_min` defaults to 30 minutes (1–1440).

WALE compares each floor with the median of the measured channels on this
receiver. A channel more than `ale:noise_margin_db` (default 10 dB, 0–120)
above that median is tried late. Missing floors have no influence. No
channel is removed. Occupancy is informational. Listen mode stays on the dial.
The scanner discards this history when ALE relinquishes the radio.

### 17.4 Keeping it current, and seeing it

- **Soundings:** a 4G sounding (LSU_Status) received is recorded like any PDU (G.5.5.10.1), and
  `ale:auto_sounding` covers 4G channels as well as 2G ones.
- **Two-way LQA exchange (G.5.5.10.2)** uses LSU_Req with traffic type 62.
  The responder listens before replying and reports the measured request SNR
  in LSU_Conf. The caller measures the confirm, records both directions and
  sends LSU_Term (NO_MORE_TRAFFIC) after the configured turnaround
  (`wale_tune_ms` plus 100 ms). The responder has only its local measurement.
  A lost termination releases the responder on timeout. When a caller misses
  the confirmation it prefixes NO_RESPONSE with a capture probe. The responder
  allows one capture window from the first such probe heard before timeout.
  Subsequent probes cannot prolong that wait. No service takes over.
  Operators can request a sweep using `ale.lqa_exchange` or
  `POST /api/v2/ale/lqa-exchange`. One call ID covers all selected channels.
  During the sweep the link state and SNR describe the current attempt.
  In a completed record, `linked_at` is the latest successful contact
  anywhere in the sweep. Frequency, SNR and reason describe the last
  attempt, which may have failed.
  The live demo sends an explicit list. Omitting it selects the full plan.
  Cancelling stops further attempts. A refusal to key the final packet
  also stops the sweep, even after an unanswered request.
- **Planned REST report** (`GET /ale/lqa`) for each station and channel, the SNR each way, the score, when it was last
  measured and the number of measurements; and for each channel its noise floor, its occupancy and
  their time. Dedicated measurement events and automatic re-linking on a
  fading link remain future work.

### 17.5 Done when

The two-station audio tests in `test_wale_audio` exercise Fast and Deep
with both sBitx and Hamlib transmit tails. They stream 8 kHz samples between
independent receivers and link controllers. See §17.6 for the first bench results.

- **Unit tests:** measurements in, the order out: the three groups, the worse direction ruling,
  aged entries and floors ignored, a high-noise channel moved down but kept, the list never
  emptied, a failure with no SNR moving a channel down.
- **Simulation** (`wale_sim` with `utils/hf_channel.c`): three channels, one of them good, one poor
  and one with high noise. After a few soundings, a 4G call reaches the good channel on its first
  try.
- **On the air:** two stations with two channels in different bands. After an LQA exchange, calls
  go first to the channel that worked, and `GET /ale/lqa` matches what the two stations heard.

**Sources added:** ITU-R Handbook *A tutorial on frequency adaptive communication systems in the
HF bands* (HDB-64, 2022), §1.2.1 and §2.1.2; Recommendations ITU-R F.1110 and F.1778; 141D
G.4.1.5, G.4.2.1, G.4.2.3, G.5.4.1, G.5.5.2 and G.5.5.10.

### 17.6 Two-way LQA bench, 27 December 2026 UTC

The IC-7100 (10% power setting) and sBitx (5%) ran the code in `6dd68a6`
on dummy loads at 6.978 MHz. Each operator request selected one frequency.
Auto chose Deep for all six attempts. The sBitx used D-Star as its configured
voice codec and RADE as the default ALE voice mode. It refused explicit and
default RADE calls in both generations before keying, while allowing LQA.

| Caller | Scan, LSB | Listen, USB | Requests decoded by peer |
| --- | ---: | ---: | ---: |
| IC-7100 | 0/1 complete | 1/2 complete | 1/3 |
| sBitx | 0/1 complete | 0/2 complete | 3/3 |

At 00:37:24 the IC-7100 initiated the successful exchange. It measured
−0.4 dB on the confirm. The sBitx reported −6 dB for the request and decoded
NO_MORE_TRAFFIC. In the other direction the IC-7100 confirmed all three
requests, but the sBitx decoded none of the confirms. In both USB failures
the IC-7100 logged its termination timeout about 0.6 seconds before decoding
the caller's NO_RESPONSE with its capture probe.

This small sample demonstrates the exchange and exposes a weak return path.
It cannot separate scan timing from sideband effects, establish a success
rate for field use or validate Fast selection on hardware. Repeat with
controlled coupling, holding sideband constant across modes, and check
the responder's timeout against the duration of a probed termination.

### 17.7 Recorded LQA exchanges, 27 December 2026, 01:03–01:06 UTC

The same radios on dummy loads ran `461d150` with temporary 8 kHz PCM
recording at the WALE input and output. Both used 6.978 MHz USB throughout,
with the same 10% and 5% settings. Auto chose Deep every time. Each mode
had two calls per direction, alternating callers. None of the eight
exchanges completed.

| Receiver | Requests decoded | Confirms decoded | NO_RESPONSE decoded live |
| --- | ---: | ---: | ---: |
| IC-7100 | 4/4 | none sent by peer | 2/4, both after timeout |
| sBitx | 0/4 | 0/4 | 0/4 |

**Receiver observations.** Replaying individual transmissions and comparing
the decoded bytes with the transmit references recovered 8/8 packets at the
IC-7100 and 0/12 at the sBitx. One sBitx preamble measured −7.2 dB and
the packet failed its CRC. Correcting the carrier offset, the estimated
435 ppm relative sample clock error, or both recovered no additional packets.
In a separate white-noise check at −6 dB, all 50 Deep packets decoded for
each of the two opposite combinations of 19 Hz and 435 ppm offsets.

Fitting the known transmitted waveform to the recorded preamble and payload
gave a median signal-to-residual ratio near −13 dB at the sBitx and +1 dB at
the IC-7100. The estimate used a complex filter fitted on alternating 64 ms
blocks and evaluated on the other blocks, with clock and carrier correction.
These are approximate audio measurements. They include channel distortion
and cannot establish absolute RF sensitivity. The imbalance appears in
both modes. Quantifying the cause requires a controlled, attenuated path
and a measured noise floor at each receiver.

**Termination timing.** In all four sBitx calls the IC-7100 heard the
probe preceding NO_RESPONSE. The original link layer timed out during
that transmission. In listen mode it logged the packet separately, while
in scan mode it missed it. Replaying the IC-7100 audio through the decoder
and feeding its events and recorded transmit end times to both link versions
reproduced four timeouts on `461d150`. With `30f6a3c` all four ended with
“the peer heard no response”. The change corrects the reason for the
failure. The underlying exchange still failed. The patched daemon has
only been tested offline in this comparison.

### 17.8 Locating the receive loss, 27 December 2026, 01:22–01:25 UTC

The two radios ran `01ecc62` with temporary recording taps on the local
dummy loads. The IC-7100 stayed at 10% and the sBitx at 5%. Each test used
Deep WALE with one explicit scan channel. We checked the dial and sideband
at both ends before each exchange. The sequence was 7.050 LSB, 7.050 USB,
6.978 USB, 6.978 LSB and then 7.050 LSB again.

| MHz | Sideband | Completed / keyed calls | IC-7100 packets decoded by sBitx | Idle noise, dBFS | Received signal, dBFS |
| --- | --- | ---: | ---: | ---: | ---: |
| 7.050 | LSB | 4/4 | 6/6 | −98.8 | −103.2 |
| 7.050 | USB | 2/2 | 3/3 | −98.1 | −101.3 |
| 6.978 | USB | 0/1 | 0/2 | −90.8 | −102.2 |
| 6.978 | LSB | 0/2 | 0/3 | −96.4 | −103.9 |

Two additional sBitx attempts on 6.978 USB stopped before keying because
the channel was busy. On 6.978 LSB at 01:24:49 UTC the IC-7100 heard the
probed NO_RESPONSE and reported the correct end reason. This verifies
the timeout change on hardware.

Levels are medians relative to the sBitx ADC, measured over 300–3300 Hz
on the selected side of its 24 kHz IF. Idle estimates use 320 ms windows
with neither radio keyed and Hann-windowed spectra. The signal estimate
uses the recorded transmit reference and the fit in §17.7. Comparing the
two frequencies on each sideband, the received signal changed by less
than 1 dB. Idle noise rose by 7.3 dB on USB and 2.4 dB on LSB. On 6.978
USB the 10th and 90th percentiles were −94.5 and −86.4 dBFS.

An independent quadrature demodulator on the 96 kHz ADC recording and
radiod's 8 kHz output gave the same decode result for all 14 IC-7100
packets. Their signal-to-residual estimates differed by at most 0.21 dB.
The excess noise is present before radiod's audio processing. Its physical
source remains unknown.

**Noise replay.** One identical Deep confirmation, at −103 dBFS with a
19 Hz shift and 435 ppm time stretch, decoded in 12/12 idle segments on
7.050 LSB, 3/3 on 7.050 USB, 3/4 on 6.978 LSB and 0/9 on 6.978 USB.
Raising only the synthetic signal by 6 dB recovered 8/9 on 6.978 USB.
These are short, non-overlapping samples of the bench conditions.
Keep the recorded 7.050 MHz audio as the offline reference and the
6.978 MHz audio as the noise stress case.

**Receiver experiment, offline only.** Scaling the input by the reciprocal
of its trailing 5 ms RMS before resampling recovered 13/14 packets instead
of 9/14 on continuous sBitx replay. Both paths scored 0/12 in §17.7.
The IC-7100 replays stayed at 11/11 and 8/8. In paired white-noise trials
with alternating ±19 Hz and ±435 ppm offsets the same change reduced
Deep at −10 dB from 21/50 to 14/50, left Deep at −8 dB at 49/50 and
reduced Fast at 0 dB from 50/50 to 49/50. We kept the original input levels.

### 17.9 Deep receiver retry, 27 December 2026

The receiver keeps the first result whenever its CRC passes. If the
first Deep PDU fails and a 64-symbol group has at least twice the mean
group energy, it runs Viterbi once more. Each above-average group gets
its four soft bits scaled by mean energy divided by group energy. This
reduces the influence of a short loud burst without boosting fades or
changing the RAKE, scrambler or Fast path. The retry must pass CRC and
parse as a known LSU with M clear. A call carrying AMD (M set) receives
no second decode. The 6.978 LSB confirmation had a
damaged preamble M bit. The protected LSU M bit correctly ended it.

We replayed both continuous bench captures on the sBitx Pi against
`faba9b6`, feeding 80 samples at a time at 8 kHz. All 28 baseline packets
kept their sample positions and bytes. The three additions matched the
opposite station's transmit recordings byte for byte.

| Receive recording | Baseline | With retry |
| --- | ---: | ---: |
| §17.8 sBitx 7.050 MHz | 9/9 | 9/9 |
| §17.8 sBitx 6.978 MHz USB | 0/2 | 1/2 |
| §17.8 sBitx 6.978 MHz LSB | 0/3 | 2/3 |
| §17.7 sBitx | 0/12 | 0/12 |
| Both IC-7100 recordings | 19/19 | 19/19 |

Two §17.8 packets produced no PDU to retry. The recordings measure
packet recovery only. A successful two-way call still needs a live test.

With GCC `-Ofast` on the Pi, four retries took 0.79–0.81 ms each in
thread CPU time. Reusing the 80 carrier-corrected samples shared by the
17 taps of each Deep group also reduces work on successful packets.
The largest observed CPU time for one resample/feed call on §17.8 sBitx
fell from 38.30 to 6.24 ms. On §17.7 it fell from 38.85 to 32.40 ms.
A failed packet can still trigger a long search within one feed call.
Live scheduling and buffering can change those times.

In 100 paired single-LSU trials per condition with alternating ±19 Hz
offset, adding a 167 ms noise burst at −21 dB SNR to the data raised
correct decodes from 0 to 87 at −4 dB background SNR and from 0 to 79
at −6 dB. With steady white noise, both versions decoded 100 at −8 dB
and 55 at −10 dB. Each version also rejected all 100 transmissions with
deliberately bad CRCs and all 100 with the data replaced by silence and
a noise burst. Both read the same two of 100 reserved-protocol packets.
No incorrect payloads were observed in these trials. The extra CRC trial
still carries some false-accept risk. The burst and damaged header
regression cases are in `tests/modem/test_wale_rx.c`.

### 17.10 Live Deep LQA on the local dummy loads, 27 December 2026, 22:33–22:36 UTC

We ran `d2dfea4` on temporary builds with 8 kHz recording taps, an
additional 7 W sBitx cutoff and a single scan channel at 6.978 MHz.
Both radios returned to stock after the test. The IC-7100 at 10% peaked
at 8.9 W and the sBitx at 5% at 0.5 W on the sampled meters. The highest
observed SWR was 1:1 on both.

| Caller | Sideband | Completed / keyed | Result at the other station |
| --- | --- | ---: | --- |
| IC-7100 | LSB | 0/1 | sBitx missed the request |
| sBitx | LSB | 0/1 | IC-7100 answered, sBitx missed the confirmation |
| IC-7100 | USB | 0/1 | sBitx missed the request |
| sBitx | USB | 1/2 | IC-7100 answered both, sBitx missed the second confirmation |

On the completed call the sBitx measured −4.3 dB and the IC-7100
reported +1 dB. The IC-7100 decoded all six sBitx packets. The sBitx
logged two of seven packets live and no failed data CRCs. The matched
audio signal-to-residual estimates for the two USB confirmations were
−5.3 dB and −10.2 dB respectively. The sBitx logged one TX underrun per
transmission, including the successful call.

Continuous replay of the same audio with both `faba9b6` and `d2dfea4`
gave six of six at the IC-7100 and three of seven at the sBitx. All
decoded bytes matched the transmit files. Replay recovered one additional
LSB termination that the live scanner missed. This sample demonstrates
a two-way exchange but provides no evidence of a gain from the retry.

**One-channel scanning.** The sBitx heard no capture probe ahead of
the missed LSB termination. PC-ALE calls the tuning callback every dwell
even with one channel. Resetting the receiver each time interrupts a
1.52 s Deep packet. To isolate this, we replayed the first 44 seconds of
the recording for receiver history, then the next 11 seconds with
784 ms dwells and 100 ms settling. All 16 starting offsets spaced 49 ms
apart missed the termination with periodic resets. Continuous reception
recovered it byte for byte. The original timing of the scanner was not
recorded, so this reproduces a failure mechanism without establishing the
exact live sequence.

The worker now starts a new survey interval without retuning an already
settled, unchanged one-channel scan. Entry to scan, a different dial or
sideband, and returning from transmission still require settling. This
change was tested offline after the live run.

## 18. Upstream review, 26 December 2026

The daemon pins [Rhizomatica/PC-ALE at 0d66d44d](https://github.com/Rhizomatica/PC-ALE/commit/0d66d44dad76ef913e1fabffc404da0af393771a).
Its history includes [upstream main at 8061faf3](https://github.com/Alex-Pennington/PC-ALE/commit/8061faf3)
and the [damaged address fix](https://github.com/Rhizomatica/PC-ALE/pull/5).
[Upstream PR 6](https://github.com/Alex-Pennington/PC-ALE/pull/6) carries the
on-air fixes back upstream. There is no missing upstream main commit to import.

The [PC-ALE 2 feature audit](https://github.com/Alex-Pennington/pc-ale-2/blob/main/docs/pcale-feature-audit.md)
and [mARScom index](https://github.com/Alex-Pennington/mARScom) are the places
to follow the successor projects. Their terminal, station and DSP changes
belong to different components from the C++ PC-ALE library radiod embeds.

| Change | Relevance to radiod |
| --- | --- |
| [PC-ALE 2 #11](https://github.com/Alex-Pennington/pc-ale-2/pull/11) | Collective calls, active LQA polling, best channel, scan hold and tuner controls. Keep the read-only preview separate from any poll that transmits. |
| [mARScom-link #10](https://github.com/Alex-Pennington/mARScom-link/pull/10) | Parallel evaluation of the eight 2G Goertzel tones. A candidate for a CPU and decode comparison against our 2G receiver. |
| [mARScom-modem #86](https://github.com/Alex-Pennington/mARScom-modem/pull/86) | Interference measurements for STANAG 4415. The results describe a different waveform. |
| [mARScom-station #109](https://github.com/Alex-Pennington/mARScom-station/pull/109) and [suite #56](https://github.com/Alex-Pennington/mARScom/pull/56) | Station test sequencing and release pins. Our browser test runs on Hamlib dummy with null audio. |
| [mARScom-web #34](https://github.com/Alex-Pennington/mARScom-web/pull/34) | NET screen action keys and visibility tests. The demo checks role and state before enabling station actions. |

Keep the current submodule revision. Compare any proposed 2G decoder changes
on the same recordings for false detections, sensitivity and CPU time before
changing the station receiver.
