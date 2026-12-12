#!/bin/sh
# chan_sweep.sh - a modem's delivery against SNR on a simulated HF channel:
# one transmission (8 kHz s16 raw, the bare burst) through utils/hf_chan.c at
# each SNR, TRIALS times with a new seed each (the fading and the noise), and
# a receiver that prints 1 (delivered) or 0. The shared harness for comparing
# modems (WALE, Mercury's modes): the same channels, the same SNR in 3 kHz.
#
#   chan_sweep.sh CHANNEL TRIALS "SNR SNR ..." TX.raw RX-COMMAND [ARGS...]
#       RX-COMMAND's arguments may hold {}: the received file (else it is
#       appended). Prints "CHANNEL SNR delivered/TRIALS percent" a line.
#   Environment: HF_CHAN (default ./hf_chan), HF_CHAN_ARGS (more hf_chan
#   options, e.g. "-o 20"), TMPDIR for the received files.
#
# e.g.  ./wale_tool gen -c 2 -r 8000 deep.raw
#       utils/chan_sweep.sh mpp 100 "-2 0 2" deep.raw ./wale_tool rx
#
# Copyright (C) 2026 Rhizomatica
# SPDX-License-Identifier: GPL-3.0-or-later
set -e
[ $# -ge 5 ] || { sed -n '2,17p' "$0" >&2; exit 2; }
CHAN=$1 TRIALS=$2 SNRS=$3 TX=$4
shift 4
HF_CHAN=${HF_CHAN:-./hf_chan}
OUT=$(mktemp "${TMPDIR:-/tmp}/chan_sweep.XXXXXX")
trap 'rm -f "$OUT"' EXIT
for snr in $SNRS; do
    ok=0 r=1
    while [ "$r" -le "$TRIALS" ]; do
        # shellcheck disable=SC2086
        "$HF_CHAN" -c "$CHAN" -s "$snr" -r "$r" $HF_CHAN_ARGS "$TX" "$OUT" 2>/dev/null
        cmd="" got=""
        for a in "$@"; do
            [ "$a" = "{}" ] && { a=$OUT; got=1; }
            cmd="$cmd \"$a\""
        done
        [ -n "$got" ] || cmd="$cmd \"$OUT\""
        v=$(eval "$cmd" 2>/dev/null | tail -1)
        [ "$v" = "1" ] && ok=$((ok + 1))
        r=$((r + 1))
    done
    echo "$CHAN $snr $ok/$TRIALS $((ok * 100 / TRIALS))"
done
