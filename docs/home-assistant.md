# Home Assistant integration

```mermaid
flowchart LR
    CAM["📷 camera"] --> BR["vtech-bridge"]
    BR -->|"RTSP (loopback)"| RT["go2rtc :18554"]
    RT -->|"ffmpeg camera platform"| HA["🏠 Home Assistant"]
    BR -->|"EVENT log lines"| TL["telemetry.py"]
    TL -.->|"MQTT JSON"| MQ["broker"]
    MQ -->|"mqtt sensor / event triggers"| HA
```

No custom component needed — the two standard integrations cover everything:

## 1. Camera (RTSP)

If Home Assistant runs on the same PC, the loopback RTSP export is reachable
via `host.docker.internal` (Docker) or directly (native install):

```yaml
# configuration.yaml
camera:
  - platform: ffmpeg
    name: VTech Baby
    input: -rtsp_transport tcp -i rtsp://127.0.0.1:18554/vtech_baby
```

or with the generic RTSP/camera flow (UI: Settings → Devices → Add
integration → "RTSP"/"Generic camera"), URL `rtsp://<pc-ip>:18554/vtech_baby`
(requires the LAN-bind from `docs/rtsp.md`).

## 2. Sensors & events (MQTT)

Run any MQTT broker (e.g. the official Home Assistant add-on or
`docker run -p 1883:1883 eclipse-mosquitto`), then point the telemetry
collector at it:

```bash
# in private/camera-credentials.env (mode 600, never committed):
VTECH_MQTT_URL=mqtt://127.0.0.1:1883
VTECH_MQTT_TOPIC=vtech/telemetry
VTECH_MQTT_TOPIC_EVENTS=vtech/events
```

Restart the stack. Every sample arrives as JSON:

```json
{"tempC": 240, "tempF": 75, "track": -1, "timer": 1800,
 "sound_sens": 3, "volume": 3, "motion_sens": 75, "ts": "2025-…"}
```

(`tempC`/`tempF` are camera-raw: °C × 10.)

HA `configuration.yaml`:

```yaml
mqtt:
  sensor:
    - name: "Baby room temperature"
      state_topic: "vtech/telemetry"
      unit_of_measurement: "°C"
      device_class: temperature
      value_template: "{{ (value_json.tempC / 10) | round(1) }}"
    - name: "Baby motion sensitivity"
      state_topic: "vtech/telemetry"
      value_template: "{{ value_json.motion_sens }}"
```

Event triggers (motion/sound) work automatically **as soon as the bridge logs
`[bridge] EVENT …` lines** — see `TODO.md`; the plumbing (collector → MQTT →
HA) is already in place and dormant until then.

## 3. Talk (two-way audio)

Not available in HA (needs the browser AudioWorklet uplink). Control the
camera from HA via the relay is also not recommended — use the local webview.