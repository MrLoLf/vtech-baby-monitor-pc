#!/usr/bin/env bash
# Save a single JPEG snapshot to snapshots/.
# Usage: scripts/snapshot.sh [outfile]
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT_DIR="$ROOT/snapshots"
mkdir -p "$OUT_DIR"

OUT=${1:-$OUT_DIR/snap-$(date +%Y%m%d-%H%M%S).jpg}

# go2rtc snapshot API: pulls one frame from the (already running) stream.
code=$(curl -s -o "$OUT" -w '%{http_code}' \
    "http://127.0.0.1:1984/api/snapshot?src=vtech_baby&norm=0")
if [ "$code" != "200" ]; then
    rm -f "$OUT"
    echo "ERROR: snapshot failed (HTTP $code) - is the stream running?" >&2
    echo "hint: open the webview once, or run: scripts/record.sh 0 (Ctrl-C after a few s)" >&2
    exit 1
fi
echo "saved: $OUT"