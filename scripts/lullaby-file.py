#!/usr/bin/env python3
"""Play a custom audio file through the camera speaker (experimental).

The camera has no file upload; the only writable audio path is the two-way
talk uplink. This script therefore:
  1. converts the given file to s16le 8 kHz mono with ffmpeg,
  2. expects a talk session to be ACTIVE (press "Talk" in the webview first),
  3. streams the PCM into the relay /pcm endpoint at realtime pace.

Usage: scripts/lullaby-file.py <audiofile> [--relay http://127.0.0.1:8091]
       (--start sends /start first; the session must then be stopped in the
        webview or with --stop afterwards)

Caveats (documented, not yet live-tested):
  - Talk codec/pipeline was built for mic input; continuous file playback may
    sound robotic or drop out. Verify WITH THE BABY ASLEEP / user present.
  - The relay returns 503 when no talk session reads the fifo -> abort.
"""
import argparse
import shutil
import subprocess
import sys
import time
import urllib.error
import urllib.request

CHUNK_SECONDS = 0.2  # 1600 bytes of s16le 8 kHz per POST


def pcm_stream(path):
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        sys.exit("ERROR: ffmpeg not found")
    return subprocess.Popen(
        [ffmpeg, "-v", "error", "-i", path, "-f", "s16le", "-ar", "8000",
         "-ac", "1", "-"],
        stdout=subprocess.PIPE,
    )


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("audiofile")
    ap.add_argument("--relay", default="http://127.0.0.1:8091")
    ap.add_argument("--start", action="store_true",
                    help="POST /start before playing (opens a talk session)")
    ap.add_argument("--stop", action="store_true",
                    help="POST /stop after playing")
    args = ap.parse_args()

    def post(path, body=None):
        req = urllib.request.Request(args.relay + path,
                                     data=body if body is not None else b"",
                                     method="POST")
        with urllib.request.urlopen(req, timeout=5) as r:  # nosec B310: relay URL is local-only
            return r.status

    if args.start:
        post("/start")
        time.sleep(2.0)  # let the bridge bring the uplink up

    proc = pcm_stream(args.audiofile)
    chunk = int(8000 * 2 * CHUNK_SECONDS)
    played = 0.0
    try:
        while True:
            buf = proc.stdout.read(chunk)
            if not buf:
                break
            try:
                post("/pcm", buf)
            except urllib.error.HTTPError as e:
                if e.code == 503:
                    sys.exit("\nERROR: no talk session active - press Talk in "
                             "the webview first (or use --start). Aborted.")
                raise
            except (urllib.error.URLError, OSError):
                sys.exit("\nERROR: relay unreachable. Aborted.")
            played += len(buf) / 16000.0
            sys.stdout.write(f"\rplayed {played:6.1f}s " )
            sys.stdout.flush()
            time.sleep(CHUNK_SECONDS)
    finally:
        proc.kill()
    print(f"\ndone ({played:.1f}s)")

    if args.stop:
        try:
            post("/stop")
        except OSError:
            pass


if __name__ == "__main__":
    main()
