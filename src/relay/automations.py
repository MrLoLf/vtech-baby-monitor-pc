#!/usr/bin/env python3
"""Automation engine: rules (JSON) -> camera ctrl commands.

Rule file: <repo>/automations/rules.json (see automations/rules.example.json).

Two trigger kinds:
  schedule  {"time": "21:30", "cmd": "nlnew 0", "days": ["mon",...optional]}
            Fires once per day when local time matches (minute resolution,
            90 s fire-window so a daemon restart doesn't double-fire).
  event     {"event": "motion", "cmd": "...", "within_sec": 30,
             "cooldown_sec": 300}
            Fires when a matching event shows up in <data>/events.jsonl.
            NOTE: the bridge does not (yet) emit motion/sound EVENT lines -
            see TODO.md. The wiring is in place; events arrive automatically
            once the bridge logs "[bridge] EVENT ..." lines.

Commands go through the same talk-ctrl fifo as the web UI (whitelist is NOT
applied here - the rules file is trusted local config).
"""
import json
import os
import re
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TALK_DIR = os.environ.get("TALK_DIR", os.path.join(ROOT, "talk"))
CTRL = os.path.join(TALK_DIR, "talk-ctrl")
DATA_DIR = os.environ.get("VTECH_DATA_DIR", os.path.join(ROOT, "data"))
EVENTS_PATH = os.path.join(DATA_DIR, "events.jsonl")
RULES_PATH = os.environ.get(
    "VTECH_RULES_FILE", os.path.join(ROOT, "automations", "rules.json")
)
TICK = int(os.environ.get("VTECH_AUTOMATIONS_TICK", "15"))

CMD_RE = re.compile(r"^[a-z0-9]+(?: [A-Za-z0-9_.:-]+){0,5}$")


def log(msg):
    sys.stderr.write("[automations] " + msg + "\n")
    sys.stderr.flush()


def write_ctrl(cmd):
    try:
        fd = os.open(CTRL, os.O_WRONLY | os.O_NONBLOCK)
        try:
            os.write(fd, (cmd + "\n").encode())
        finally:
            os.close(fd)
        return True
    except OSError as e:
        log(f"ctrl write failed ({e}); camera offline?")
        return False


def load_rules():
    try:
        with open(RULES_PATH) as f:
            data = json.load(f)
        return data.get("rules", [])
    except FileNotFoundError:
        return []
    except (ValueError, OSError) as e:
        log(f"bad rules file: {e}")
        return []


def fire_schedule(rules, now, hm, dow, last_fire, write=None):
    """Schedule triggers due at local time hm/day-of-week dow. Returns the
    list of fired commands. `last_fire` maps rule index -> last fire time."""
    write = write or write_ctrl
    fired = []
    for i, r in enumerate(rules):
        if not r.get("enabled", True):
            continue
        cmd = r.get("cmd", "")
        if not CMD_RE.match(cmd):
            continue
        if r.get("time") != hm or "event" in r:
            continue
        days = r.get("days")
        if days and dow.lower() not in [d.lower() for d in days]:
            continue
        if now - last_fire.get(i, 0) < 90:
            continue  # already fired this minute
        last_fire[i] = now
        if write(cmd):
            log(f"scheduled '{r.get('name', i)}' -> {cmd}")
            fired.append(cmd)
    return fired


def fire_events(rules, chunk, last_fire, now=None, write=None):
    """Event triggers for raw events.jsonl lines (`chunk`). Returns the list
    of fired commands. `last_fire` maps ("e", rule index) -> last fire time."""
    write = write or write_ctrl
    now = time.time() if now is None else now
    fired = []
    for line in chunk.splitlines():
        try:
            ev = json.loads(line)
        except ValueError:
            continue
        kind = ev.get("event") or _guess_event(ev.get("raw", ""))
        for i, r in enumerate(rules):
            if not r.get("enabled", True) or r.get("event") != kind:
                continue
            cd = int(r.get("cooldown_sec", 300))
            if now - last_fire.get(("e", i), 0) < cd:
                continue
            cmd = r.get("cmd", "")
            if not CMD_RE.match(cmd):
                continue
            last_fire[("e", i)] = now
            if write(cmd):
                log(f"event '{kind}' -> {cmd}")
                fired.append(cmd)
    return fired


def main():
    log(f"watching {RULES_PATH}")
    last_fire = {}       # rule index -> time of last fire
    last_event_pos = 0   # byte offset into events.jsonl
    rules_mtime = 0.0
    rules = []
    while True:
        time.sleep(TICK)
        try:
            mt = os.path.getmtime(RULES_PATH)
            if mt != rules_mtime:
                rules_mtime = mt
                rules = load_rules()
                log(f"loaded {len(rules)} rules")
        except OSError:
            pass

        now = time.time()
        hm = time.strftime("%H:%M", time.localtime(now))
        dow = time.strftime("%a").lower()
        fire_schedule(rules, now, hm, dow, last_fire)

        # --- event file tail ---
        try:
            size = os.path.getsize(EVENTS_PATH)
            if size < last_event_pos:
                last_event_pos = 0  # file rotated/truncated
            if size != last_event_pos:
                with open(EVENTS_PATH) as f:
                    f.seek(last_event_pos)
                    chunk = f.read()
                    last_event_pos = f.tell()
                fire_events(rules, chunk, last_fire)
        except FileNotFoundError:
            pass


def _guess_event(raw):
    raw = raw.lower()
    if "motion" in raw:
        return "motion"
    if "sound" in raw or "noise" in raw or "cry" in raw:
        return "sound"
    return None


if __name__ == "__main__":
    main()
