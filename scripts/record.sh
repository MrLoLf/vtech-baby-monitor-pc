#!/usr/bin/env bash
# Record the camera stream to recordings/ (stream copy, no re-encode).
# Usage: scripts/record.sh [minutes]   (default: 5, 0 = until Ctrl-C)
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
MINUTES=${1:-5}
RTSP_URL=${VTECH_RTSP:-rtsp://127.0.0.1:18554/vtech_baby}
OUT_DIR="$ROOT/recordings"
mkdir -p "$OUT_DIR"

OUT="$OUT_DIR/rec-$(date +%Y%m%d-%H%M%S).mkv"

ARGS=(-rtsp_transport tcp -i "$RTSP_URL" -c copy -map 0 -y "$OUT")
if [ "$MINUTES" != "0" ]; then
    ARGS=(-rtsp_transport tcp -i "$RTSP_URL" -c copy -map 0 -t "$((MINUTES * 60))" -y "$OUT")
fi

echo "recording $MINUTES min -> $OUT"
exec ffmpeg "${ARGS[@]}"