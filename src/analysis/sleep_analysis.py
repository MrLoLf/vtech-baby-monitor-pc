#!/usr/bin/env python3
"""Nightly sleep / activity analysis for a camera recording. MULTI-PERSON.

Pipeline (numpy only - no scipy/PIL needed):
  1. ffmpeg decodes the recording to low-fps grayscale frames (raw pipe).
  2. Background model = running average; |frame - bg| > threshold = motion.
  3. 3x3 dilate+erode (numpy shifts) removes sensor noise.
  4. Connected components via union-find -> blobs = "persons" (plus noise).
  5. Nearest-centroid tracking across frames -> per-person timelines.
  6. HTML report + JSONL summary with per-minute activity.

Usage:
  python3 src/analysis/sleep_analysis.py recordings/rec-xxx.mkv
      [--fps 0.5] [--thresh 12] [--min-area 40] [--width 320]
      [--out report.html] [--jsonl out.jsonl]

HONEST ACCURACY CAVEATS (also printed into the report):
  - "persons" = motion blobs. One person moving two limbs can split into
    two tracks; two people touching can merge into one. This is a classic
    CV limitation, not a bug we can fully fix without ML segmentation.
  - Very still sleepers produce few blobs -> "inactive" time is correct,
    but person COUNT at any instant is an estimate.
  - IR night-vision footage works better than low-light color (less noise).
  - Results are indicative (sleep/restless/sleep-quality trend), NOT
    medical grade.
"""
import argparse
import datetime
import json
import os
import shutil
import subprocess
import sys

import numpy as np

# ---------------------------------------------------------------- decoding --

