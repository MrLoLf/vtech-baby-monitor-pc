#!/usr/bin/env python3
"""Talk relay: browser mic PCM -> bridge talk fifos (loopback only).

Endpoints (POST, CORS-open for the webview on :8090):
  /start  write "start\n" to talk-ctrl fifo (bridge spawns talk session)
  /stop   write "stop\n"  to talk-ctrl fifo
  /ctrl   body = whitelisted settings command, forwarded to talk-ctrl fifo
  /pcm    raw s16le 8 kHz mono body -> talk-pcm fifo (503 if no reader;
          409 while the music player is active)
  /music/start  JSON {"url": "<youtube url>"} or {"file": "<path|name>"}:
                opens a talk session itself, decodes (yt-dlp/ffmpeg) and
                pumps s16le 8 kHz mono into the talk-pcm fifo at realtime
  /music/stop   stop the music player (closes the talk session it opened)
  /music/upload?name=X  raw file body -> saved into data/music/ (for later
                /music/start {"file": "X"})
GET endpoints:
  /health              liveness probe
  /music/status        {"playing": bool, "source": str, "position_s": float}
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
import shlex
import shutil
import subprocess
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TALK_DIR = os.environ.get(
    "TALK_DIR", os.path.join(os.path.dirname(os.path.abspath(__file__)), "talk")
)
CTRL = os.path.join(TALK_DIR, "talk-ctrl")
PCM = os.path.join(TALK_DIR, "talk-pcm")
DATA_DIR = os.environ.get("VTECH_DATA_DIR", os.path.join(ROOT, "data"))
TELEM_PATH = os.path.join(DATA_DIR, "telemetry", "telemetry.jsonl")
EVENTS_PATH = os.path.join(DATA_DIR, "events.jsonl")
MUSIC_DIR = os.path.join(DATA_DIR, "music")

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
    re.compile(r"^nlpattern (25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)$"),
    re.compile(r"^tz (-?840|-?8[0-3]\d|-?[1-7]\d{2}|-?[1-9]\d|-?\d)$"),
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


class MusicPlayer:
    """Stream music through the camera speaker via the talk uplink.

    The only writable audio path on the camera is the two-way talk uplink
    (s16le 8 kHz mono). This player decodes a source (YouTube URL via
    yt-dlp, or an uploaded file via ffmpeg) and pumps the PCM into the
    talk-pcm fifo at realtime pace, inside a talk session it opens itself.
    One job at a time; while active, mic /pcm writes are rejected so the
    two sources cannot interleave.
    """

    CHUNK_SECONDS = 0.2          # 3200 bytes of s16le 8 kHz per fifo write
    MISS_LIMIT = 15              # ~3 s without a fifo reader -> give up

    def __init__(self):
        self.lock = threading.Lock()
        self.proc = None
        self.thread = None
        self.stop_evt = None
        self.source = ""
        self.written = 0
        self.playing = False

    def active(self) -> bool:
        with self.lock:
            return self.proc is not None

    def status(self) -> dict:
        with self.lock:
            if self.proc is None:
                return {"playing": False, "source": ""}
            # NB: the decoder process may exit early (it decodes faster than
            # realtime); "playing" tracks the pump lifecycle, not the proc.
            return {"playing": self.playing,
                    "source": self.source,
                    "position_s": round(self.written / 16000.0, 1)}

    def _decoder_cmd(self, url=None, file=None):
        ffmpeg = shutil.which("ffmpeg")
        if not ffmpeg:
            raise RuntimeError("ffmpeg not found")
        if url is not None:
            ytdlp = shutil.which("yt-dlp")
            if not ytdlp:
                raise RuntimeError("yt-dlp not found")
            # yt-dlp writes the audio stream to stdout; ffmpeg decodes it
            # to raw s16le 8 kHz mono for the talk uplink.
            return ["sh", "-c",
                    f"{shlex.quote(ytdlp)} -q --no-playlist -o - "
                    f"{shlex.quote(url)}"
                    f" | {shlex.quote(ffmpeg)} -hide_banner -loglevel error "
                    f"-i - -f s16le -ar 8000 -ac 1 -"]
        return [ffmpeg, "-hide_banner", "-loglevel", "error",
                "-i", file, "-f", "s16le", "-ar", "8000", "-ac", "1", "-"]

    def play(self, url=None, file=None) -> None:
        with self.lock:
            if self.proc is not None:
                raise RuntimeError("music already playing - stop it first")
            cmd = self._decoder_cmd(url, file)
            # Open the talk session FIRST: raises OSError (-> 503) when the
            # bridge/camera is offline, before anything is spawned.
            write_ctrl("start")
            self.proc = subprocess.Popen(cmd, stdout=subprocess.PIPE,
                                         stderr=subprocess.DEVNULL)
            self.stop_evt = threading.Event()
            self.source = url or file
            self.written = 0
            self.playing = True
            self.thread = threading.Thread(target=self._pump, daemon=True)
            self.thread.start()

    def stop(self) -> bool:
        with self.lock:
            if self.proc is None:
                return False
            evt, proc = self.stop_evt, self.proc
        evt.set()
        try:
            proc.kill()  # unblocks the pump's read()
        except OSError:
            pass
        return True

    def _write_pcm(self, buf) -> bool:
        try:
            fd = os.open(PCM, os.O_WRONLY | os.O_NONBLOCK)
            try:
                os.write(fd, buf)
                return True
            finally:
                os.close(fd)
        except OSError:
            return False

    def _pump(self):
        proc, evt = self.proc, self.stop_evt
        chunk = int(8000 * 2 * self.CHUNK_SECONDS)
        misses = 0
        try:
            while not evt.is_set():
                buf = proc.stdout.read(chunk)
                if not buf:
                    break  # decoder done (EOF) or killed
                if self._write_pcm(buf):
                    misses = 0
                    self.written += len(buf)
                else:
                    misses += 1
                    if misses >= self.MISS_LIMIT:
                        break  # talk session gone
                evt.wait(self.CHUNK_SECONDS)  # realtime pacing
        except (OSError, ValueError):
            pass
        finally:
            self._cleanup()

    def _cleanup(self):
        with self.lock:
            proc = self.proc
            self.proc = None
            self.thread = None
            self.stop_evt = None
            self.playing = False
        if proc is not None:
            try:
                proc.stdout.close()
            except OSError:
                pass
            try:
                proc.kill()
                proc.wait(timeout=2)
            except Exception:
                pass
        # Close the talk session this job opened (no-op if already gone).
        try:
            write_ctrl("stop")
        except OSError:
            pass


MUSIC = MusicPlayer()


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
                body = ("[" + ",".join(ln.strip() for ln in lines[-limit:]) + "]").encode()
                self._reply(200, body, "application/json")
            elif u.path == "/music/status":
                body = json.dumps(MUSIC.status()).encode()
                self._reply(200, body, "application/json")
            elif u.path == "/events":
                qs = parse_qs(u.query)
                limit = min(int(qs.get("limit", ["100"])[0]), 5000)
                try:
                    with open(EVENTS_PATH) as f:
                        lines = [ln for ln in f.read().splitlines() if ln.strip()]
                except FileNotFoundError:
                    lines = []
                total = len(lines)
                tail = lines[-limit:]
                # Tag each event with its absolute line index so clients can
                # tell new events (index > highest seen) from old ones.
                objs = []
                for off, ln in enumerate(tail):
                    try:
                        ev = json.loads(ln)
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
                if MUSIC.active():
                    self._reply(409, b"music playing")
                    return
                write_ctrl("start")
                self._reply(200, b"ok")
            elif path == "/stop":
                if MUSIC.active():
                    self._reply(409, b"music playing - use /music/stop")
                    return
                write_ctrl("stop")
                self._reply(200, b"ok")
            elif path == "/music/start":
                n = int(self.headers.get("Content-Length", 0))
                try:
                    req = json.loads(self.rfile.read(n).decode()) if n else {}
                except ValueError:
                    self._reply(400, b"invalid json")
                    return
                url = str(req.get("url") or "").strip()
                fname = str(req.get("file") or "").strip()
                if bool(url) == bool(fname):
                    self._reply(400, b"need exactly one of url/file")
                    return
                if url:
                    if not re.match(r"^https?://", url, re.I):
                        self._reply(400, b"url must be http(s)")
                        return
                else:
                    # Bare names resolve inside MUSIC_DIR, absolute paths
                    # must exist; never follow anything else.
                    cand = fname if os.path.isabs(fname) else os.path.join(MUSIC_DIR, fname)
                    cand = os.path.normpath(cand)
                    if not os.path.isfile(cand):
                        self._reply(404, b"file not found")
                        return
                    fname = cand
                try:
                    MUSIC.play(url=url or None, file=fname or None)
                except RuntimeError as e:
                    self._reply(409, str(e).encode())
                    return
                self._reply(200, b"ok")
            elif path == "/music/stop":
                MUSIC.stop()
                self._reply(200, b"ok")
            elif path == "/music/upload":
                self._music_upload()
            elif path == "/ctrl":
                n = int(self.headers.get("Content-Length", 0))
                body = self.rfile.read(n).decode().strip() if n else ""
                if not ctrl_allowed(body):
                    self._reply(400, b"command not allowed")
                    return
                write_ctrl(body)
                self._reply(200, b"ok")
            elif path == "/pcm":
                if MUSIC.active():
                    self._reply(409, b"music playing")
                    return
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

    def _music_upload(self):
        qs = parse_qs(urlparse(self.path).query)
        name = os.path.basename(qs.get("name", ["upload"])[0]).strip()
        # Keep it boring: word chars, dots, dashes, spaces + audio extension.
        if not re.match(r"^[\w .()-]+\.(mp3|m4a|aac|ogg|opus|oga|wav|flac|webm)$",
                        name, re.I):
            self._reply(400, b"bad file name")
            return
        os.makedirs(MUSIC_DIR, exist_ok=True)
        dest = os.path.join(MUSIC_DIR, name)
        limit = 300 * 1024 * 1024
        remaining = int(self.headers.get("Content-Length", 0))
        if remaining <= 0 or remaining > limit:
            self._reply(400, b"bad content length")
            return
        with open(dest, "wb") as f:
            while remaining > 0:
                chunk = self.rfile.read(min(65536, remaining))
                if not chunk:
                    break
                f.write(chunk)
                remaining -= len(chunk)
        if remaining > 0:
            self._reply(400, b"upload truncated")
            return
        self._reply(200, f"saved {name}".encode())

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
