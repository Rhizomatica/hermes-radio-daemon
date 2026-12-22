#!/usr/bin/env python3
"""ota_mk_tx.py OUT_PREFIX REPEATS GAP_S LEAD_S PEAK NAME=FILE.raw[:REPS] ...

Build one over-the-air test file: the bursts (8 kHz s16 mono, bare), each
scaled to the same PEAK (of full scale), interleaved in the given order for
REPEATS cycles (a burst with REPS < REPEATS goes in every REPEATS/REPS-th
cycle), GAP_S of silence between bursts and LEAD_S before the first.
Writes OUT_PREFIX.s16 (48 kHz s16 mono, for aplay into the loopback) and
OUT_PREFIX.json (the schedule, in 8 kHz samples).

Copyright (C) 2026 Rhizomatica
SPDX-License-Identifier: GPL-3.0-or-later"""
import json, sys
import numpy as np
from scipy.signal import resample_poly

FS_IN = 8000
FS_OUT = 48000

def main():
    out, reps, gap, lead, peak = sys.argv[1], int(sys.argv[2]), float(sys.argv[3]), float(sys.argv[4]), float(sys.argv[5])
    bursts = []
    for a in sys.argv[6:]:
        name, path = a.split('=', 1)
        n = reps
        if ':' in path:
            path, n = path.rsplit(':', 1); n = int(n)
        x = np.fromfile(path, '<i2').astype(np.float64)
        g = peak * 32767 / np.max(np.abs(x))
        print('%s: %s scaled x%.4f (%.2f dB)' % (name, path, g, 20 * np.log10(g)))
        bursts.append((name, path, x * g, reps // n, [0]))
    gap_n, pos = int(gap * FS_IN), int(lead * FS_IN)
    parts, sched = [np.zeros(pos)], []
    for r in range(reps):
        for name, path, x, every, k in bursts:
            if r % every:
                continue
            sched.append({'name': name, 'rep': k[0], 'start': pos, 'len': len(x), 'file': path})
            k[0] += 1
            parts += [x, np.zeros(gap_n)]
            pos += len(x) + gap_n
    y = np.concatenate(parts)
    z = resample_poly(y, FS_OUT // FS_IN, 1)
    z = np.clip(np.round(z), -32767, 32767).astype('<i2')
    z.tofile(out + '.s16')
    json.dump({'fs': FS_IN, 'total': pos, 'bursts': sched}, open(out + '.json', 'w'), indent=1)
    print('%s.s16: %.1f s, %d bursts' % (out, len(z) / FS_OUT, len(sched)))

main()
