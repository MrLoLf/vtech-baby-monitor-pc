#!/usr/bin/env bash
# Start the full VTech baby-monitor stack:
#   - systemd user services: webview (:8090), talk-relay (:8091)
#   - bridge container (go2rtc + bionic chroot + TUTK bridge)
# Secrets are loaded from private/ and never printed.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
CREDS="$ROOT/private/camera-credentials.env"
LICENSE="$ROOT/private/LICENSE_KEY.txt"
TALK_DIR="$ROOT/talk"

[ -s "$CREDS" ]   || { echo "ERROR: missing $CREDS (see docs/setup.md)" >&2; exit 1; }
[ -s "$LICENSE" ] || { echo "ERROR: missing $LICENSE (see docs/setup.md)" >&2; exit 1; }

# Talk fifos live on the host so talk-relay can write browser mic PCM into
# them; the bridge sees them inside the chroot (bind mount below).
mkdir -p "$TALK_DIR"
rm -f "$TALK_DIR/talk-ctrl" "$TALK_DIR/talk-pcm"
mkfifo -m 666 "$TALK_DIR/talk-ctrl" "$TALK_DIR/talk-pcm"

# shellcheck disable=SC1090
set -a; . "$CREDS"; set +a

systemctl --user start vtech-talk-relay.service vtech-webview.service

docker rm -f vtech-bridge >/dev/null 2>&1 || true

docker run -d --name vtech-bridge \
    --restart unless-stopped \
    --network host \
    --cap-add SYS_ADMIN --cap-add SYS_CHROOT \
    -e VTECH_UID="$VTECH_UID" \
    -e VTECH_ACCOUNT="${VTECH_ACCOUNT:-admin}" \
    -e VTECH_PASSWORD="$VTECH_PWD" \
    -e VTECH_AUTHKEY="$VTECH_AUTHKEY" \
    -e VTECH_LICENSE_KEY_FILE=/data/local/tmp/LICENSE_KEY.txt \
    -e VTECH_TALK_CTRL=/data/local/tmp/talk/talk-ctrl \
    -e VTECH_TALK_PCM=/data/local/tmp/talk/talk-pcm \
    -e VTECH_TALK_CODEC="${VTECH_TALK_CODEC:-141}" \
    -e VTECH_TALK_RATE="${VTECH_TALK_RATE:-8000}" \
    -v "$TALK_DIR:/chroot/data/local/tmp/talk" \
    -v "$LICENSE:/chroot/data/local/tmp/LICENSE_KEY.txt:ro" \
    "${BRIDGE_IMAGE:-vtech-bridge:latest}" >/dev/null

echo "started."
echo "  webview:     http://127.0.0.1:8090/index.html"
echo "  go2rtc API:  http://127.0.0.1:1984"
echo "  talk-relay:  http://127.0.0.1:8091"
echo "video appears once the bridge connects to the camera (first stream"
echo "request may take a few seconds; see: docker logs -f vtech-bridge)"
