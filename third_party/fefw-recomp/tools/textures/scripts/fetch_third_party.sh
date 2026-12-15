#!/bin/sh
# Linux equivalent of fetch_third_party.ps1: fetch the pinned third-party sources into
# third_party/fefw-recomp/tools/textures/third_party (git-ignored). Versions: THIRD_PARTY.md,
# tools/setup/deps.lock.json. The ispc download is Windows-only (the zip is ispc-v*-windows)
# and optional, so it is skipped here.
set -e
tp="$(dirname "$0")/../third_party"
mkdir -p "$tp"
tp="$(cd "$tp" && pwd)"
if [ ! -d "$tp/astc-encoder" ]; then
    git clone https://github.com/ARM-software/astc-encoder.git "$tp/astc-encoder"
    git -C "$tp/astc-encoder" checkout 5.7.0
fi
if [ ! -d "$tp/bc7enc_rdo" ]; then
    git clone https://github.com/richgel999/bc7enc_rdo.git "$tp/bc7enc_rdo"
    git -C "$tp/bc7enc_rdo" checkout b9438627eef73a1157e84201b6fa6eb2ffd6d9f0
fi
echo "third_party ready in $tp"
