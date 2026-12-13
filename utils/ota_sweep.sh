#!/bin/sh
# ota_sweep.sh DIR NAME SEEDS "SNR ..." RX-COMMAND [ARGS]
# Every received burst DIR/NAME-*.cut.raw (ota_cut_rx.py) through hf_chan's AWGN
# at each SNR (its power measured on the exact burst, NAME-k.ref.raw), SEEDS
# noise seeds each, decoded by RX-COMMAND ({} = the file; prints 1/0).
# Prints "NAME SNR ok/n pct" a line. Also "NAME air ok/n": the bursts as
# received, no noise added (NAME-k.air.raw).
# Environment: HF_CHAN (path to hf_chan), TMPDIR.
#
# Copyright (C) 2026 Rhizomatica
# SPDX-License-Identifier: GPL-3.0-or-later
set -e
DIR=$1 NAME=$2 SEEDS=$3 SNRS=$4
shift 4
HF_CHAN=${HF_CHAN:-hf_chan}
T=$(mktemp -d "${TMPDIR:-/tmp}/ota_sweep.XXXXXX")
trap 'rm -rf "$T"' EXIT
run() {
    cmd=""
    for a in "$@"; do [ "$a" = "{}" ] && a=$F; cmd="$cmd \"$a\""; done
    eval "$cmd" 2>/dev/null | tail -1
}
ok=0 n=0
for c in "$DIR/$NAME"-*.air.raw; do
    F=$c
    [ "$(run "$@")" = "1" ] && ok=$((ok + 1))
    n=$((n + 1))
done
echo "$NAME air $ok/$n $((ok * 100 / n))"
for snr in $SNRS; do
    ok=0 n=0
    for c in "$DIR/$NAME"-*.cut.raw; do
        r=1
        while [ "$r" -le "$SEEDS" ]; do
            F=$T/rx.raw
            "$HF_CHAN" -c awgn -s "$snr" -r "$r" -g "${c%.cut.raw}.ref.raw" "$c" "$F" 2>/dev/null
            [ "$(run "$@")" = "1" ] && ok=$((ok + 1))
            n=$((n + 1)) r=$((r + 1))
        done
    done
    echo "$NAME $snr $ok/$n $((ok * 100 / n))"
done
