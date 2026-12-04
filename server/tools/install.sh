#!/usr/bin/env bash
# Installs the clip analysis tools on the server, in ~/tools:
#   flacdecode            decodes a clip to raw int16 (built there from components/libflac)
#   clipaudio.py          shared helpers
#   clip_blocks.py        per-block measurements of one or more clips
#   trigger_features.py   trigger-block measurements for a listening-notes file
#   label_spectra.py      median spectrum of one label against another
#
#   bash server/tools/install.sh [user@host]
#
# Run from Git Bash on the PC. Safe to repeat: it rebuilds and replaces only ~/tools.
# Nothing else on the server changes, and the clip server is not touched.
set -euo pipefail

HOST=${1:-mike@10.147.20.210}
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
TOOLS="$REPO/server/tools"
FLAC="$REPO/components/libflac"

stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
mkdir -p "$stage/libflac"
cp -r "$FLAC/include" "$FLAC/src" "$stage/libflac/"
# The firmware's config.h sends allocations to the ESP32's PSRAM; the server uses its own
cp "$TOOLS/flac_host_config.h" "$stage/libflac/src/config.h"
cp "$TOOLS"/flacdecode.c "$TOOLS"/*.py "$stage/"

echo "Building flacdecode on $HOST and installing to ~/tools"
tar -C "$stage" -cf - . | ssh "$HOST" 'set -e
    mkdir -p ~/tools
    build=$(mktemp -d); trap "rm -rf $build" EXIT
    tar -C "$build" -xf -
    cd "$build"
    gcc -O2 -DHAVE_CONFIG_H -Ilibflac/include -Ilibflac/src -Ilibflac/src/include \
        -w -o flacdecode flacdecode.c libflac/src/*.c -lm
    install -m 755 flacdecode ~/tools/flacdecode
    install -m 644 clipaudio.py ~/tools/
    for s in clip_blocks.py trigger_features.py label_spectra.py; do install -m 755 "$s" ~/tools/; done
    python3 -c "import numpy" || echo "Warning: the scripts need numpy (apt install python3-numpy)"
    ls -l ~/tools'
