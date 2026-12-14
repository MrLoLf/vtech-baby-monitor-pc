#!/usr/bin/env bash
# Show stack status: services, container, ports, stream state.
set -uo pipefail

echo "== helpers =="
if command -v systemctl >/dev/null 2>&1 && [ -n "${XDG_RUNTIME_DIR:-}" ] &&
   systemctl --user is-system-running >/dev/null 2>&1; then
    systemctl --user is-active vtech-webview.service vtech-talk-relay.service \
        vtech-telemetry.service vtech-automations.service 2>&1 |
        paste <(echo webview; echo talk-relay; echo telemetry; echo automations) - || true
else
    for n in webview talk-relay telemetry automations; do
        pidfile="$(dirname "$0")/../run/$n.pid"
        if [ -f "$pidfile" ] && kill -0 "$(cat "$pidfile")" 2>/dev/null; then
            echo "  $n  active (pid $(cat "$pidfile"))"
        else
            echo "  $n  stopped"
        fi
    done
fi

echo
echo "== bridge container =="
docker ps -a --filter name=vtech-bridge --format '{{.Names}}  {{.Status}}  {{.Image}}' || true

echo
echo "== loopback ports =="
for p in 8090 8091 1984 8555 18554; do
    if ss -ltn 2>/dev/null | grep -q "127.0.0.1:$p\b"; then
        echo "  127.0.0.1:$p  open"
    else
        echo "  127.0.0.1:$p  closed"
    fi
done

echo
echo "== last bridge log lines =="
docker logs vtech-bridge --tail 5 2>&1 || true
echo
echo "webview: http://127.0.0.1:8090/index.html"
