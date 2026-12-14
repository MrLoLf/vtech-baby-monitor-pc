#!/usr/bin/env bash
# Stop the full stack (bridge container + user services).
set -euo pipefail
docker rm -f vtech-bridge >/dev/null 2>&1 || true
systemctl --user stop vtech-talk-relay.service vtech-webview.service 2>/dev/null || true
echo "stopped."
