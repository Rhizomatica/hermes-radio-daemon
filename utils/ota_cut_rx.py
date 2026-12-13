#!/usr/bin/env python3
"""ota_cut_rx.py REC FMT SCHEDULE.json OUTDIR

Find every scheduled burst in a receive recording and cut it out.
FMT: s32m96 (sBitx speaker dump, S32 mono 96 kHz) or s32s48 (loopback,
S32 stereo 48 kHz, left used) or s16m8 (8 kHz s16 mono).

Each burst is located on its own (search window around the position the
previous bursts predict) by the sum over 12.5 ms chunks of the magnitude of
the complex correlation with the transmitted burst, which a carrier offset
of a few Hz does not spoil. Written per burst, 8 kHz s16:
  NAME-REP.air.raw  the burst with AIR_PAD_S of the real recording each side
  NAME-REP.cut.raw  the burst with CUT_PAD_S each side (for hf_chan)
  NAME-REP.ref.raw  exactly the burst (hf_chan -g: its power)
and OUTDIR/bursts.txt: name rep lag_ms snr3k_db corr (corr = the metric
over its value for the clean burst, 1 = perfect).
The SNR: the burst's power minus the noise's, over the noise in 3 kHz
(its density measured NOISE_LO..NOISE_HI Hz in the gaps), as hf_chan.

Copyright (C) 2026 Rhizomatica
SPDX-License-Identifier: GPL-3.0-or-later"""
import json, os, sys
import numpy as np
from scipy.signal import resample_poly, hilbert, fftconvolve, welch

FS = 8000
CHUNK = 100                 # 12.5 ms at 8 kHz: a 15 Hz offset turns 0.2 cycle in one
SEARCH_S = 0.6              # +- around the predicted start
FIRST_SEARCH_S = 8.0        # the first burst: PTT and playback start jitter
AIR_PAD_S = 0.4
CUT_PAD_S = 0.02
NOISE_LO, NOISE_HI = 500.0, 3000.0
SNR_BW = 3000.0
GAP_GUARD_S = 0.15
TRACK_MIN_CORR = 0.3        # a burst this well matched moves the predicted offset          # skip this much after/before a burst for noise

def load(path, fmt):
    if fmt == 's32m96':
        x = np.fromfile(path, '<i4').astype(np.float64) / 2**31
        return resample_poly(x, 1, 12)
    if fmt == 's32s48':
        x = np.fromfile(path, '<i4').astype(np.float64)[0::2] / 2**31
        return resample_poly(x, 1, 6)
    if fmt == 's16m8':
        return np.fromfile(path, '<i2').astype(np.float64) / 32768
    raise SystemExit('bad FMT')

def locate(z, t, centre, half):
    lo = max(0, centre - half)
    hi = min(len(z), centre + half + len(t))
    seg = z[lo:hi]
    nlag = len(seg) - len(t) + 1
    if nlag <= 0:
        return None, 0.0
    m = np.zeros(nlag)
    for c in range(0, len(t) - CHUNK + 1, CHUNK):
        k = np.conj(t[c:c + CHUNK][::-1])
        r = fftconvolve(seg[c:c + nlag + CHUNK - 1], k, 'valid')
        m += np.abs(r[:nlag])
    i = int(np.argmax(m))
    e_t = sum(np.sum(np.abs(t[c:c + CHUNK])**2) for c in range(0, len(t) - CHUNK + 1, CHUNK))
    e_z = sum(np.sqrt(np.sum(np.abs(seg[i + c:i + c + CHUNK])**2) * np.sum(np.abs(t[c:c + CHUNK])**2))
              for c in range(0, len(t) - CHUNK + 1, CHUNK))
    return lo + i, m[i] / e_z if e_z > 0 else 0.0

def s16(x, scale):
    return np.clip(np.round(x * scale), -32767, 32767).astype('<i2')

def main():
    rec, fmt, schedf, outdir = sys.argv[1:5]
    os.makedirs(outdir, exist_ok=True)
    sc = json.load(open(schedf))
    x = load(rec, fmt)
    z = hilbert(x)
    txc = {}
    found, offset = [], None
    for b in sc['bursts']:
        if b['file'] not in txc:
            t = np.fromfile(b['file'], '<i2').astype(np.float64) / 32768
            txc[b['file']] = hilbert(t)
        t = txc[b['file']]
        if offset is None:
            pos, q = locate(z, t, b['start'] + int(FIRST_SEARCH_S * FS), int(FIRST_SEARCH_S * FS))
        else:
            pos, q = locate(z, t, b['start'] + offset, int(SEARCH_S * FS))
        if pos is None:
            print('%s-%d: past the end of the recording' % (b['name'], b['rep']))
            break
        offset = pos - b['start'] if q > TRACK_MIN_CORR or offset is None else offset
        found.append((b, pos, q))
    # noise density from the gaps between located bursts
    busy = np.zeros(len(x), bool)
    g = int(GAP_GUARD_S * FS)
    for b, pos, q in found:
        busy[max(0, pos - g):pos + b['len'] + g] = True
    first = found[0][1] - int(1.0 * FS) if found else 0
    busy[:max(0, first)] = True          # before the first burst: maybe unkeyed
    last = found[-1][1] + found[-1][0]['len'] + g if found else len(x)
    busy[last:] = True
    quiet = x[~busy]
    f, p = welch(quiet, FS, nperseg=1024)
    band = (f >= NOISE_LO) & (f <= NOISE_HI)
    n0 = np.mean(p[band])
    n_total = np.mean(quiet**2)
    peak = np.max(np.abs(x)) or 1.0
    scale = 0.5 * 32767 / peak
    with open(os.path.join(outdir, 'bursts.txt'), 'w') as fo:
        for b, pos, q in found:
            seg = x[pos:pos + b['len']]
            ps = np.mean(seg**2) - n_total
            snr = 10 * np.log10(ps / (n0 * SNR_BW)) if ps > 0 else float('-inf')
            stem = os.path.join(outdir, '%s-%d' % (b['name'], b['rep']))
            ap, cp = int(AIR_PAD_S * FS), int(CUT_PAD_S * FS)
            s16(x[max(0, pos - ap):pos + b['len'] + ap], scale).tofile(stem + '.air.raw')
            s16(x[max(0, pos - cp):pos + b['len'] + cp], scale).tofile(stem + '.cut.raw')
            s16(seg, scale).tofile(stem + '.ref.raw')
            line = '%s %d %.1f %.1f %.2f' % (b['name'], b['rep'], (pos - b['start']) * 1000.0 / FS, snr, q)
            fo.write(line + '\n')
            print(line)
    print('noise %.1f dBFS total; %d of %d bursts located' % (10 * np.log10(n_total), len(found), len(sc['bursts'])))

main()
