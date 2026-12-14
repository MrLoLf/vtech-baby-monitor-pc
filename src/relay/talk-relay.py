#!/usr/bin/env python3
"""Talk relay: browser mic PCM -> bridge talk fifos (loopback only).

Endpoints (POST, CORS-open for the webview on :8090):
  /start  write "start\n" to talk-ctrl fifo (bridge spawns talk session)
  /stop   write "stop\n"  to talk-ctrl fifo
  /ctrl   body = whitelisted settings command, forwarded to talk-ctrl fifo
  /pcm    raw s16le 8 kHz mono body -> talk-pcm fifo (503 if no reader)
GET endpoints:
  /health              liveness probe
  /telemetry?limit=N   last N telemetry samples (JSON array, from the
                       telemetry collector's JSONL file)
  /events?limit=N      last N detection events (JSON object {total, events},
                       from data/events.jsonl; each event carries its absolute
                       line index "i" so clients can detect only new ones)

Fifo dir defaults to <script dir>/talk (bind-mounted into the bridge
container by run-bridge.sh).
"""
import json
import os
import re
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TALK_DIR = os.environ.get(
    "TALK_DIR", os.path.join(os.path.dirname(os.path.abspath(__file__)), "talk")
)
CTRL = os.path.join(TALK_DIR, "talk-ctrl")
PCM = os.path.join(TALK_DIR, "talk-pcm")
DATA_DIR = os.environ.get("VTECH_DATA_DIR", os.path.join(ROOT, "data"))
TELEM_PATH = os.path.join(DATA_DIR, "telemetry", "telemetry.jsonl")
EVENTS_PATH = os.path.join(DATA_DIR, "events.jsonl")

# Whitelist of ctrl-fifo commands the web UI may send (loopback only, but
# keep it strict: only these patterns reach the bridge fifo).
CTRL_ALLOWED = [
    re.compile(r"^night [0-3]$"),
    re.compile(r"^nv [0-2]$"),
    re.compile(r"^lullaby [0-9]$"),
    re.compile(r"^lullabystop$"),
    re.compile(r"^nightrgb (25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d) (25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d) (25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)$"),
    re.compile(r"^nlnew [01]$"),
    re.compile(r"^nlbright [01] (25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)$"),
    re.compile(r"^nltimer [01] (1440|[1-9]\d?\d?|0)$"),
    re.compile(r"^vol [0-5]$"),
    re.compile(r"^lulltimer (0|15|30|45|60)$"),
    re.compile(r"^led [01]$"),
    re.compile(r"^dst [01]$"),
    re.compile(r"^motion (0|25|50|75) [01]$"),
    re.compile(r"^sound [01]$"),
    re.compile(r"^tempdet [01] (400|[1-3]\d\d) (300|[12]\d\d|[1-9]?\d)$"),
    re.compile(r"^quality [12]$"),
    re.compile(r"^get (params|led|motion|sound|temp|quality|daynight|night|dst|tz)$"),
    re.compile(r"^raw [0-9a-fA-F]{1,8} ([0-9a-fA-F]{2}){1,64}$"),
    re.compile(r"^(start|stop)$"),
]


def ctrl_allowed(cmd: str) -> bool:
    return any(p.match(cmd) for p in CTRL_ALLOWED)


def write_ctrl(cmd: str) -> None:
    # Non-blocking: fail fast with an exception when the bridge has no talk
    # reader on the fifo yet (e.g. camera offline) instead of hanging.
    fd = os.open(CTRL, os.O_WRONLY | os.O_NONBLOCK)
    try:
        os.write(fd, (cmd + "\n").encode())
    finally:
        os.close(fd)


class Handler(BaseHTTPRequestHandler):
    def _cors(self):
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
        self.send_header("Access-Control-Allow-Headers", "Content-Type")

    def do_OPTIONS(self):
        self.send_response(204)
        self._cors()
        self.end_headers()

    def do_GET(self):
        u = urlparse(self.path)
        try:
            if u.path == "/health":
                self._reply(200, b"ok")
            elif u.path == "/telemetry":
                qs = parse_qs(u.query)
                limit = min(int(qs.get("limit", ["300"])[0]), 5000)
                try:
                    with open(TELEM_PATH) as f:
                        lines = f.readlines()
                except FileNotFoundError:
                    lines = []
                body = ("[" + ",".join(l.strip() for l in lines[-limit:]) + "]").encode()
                self._reply(200, body, "application/json")
            elif u.path == "/events":
                qs = parse_qs(u.query)
                limit = min(int(qs.get("limit", ["100"])[0]), 5000)
                try:
                    with open(EVENTS_PATH) as f:
                        lines = [l for l in f.read().splitlines() if l.strip()]
                except FileNotFoundError:
                    lines = []
                total = len(lines)
                tail = lines[-limit:]
                # Tag each event with its absolute line index so clients can
                # tell new events (index > highest seen) from old ones.
                objs = []
                for off, l in enumerate(tail):
                    try:
                        ev = json.loads(l)
                    except ValueError:
                        continue
                    ev["i"] = total - len(tail) + off
                    objs.append(ev)
                body = json.dumps({"total": total, "events": objs}).encode()
                self._reply(200, body, "application/json")
            else:
                self._reply(404, b"not found")
        except (OSError, ValueError) as e:
            self._reply(500, str(e).encode())

    def do_POST(self):
        path = self.path.split("?", 1)[0]
        try:
            if path == "/start":
                write_ctrl("start")
                self._reply(200, b"ok")
            elif path == "/stop":
                write_ctrl("stop")
                self._reply(200, b"ok")
            elif path == "/ctrl":
                n = int(self.headers.get("Content-Length", 0))
                body = self.rfile.read(n).decode().strip() if n else ""
                if not ctrl_allowed(body):
                    self._reply(400, b"command not allowed")
                    return
                write_ctrl(body)
                self._reply(200, b"ok")
            elif path == "/pcm":
                n = int(self.headers.get("Content-Length", 0))
                body = self.rfile.read(n) if n else b""
                # O_NONBLOCK: fail fast with 503 when no talk session is
                # reading the fifo (browser then stops/retries).
                fd = os.open(PCM, os.O_WRONLY | os.O_NONBLOCK)
                try:
                    os.write(fd, body)
                finally:
                    os.close(fd)
                self._reply(200, b"ok")
            else:
                self._reply(404, b"not found")
        except OSError as e:
            self._reply(503, str(e).encode())

    def _reply(self, code: int, body: bytes, ctype: str = "text/plain"):
        self.send_response(code)
        self._cors()
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, fmt, *args):
        # Log only non-/pcm requests: /pcm fires ~50x/s.
        if "/pcm" not in (args[0] if args else ""):
            sys.stderr.write("[talk-relay] " + (fmt % args) + "\n")


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8091
    srv = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    sys.stderr.write(f"[talk-relay] listening on 127.0.0.1:{port} "
                     f"(fifos in {TALK_DIR})\n")
    srv.serve_forever()