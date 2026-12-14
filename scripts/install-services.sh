#!/usr/bin/env bash
# Install + enable the systemd user services (webview, talk-relay) and make
# them run without an interactive login (linger). Idempotent.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
UNIT_DIR="$HOME/.config/systemd/user"

mkdir -p "$UNIT_DIR"
cp "$ROOT/deploy/systemd/vtech-webview.service" \
   "$ROOT/deploy/systemd/vtech-talk-relay.service" \
   "$ROOT/deploy/systemd/vtech-telemetry.service" \
   "$ROOT/deploy/systemd/vtech-automations.service" \
   "$UNIT_DIR/"

systemctl --user daemon-reload
systemctl --user enable vtech-webview.service vtech-talk-relay.service \
    vtech-telemetry.service vtech-automations.service
loginctl enable-linger "$(whoami)" 2>/dev/null || \
    echo "note: could not enable linger (needs sudo once): sudo loginctl enable-linger $(whoami)"

echo "services installed + enabled (autostart on boot, no login required)."
echo "Start the stack now with: scripts/start.sh"