def frame_iter(path, fps, width):
    """Yield (index, grayscale uint8 array) from ffmpeg raw pipe."""
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        sys.exit("ERROR: ffmpeg not found")
    # Probe dimensions first so we can keep aspect.
    cmd = [ffmpeg, "-v", "error", "-i", path,
           "-vf", f"fps={fps},scale={width}:-2,format=gray",
           "-f", "rawvideo", "-"]
    # We need the scaled height before the first frame -> ffprobe the source.
    out = subprocess.run(
        ["ffprobe", "-v", "error", "-select_streams", "v:0",
         "-show_entries", "stream=width,height", "-of", "csv=p=0:s=x", path],
        capture_output=True, text=True).stdout.strip()
    try:
        sw, sh = (int(v) for v in out.split("x")[0:2])
    except ValueError:
        sys.exit(f"ERROR: ffprobe failed on {path}")
    h = max(2, int(sh * (width / sw)) // 2 * 2)
    cmd[cmd.index("-vf") + 1] = f"fps={fps},scale={width}:{h},format=gray"
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    fsize = width * h
    i = 0
    while True:
        buf = proc.stdout.read(fsize)
        if len(buf) < fsize:
            break
        yield i, np.frombuffer(buf, dtype=np.uint8).reshape(h, width)
        i += 1
    proc.kill()


# ------------------------------------------------------------- blob logic --

def denoise(mask):
    """3x3 dilate+erode (opening) plus isolated-pixel removal: a pixel is
    kept only if at least 2 of its 8 neighbours are set (kills sensor
    speckle; solid blobs survive)."""
    def shift(a, dy, dx):
        out = np.zeros_like(a)
        ys, xs = slice(max(dy, 0), a.shape[0] + min(dy, 0)), \
               slice(max(dx, 0), a.shape[1] + min(dx, 0))
        out[ys, xs] = a[slice(max(-dy, 0), a.shape[0] + min(-dy, 0)),
                        slice(max(-dx, 0), a.shape[1] + min(-dx, 0))]
        return out
    d = mask.copy()
    for dy in (-1, 0, 1):
        for dx in (-1, 0, 1):
            d |= shift(mask, dy, dx)
    e = d.copy()
    for dy in (-1, 0, 1):
        for dx in (-1, 0, 1):
            e &= shift(d, dy, dx)
    # isolated-pixel removal (opening alone keeps single pixels)
    n = np.zeros_like(e, dtype=np.int16)
    for dy in (-1, 0, 1):
        for dx in (-1, 0, 1):
            if dy == 0 and dx == 0:
                continue
            n += shift(e, dy, dx)
    return e & (n >= 2)


def label(mask):
    """Connected components (8-conn) via union-find. Returns list of blobs:
    each = {"area": int, "cx": float, "cy": float, "bbox": (y0,x0,y1,x1)}."""
    h, w = mask.shape
    parent = {}

    def find(x):
        while parent[x] != x:
            parent[x] = parent[parent[x]]
            x = parent[x]
        return x

    def union(a, b):
        ra, rb = find(a), find(b)
        if ra != rb:
            parent[rb] = ra

    labels = np.zeros((h, w), dtype=np.int32)
    nxt = 1
    ys, xs = np.nonzero(mask)
    for y, x in zip(ys, xs, strict=False):
        neigh = []
        for dy, dx in ((-1, -1), (-1, 0), (-1, 1), (0, -1)):
            ny, nx = y + dy, x + dx
            if 0 <= ny < h and 0 <= nx < w and labels[ny, nx]:
                neigh.append(labels[ny, nx])
        if not neigh:
            labels[y, x] = nxt
            parent[nxt] = nxt
            nxt += 1
        else:
            m = min(neigh)
            labels[y, x] = m
            for n in neigh:
                union(m, n)
    # collect
    groups = {}
    for y, x in zip(ys, xs, strict=False):
        r = find(labels[y, x])
        g = groups.setdefault(r, [0, 0, 0, h, w, 0, 0])
        g[0] += 1
        g[1] += x
        g[2] += y
        g[3] = min(g[3], y)
        g[4] = min(g[4], x)
        g[5] = max(g[5], y)
        g[6] = max(g[6], x)
    blobs = []
    for area, sx, sy, y0, x0, y1, x1 in groups.values():
        blobs.append({"area": area, "cx": sx / area, "cy": sy / area,
                      "bbox": (y0, x0, y1, x1)})
    return blobs


# ---------------------------------------------------------------- analysis --

class Tracker:
    """Nearest-centroid multi-person tracker."""

    def __init__(self, max_dist=48.0, max_gap=6):
        self.tracks = {}   # id -> dict(cx, cy, last_frame, start, frames)
        self.next_id = 0
        self.max_dist = max_dist
        self.max_gap = max_gap

    def step(self, frame_i, blobs):
        used = set()
        for b in blobs:
            best, best_d = None, self.max_dist
            for tid, t in self.tracks.items():
                if tid in used or frame_i - t["last_frame"] > self.max_gap:
                    continue
                d = ((b["cx"] - t["cx"]) ** 2 + (b["cy"] - t["cy"]) ** 2) ** 0.5
                if d < best_d:
                    best, best_d = tid, d
            if best is None:
                best = self.next_id
                self.next_id += 1
                self.tracks[best] = {"cx": b["cx"], "cy": b["cy"],
                                     "start": frame_i, "frames": 0}
            t = self.tracks[best]
            # smooth centroid
            t["cx"] = 0.6 * t["cx"] + 0.4 * b["cx"]
            t["cy"] = 0.6 * t["cy"] + 0.4 * b["cy"]
            t["last_frame"] = frame_i
            t["frames"] += 1
            used.add(best)
        # close tracks not seen for max_gap frames
        for tid in list(self.tracks):
            if frame_i - self.tracks[tid]["last_frame"] > self.max_gap:
                self.tracks[tid]["end"] = self.tracks[tid]["last_frame"]
        return self.tracks


CHUNK = 600  # frames per median-background chunk (bounded memory ~35 MB)


def analyze(path, fps, thresh, min_area, width, jsonl_path):
    # Per-chunk MEDIAN background (not a running average): a moving person
    # occupies a pixel in only a minority of frames, so the median stays
    # clean and no "ghost trail" blobs appear behind them. A person who is
    # static for most of a chunk gets absorbed into the background - which
    # is exactly what "lying still / asleep" means for this analysis.
    results = []
    n = 0
    chunk = []

    def process_chunk(frames):
        bg = np.median(np.stack(frames), axis=0).astype(np.float32)
        out = []
        for frame in frames:
            diff = np.abs(frame.astype(np.float32) - bg)
            mask = denoise(diff > thresh)
            out.append([b for b in label(mask) if b["area"] >= min_area])
        return out

    for _i, frame in frame_iter(path, fps, width):
        chunk.append(frame)
        n += 1
        if len(chunk) >= CHUNK:
            results.extend(process_chunk(chunk))
            chunk = []
            print(f"  frame {n}", file=sys.stderr)
    if chunk:
        results.extend(process_chunk(chunk))
    if not results:
        sys.exit("ERROR: no frames decoded")

    tracker = Tracker()
    per_frame_tracks = []
    for i, blobs in enumerate(results):
        tracks = tracker.step(i, blobs)
        active = {tid for tid, t in tracks.items()
                  if i - t["last_frame"] <= tracker.max_gap}
        per_frame_tracks.append(active)

    # per-minute activity (seconds per minute with >=1 blob)
    sec_per_frame = 1.0 / fps
    minutes = {}
    for i, active in enumerate(per_frame_tracks):
        m = int(i * sec_per_frame // 60)
        minutes.setdefault(m, {"active_frames": 0, "total_frames": 0,
                               "persons": set()})
        minutes[m]["total_frames"] += 1
        if active:
            minutes[m]["active_frames"] += 1
            minutes[m]["persons"].update(active)

    summary = {
        "file": os.path.basename(path),
        "frames": n,
        "fps": fps,
        "duration_s": round(n * sec_per_frame, 1),
        "persons_total": tracker.next_id,
        "minutes": {str(m): {"activity_pct": round(
            100 * d["active_frames"] / d["total_frames"], 1),
            "persons_seen": len(d["persons"])}
            for m, d in sorted(minutes.items())},
    }
    with open(jsonl_path, "a") as f:
        f.write(json.dumps(summary) + "\n")
    return summary, minutes, tracker


# ------------------------------------------------------------------ report --

def html_report(summary, minutes, tracker, out_path):
    now = datetime.datetime.now().strftime("%Y-%m-%d %H:%M")
    rows = []
    for m, d in sorted(minutes.items()):
        pct = 100 * d["active_frames"] / d["total_frames"]
        bar = "█" * int(pct / 5)
        rows.append(
            f"<tr><td>{m // 60:02d}:{m % 60:02d}</td>"
            f"<td>{pct:5.1f}%</td><td class='bar'>{bar}</td>"
            f"<td>{len(d['persons'])}</td></tr>")
    persons = []
    for tid, t in sorted(tracker.tracks.items()):
        dur = (t.get("end", t["last_frame"]) - t["start"]) / summary["fps"]
        persons.append(f"<li>Person #{tid}: {t['frames']} Aktiv-Frames, "
                       f"erstes Sehen bei Frame {t['start']} "
                       f"(~{dur:.0f}s aktiv)</li>")
    html = f"""<!DOCTYPE html><html><head><meta charset="utf-8">
<title>Sleep analysis: {summary['file']}</title>
<style>
 body{{font-family:system-ui,sans-serif;background:#0b0e14;color:#e9edf4;
      margin:2rem;}}
 table{{border-collapse:collapse}} td,th{{padding:2px 10px;
      border-bottom:1px solid #2a3040;text-align:left}}
 .bar{{color:#4cc2ff;font-family:monospace;white-space:pre}}
 .caveat{{background:#2a3040;border-radius:8px;padding:1rem;
      max-width:60ch;font-size:13px}}
</style></head><body>
<h1>Nacht-Analyse: {summary['file']}</h1>
<p>erstellt {now} · {summary['duration_s']}s bei {summary['fps']} fps ·
<b>{summary['persons_total']}</b> erkannte Personen-Spuren</p>
<h2>Personen</h2><ul>{''.join(persons) or '<li>keine Bewegung erkannt</li>'}</ul>
<h2>Aktivität pro Minute</h2>
<table><tr><th>Zeit</th><th>Aktiv</th><th></th><th>Personen</th></tr>
{''.join(rows)}</table>
<div class="caveat"><b>Genauigkeit (ehrlich):</b> Motion-Blob-Tracking, kein
ML. Eine Person kann 2 Spuren erzeugen, zwei Personen können verschmelzen.
Stillliegen wird als "inaktiv" gewertet (korrekt), die Personenzahl zu einem
Zeitpunkt ist eine Schätzung. Ergebnisse sind indikativ
(Schlaf-/Ruhe-Trend), nicht medizinisch. IR-Nachtaufnahmen funktionieren am
besten.</div>
</body></html>"""
    with open(out_path, "w") as f:
        f.write(html)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("video", help="recording (mkv/mp4 from scripts/record.sh)")
    ap.add_argument("--fps", type=float, default=0.5,
                    help="analysis frames per second (default 0.5)")
    ap.add_argument("--thresh", type=float, default=12.0,
                    help="motion threshold 0-255 (default 12)")
    ap.add_argument("--min-area", type=int, default=40,
                    help="min blob area in px @ analysis width (default 40)")
    ap.add_argument("--width", type=int, default=320,
                    help="analysis frame width (default 320)")
    ap.add_argument("--out", default=None, help="HTML report path")
    ap.add_argument("--jsonl", default=None, help="JSONL summary append path")
    args = ap.parse_args()

    if not os.path.exists(args.video):
        sys.exit(f"ERROR: {args.video} not found")
    root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    out_html = args.out or os.path.join(
        root, "data", "analysis",
        "report-" + datetime.datetime.now().strftime("%Y%m%d-%H%M") + ".html")
    jsonl = args.jsonl or os.path.join(root, "data", "analysis", "analysis.jsonl")
    for p in (out_html, jsonl):
        d = os.path.dirname(os.path.abspath(p))
        os.makedirs(d, exist_ok=True)

    print(f"analyzing {args.video} ...", file=sys.stderr)
    summary, minutes, tracker = analyze(
        args.video, args.fps, args.thresh, args.min_area, args.width, jsonl)
    html_report(summary, minutes, tracker, out_html)
    print(json.dumps(summary, indent=2))
    print("report: " + out_html, file=sys.stderr)


if __name__ == "__main__":
    main()
