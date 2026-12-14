#!/bin/sh
# Install radiod's build dependencies on Debian 13 (trixie), as root: the
# CI jobs run this in a debian:trixie container, and it works the same on a
# fresh station or a developer's machine.
#
#   Debian:      hamlib, iniparser, ALSA, FFTW, OpenSSL, i2c, Opus,
#                libsodium (Mercury's session encryption), ...
#   HERMES repo: csdr, libdatachannel and mbelib-neo (debian.hermes.radio,
#                signing key pinned below)
#   upstream:    libspecbleach, built at the commit the HERMES package of it
#                is made from
#
# Copyright (C) 2026 Rhizomatica
# SPDX-License-Identifier: GPL-3.0-or-later

set -eu

# The HERMES APT repository and the fingerprint of the key that signs it.
HERMES_REPO=http://debian.hermes.radio/hermes
HERMES_KEY_FPR=EEE8F00AD242EC5592667F75EA1367BE5DD191BB

# Upstream source not packaged for trixie, at the commit of the HERMES
# package: libspecbleach 0.4.1+git20261017.f63b64b.
SPECBLEACH_URL=https://github.com/lucianodato/libspecbleach
SPECBLEACH_REF=f63b64b660086bc6436753353edffe705599bff8

export DEBIAN_FRONTEND=noninteractive
apt-get update
apt-get install -y --no-install-recommends \
    ca-certificates curl gnupg git build-essential pkg-config cmake \
    libhamlib-dev libiniparser-dev libasound2-dev libfftw3-dev libssl-dev \
    libi2c-dev libsndfile1-dev libopus-dev libsodium-dev

# csdr, libdatachannel (WebRTC audio) and mbelib-neo (D-STAR AMBE, with the
# encoder: the package the stations run, 2.6.2+git20261020.a3c7bbd; its
# source build fetches a dependency that is no longer published) from the
# HERMES repository.  The key comes over plain http (the
# server's TLS certificate does not verify), so it is accepted only if its
# fingerprint is the one above.
keyring=/usr/share/keyrings/hermes.gpg
tmp=$(mktemp -d)
curl -fsSL "$HERMES_REPO/hermes.key" -o "$tmp/hermes.key"
fpr=$(gpg --batch --show-keys --with-colons "$tmp/hermes.key" | awk -F: '$1 == "fpr" { print $10; exit }')
if [ "$fpr" != "$HERMES_KEY_FPR" ]; then
    echo "install-deps: HERMES repo key fingerprint is '$fpr', not $HERMES_KEY_FPR" >&2
    exit 1
fi
gpg --batch --dearmor < "$tmp/hermes.key" > "$keyring"
echo "deb [signed-by=$keyring] $HERMES_REPO trixie main" > /etc/apt/sources.list.d/hermes.list
apt-get update
apt-get install -y --no-install-recommends csdr libdatachannel-dev libmbe-neo-dev

# Clone one commit of a repository into a directory.
fetch_commit()
{
    git init -q "$3"
    git -C "$3" fetch -q --depth 1 "$1" "$2"
    git -C "$3" checkout -q FETCH_HEAD
}

# libspecbleach, CMake; it picks its AVX code at run time.
fetch_commit "$SPECBLEACH_URL" "$SPECBLEACH_REF" "$tmp/specbleach"
cmake -S "$tmp/specbleach" -B "$tmp/specbleach/build" -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_INSTALL_PREFIX=/usr -DENABLE_TESTS=OFF -DENABLE_EXAMPLES=OFF
cmake --build "$tmp/specbleach/build" -j "$(nproc)"
cmake --install "$tmp/specbleach/build"
ldconfig

rm -rf "$tmp"
