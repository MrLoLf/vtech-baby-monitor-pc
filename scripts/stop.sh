#!/usr/bin/env bash
# Stop the full stack (bridge container + helpers/systemd services).
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)

docker rm -f vtech-bridge >/dev/null 2>&1 || true

if command -v systemctl >/dev/null 2>&1 && [ -n "${XDG_RUNTIME_DIR:-}" ] &&
   systemctl --user is-system-running >/dev/null 2>&1; then
    systemctl --user stop vtech-talk-relay.service vtech-webview.service \
        vtech-telemetry.service vtech-automations.service 2>/dev/null || true
fi

# Also clean up background processes started by start.sh without systemd.
for f in "$ROOT/run"/*.pid; do
    [ -e "$f" ] || continue
    kill "$(cat "$f")" 2>/dev/null || true
    rm -f "$f"
done
pkill -f 'talk-relay.py' 2>/dev/null || true
pkill -f 'telemetry.py' 2>/dev/null || true
pkill -f 'automations.py' 2>/dev/null || true
echo "stopped."
