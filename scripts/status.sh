#!/usr/bin/env bash
# Show stack status: services, container, ports, stream state.
set -uo pipefail

echo "== systemd user services =="
systemctl --user is-active vtech-webview.service vtech-talk-relay.service 2>&1 | paste <(echo webview; echo talk-relay) - || true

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
