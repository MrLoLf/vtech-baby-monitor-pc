#!/usr/bin/env python3
"""Telemetry collector: polls the camera via the bridge ctrl fifo and stores
temperature/sensor readings as JSONL for the webview chart, MQTT and the
sleep/automation tools.

How it works (zero changes to the bridge binary):
  1. Every VTECH_TELEM_INTERVAL seconds, write "get params" into the talk-ctrl
     fifo. The bridge answers with an IOCtrl GET 0x733 and logs a line like
         [bridge] talk: params: tempC=240 tempF=... track=-1 timer=1800s
                 sound_sens=3 volume=3 motion_sens=75
     to stderr (visible in `docker logs vtech-bridge`).
  2. Parse new "talk: params:" lines out of the docker logs (timestamped with
     `docker logs -t`, deduplicated by log timestamp) and append one JSON
     sample per line to <data>/telemetry/telemetry.jsonl.
  3. If VTECH_MQTT_URL is set, publish every sample to VTECH_MQTT_TOPIC
     (default "vtech/telemetry"). Bridge "EVENT" log lines (motion/sound
     notifications, when present) are appended to <data>/events.jsonl and
     published to VTECH_MQTT_TOPIC_EVENTS (default "vtech/events").

Env:
  TALK_DIR            fifo dir (default <repo>/talk)
  VTECH_DATA_DIR      data dir   (default <repo>/data)
  VTECH_TELEM_INTERVAL  poll seconds (default 60)
  VTECH_MQTT_URL      e.g. mqtt://127.0.0.1:1883 (unset = MQTT disabled)
  VTECH_MQTT_TOPIC    default vtech/telemetry
  VTECH_MQTT_TOPIC_EVENTS  default vtech/events
"""
import json
import os
import re
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
try:
    from mqtt_client import MqttClient
except ImportError:
    MqttClient = None

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TALK_DIR = os.environ.get("TALK_DIR", os.path.join(ROOT, "talk"))
CTRL = os.path.join(TALK_DIR, "talk-ctrl")
DATA_DIR = os.environ.get("VTECH_DATA_DIR", os.path.join(ROOT, "data"))
TELEM_DIR = os.path.join(DATA_DIR, "telemetry")
INTERVAL = int(os.environ.get("VTECH_TELEM_INTERVAL", "60"))
MQTT_URL = os.environ.get("VTECH_MQTT_URL", "")
MQTT_TOPIC = os.environ.get("VTECH_MQTT_TOPIC", "vtech/telemetry")
MQTT_TOPIC_EVENTS = os.environ.get("VTECH_MQTT_TOPIC_EVENTS", "vtech/events")
BRIDGE_CONTAINER = os.environ.get("VTECH_BRIDGE_CONTAINER", "vtech-bridge")

PARAMS_RE = re.compile(
    r"talk: params: tempC=(?P<tempC>-?\d+) tempF=(?P<tempF>-?\d+) "
    r"track=(?P<track>-?\d+) timer=(?P<timer>\d+)s sound_sens=(?P<sound_sens>\d+) "
    r"volume=(?P<volume>\d+) motion_sens=(?P<motion_sens>\d+)"
)
EVENT_RE = re.compile(r"\[bridge\] EVENT (?P<rest>.*)")


def log(msg):
    sys.stderr.write("[telemetry] " + msg + "\n")
    sys.stderr.flush()


def write_ctrl(cmd):
    """Fire-and-forget ctrl write; ENXIO (no bridge reader) is not an error."""
    try:
        fd = os.open(CTRL, os.O_WRONLY | os.O_NONBLOCK)
        try:
            os.write(fd, (cmd + "\n").encode())
        finally:
            os.close(fd)
        return True
    except OSError:
        return False


def docker_logs_since(since_iso):
    """Return timestamped log lines newer than since_iso (RFC3339)."""
    try:
        out = subprocess.run(
            ["docker", "logs", "-t", "--since", since_iso, BRIDGE_CONTAINER],
            capture_output=True, text=True, timeout=15,
        )
    except (OSError, subprocess.TimeoutExpired):
        return []
    lines = []
    for line in (out.stdout + out.stderr).splitlines():
        # docker logs -t prefixes "<RFC3339ns> " and, on some versions, a
        # second (monotonic) timestamp before the message.
        ts, _, rest = line.partition(" ")
        if not ts.startswith("20"):
            continue
        if re.match(r"^\S+T\S+", rest):
            rest = rest.partition(" ")[2]
        lines.append((ts, rest))
    return lines


def parse_log_line(ts, line):
    """Extract (sample, event) from one docker log line; either may be None.
    sample = {"tempC": int, ..., "ts": ts}, event = {"ts": ts, "raw": str}."""
    sample = event = None
    m = PARAMS_RE.search(line)
    if m:
        sample = {k: int(v) for k, v in m.groupdict().items()}
        sample["ts"] = ts
    ev = EVENT_RE.search(line)
    if ev:
        event = {"ts": ts, "raw": ev.group("rest").strip()}
    return sample, event


def main():
    os.makedirs(TELEM_DIR, exist_ok=True)
    telem_path = os.path.join(TELEM_DIR, "telemetry.jsonl")
    events_path = os.path.join(DATA_DIR, "events.jsonl")

    mqtt = None
    if MQTT_URL:
        if MqttClient is None:
            log("mqtt_client.py not importable - MQTT disabled")
        else:
            try:
                mqtt = MqttClient(MQTT_URL)
                mqtt.connect()
                log("mqtt connected: " + MQTT_URL.rsplit("@", 1)[-1])
            except Exception as e:
                log(f"mqtt connect failed ({e}); will retry")
                mqtt = None

    last_ts = ""  # dedup: only consume log lines newer than this
    write_ctrl("get params")  # prime the first sample immediately
    while True:
        time.sleep(INTERVAL)
        if not write_ctrl("get params"):
            continue  # bridge/talk fifo not available; try again next cycle
        # Give the bridge a moment to answer (wait_ioctl drains up to 2 s).
        time.sleep(3)
        since = last_ts or _iso_minus(INTERVAL + 10)
        new_samples = 0
        for ts, line in docker_logs_since(since):
            if ts <= last_ts:
                continue
            last_ts = ts
            sample, event = parse_log_line(ts, line)
            if sample:
                with open(telem_path, "a") as f:
                    f.write(json.dumps(sample) + "\n")
                new_samples += 1
                if mqtt is not None:
                    _mqtt_publish(mqtt, MQTT_TOPIC, sample)
                log(f"sample tempC={sample['tempC']} (total file rows kept)")
            if event:
                with open(events_path, "a") as f:
                    f.write(json.dumps(event) + "\n")
                if mqtt is not None:
                    _mqtt_publish(mqtt, MQTT_TOPIC_EVENTS, event)
                log("event: " + event["raw"])
        if mqtt is not None:
            try:
                mqtt.maybe_ping()
            except Exception as e:
                log(f"mqtt ping failed ({e}); reconnecting")
                try:
                    mqtt.connect()
                except Exception:
                    mqtt = None


def _mqtt_publish(mqtt, topic, obj):
    try:
        mqtt.publish(topic, json.dumps(obj).encode())
    except Exception as e:
        log(f"mqtt publish failed ({e})")


def _iso_minus(seconds):
    return time.strftime("%Y-%m-%dT%H:%M:%S%z", time.localtime(time.time() - seconds))


if __name__ == "__main__":
    main()
