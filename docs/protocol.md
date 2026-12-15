# Protocol Notes (reverse engineered)

Personal research notes for the VTech RM2751 / Baby Pro ecosystem.
Everything here was derived from the vendor app running against our own
device on our own network.

## Transport

- The camera is only reachable through VTech's **TUTK** (Realtek-based)
  cloud/P2P stack. The handset and app never talk LAN-direct; the PC is on
  a different subnet than the camera's private 192.168.30.x AP, so relay
  mode is mandatory.
- Session: TUTK connect (UID + authkey) → X25519 key agreement → IOTC
  channels. AV media rides on IOTC service channels.
- The legacy 2022 SDK (`com.cams.vtech.mvb` APK, unpacked libs) is the set
  that actually works; the newer DexGuard-packed libs from the current APK
  cannot even be `dlopen`ed, and their connect struct differs (0x98 vs
  20-byte legacy layout — the bridge retries with the legacy layout on
  `-46`).

```mermaid
sequenceDiagram
    autonumber
    participant X as vtech-bridge
    participant T as ☁️ TUTK cloud
    participant C as 📷 camera

    X->>T: TUTK connect (UID + authkey)
    Note over X: legacy 20-byte struct,<br/>retry 0x98 struct on rc=-46
    X->>T: X25519 key agreement
    T->>C: relay channel setup
    Note over X,C: AV serv dialed with uid="" and<br/>EMPTY password (device pwd → -20011)
    X->>C: register 8 native callbacks<br/>(NULL → -20041, VTECH_TALK_NOAUTH=1)
    C-->>X: connect-sync burst (0x32b, 0x74c, 0x7a5,<br/>0x7b1, 0x734, 0x7d7, 0x736)
    C-->>X: AV stream + IOCtrl pushes
```

## Video / audio downlink

- Camera dials the AV serv channel with `uid=""` and an **empty** password
  (supplying the device password causes `-20011` timeouts).
- NULL callbacks are rejected (`-20041`); 8 native callbacks must be
  registered (bypassed with `VTECH_TALK_NOAUTH=1`).
- Frames arrive H.264 + G.711µ; the bridge decrypts and muxes MPEG-TS.

## Talk uplink (browser mic → camera speaker)

<p align="center">
  <img src="images/talk-path.svg" alt="Talk uplink chain: mic, AudioWorklet, talk-relay, bridge encoder, TUTK, camera speaker" width="900">
</p>

Sequence that works (matches the Baby Pro app):

```mermaid
sequenceDiagram
    autonumber
    participant X as bridge talk thread
    participant C as 📷 camera

    X->>C: open fresh IOTC channel
    X->>C: IOCtrl 0x350 SPEAKERSTART + free ch idx<br/>(exactly ONCE — a second breaks the session)
    X->>C: avServStartEx(ch=1) → 1
    loop mic frames
        X->>X: AUDIO_ENC_Encode(handle, in, 160 B)
        X->>C: avSendAudioData(servIndex, SFrameInfo + payload)
    end
    alt rc = -20006
        X->>C: serv_reset(idx, 1, 30)
        X->>C: resume avSendAudioData
    end
```

1. Open a **fresh IOTC channel** for talk.
2. Send **IOCtrl `0x350` (SPEAKERSTART)** exactly **once**, with a free
   channel index — a second `0x350` breaks the session.
3. `avServStartEx(ch=1)` → returns 1.
4. Push encoded mic frames: `avSendAudioData(servIndex, ...)`.

Audio format:

- Codec negotiated by the camera (0x32b answered codec=138; bridge
  defaults `VTECH_TALK_CODEC=141`), 8 kHz mono.
- Encoder: `AUDIO_ENC_*` from `libMediaConvert.so` —
  `AUDIO_ENC_Init(codec, rate, ch, mode)` returns the handle directly;
  `AUDIO_ENC_Encode(handle, in, in_len, out)` is 4-arg (verified via
  disassembly). Frames: 20 ms / 160 B, A-law.
- SFrameInfo: 16-byte header, layout matches the app. Uplink is
  unencrypted.
- On `rc=-20006` the session needs `serv_reset(idx, 1, 30)` recovery.

## Camera control IOCTRs

| IOCtrl | Payload | Effect |
|---|---|---|
| `0x7a2` | 0–3 | night light off / yellow / orange / red (classic; values ≥4 are no-ops) |
| `0x7d4` | 8 B `{0x20, R, G, B, 0,0,0,0}` | new-family night light RGB color (live-verified on RM2751: red, green) |
| `0x7c8` | 2 B `{1, level}` | night light brightness (live-verified: dims the light) |
| `0x7cc` | 2 B | night light timer (enable + minutes) |
| `0x7d4` | 8 B `{byte,0,0,0,0,0,0,0}` | night light pattern probe (experimental; pattern first-byte unknown) |
| `0x3a2` | 16 B `{16, 1, offset_min, 0}` | timezone SET probe (experimental; app only GETs `0x3a0`) |
| `0x715` | 0/1/2 | night vision auto / IR on / off |
| `0x735` | 0–9 | play lullaby track (0 = play all; ack via `0x736`) |
| `0x735` | -1 | stop lullaby (sent automatically after handshake so a handset- or timer-started lullaby is killed) |
| `0x731` | – | consolidated params SET (24 B): lullaby timer + speaker volume via read-modify-write of the `0x733` GET (9×int32: tempC, track, tempF, timer s, sound sens, volume, motion sens, opaque, flag) |
| `0x711` | – | online status LED: 8 B, int@4 = 1 off / 0 on (GET `0x709`→`0x710`) |
| `0x727` | – | daylight saving on/off: 8 B {0, on/off} (GET `0x729`→`0x730`; timezone `0x3a0`) |
| `0x7a6` | – | motion detection: 12 B {sens 0/25/50/75, record flag, 0} (GET `0x7a4`→`0x7a5`) |
| `0x7b2` | – | sound detection: 16 B {on/off} (GET `0x7b0`→`0x7b1`) |
| `0x74d` | – | temperature alert: 12 B {enable, max, min} in 0.1 °C (GET `0x74b`→`0x74c`) |
| `0x320` | – | video quality: 8 B, byte@4 = 1 (720p) / 2 (1080p) (GET `0x322`→`0x323`) |
| `0x32b` | – | codec query (camera answered 138) |

The `0x7d4`/`0x7c8`/`0x7cc` shapes were recovered from Baby Pro app
smali (baksmali) and Kasoo's `35-other-model-opcodes.md`. This RM2751
firmware honors the `0x7d4` RGB and on/off and the `0x7c8` brightness
(live-tested); `0x7cc` (timer) is still unverified. The `0x7d4`
pattern first byte and the `0x3a2` timezone-SET shape are guesses: the
app's pattern payloads are hidden behind control-flow flattening and the
app never SETs timezone at all (only `0x3a0` GET) — both need live
verification (`nlpattern <byte>`, `tz <offset_min>`; ACKs logged to the
bridge stderr).

### Ctrl commands (talk-ctrl FIFO / relay `/ctrl`)

`night <0-3>`, `nv <0|1|2>`, `lullaby <0-9>`, `lullabystop`,
`nightrgb R G B`, `nlnew <0|1>`, `nlbright <0|1> <lvl>`,
`nltimer <0|1> <mins>`, `nlpattern <0-255>` (experimental),
`tz <offset_min>` (experimental, -840..840),
`vol <0-5>`, `lulltimer <0|15|30|45|60>`,
`led <0|1>` (0 = on), `dst <0|1>`, `motion <0|25|50|75> <rec>`,
`sound <0|1>`, `tempdet <0|1> <maxC10> <minC10>`, `quality <1|2>`,
`get <params|led|motion|sound|temp|quality|daynight|night|dst|tz>`
(reads are logged to the bridge stderr / docker logs),
`raw <hexop> <hexpl>` (generic probe, payload ≤64 B), `start`, `stop`.

## Telemetry (0x734 params read)

```mermaid
flowchart LR
    CAM["📷 camera"] -->|"IOCtrl pushes"| EP["event pump thread<br/>(sole avRecvIOCtrl owner)"]
    EP -->|"0x1fff motion/sound/temp<br/>0x738 temp · 0x7ac state · 0x785 daynight"| LOG["stderr: [bridge] EVENT …"]
    EP -->|"everything else"| Q[("queue")]
    Q --> W["wait_ioctl / talk drains"]
    LOG --> T["telemetry.py (tails docker logs)"]
    T --> E[("data/events.jsonl")]
    T --> P[("data/telemetry/telemetry.jsonl")]
    T -.->|"optional"| M["MQTT<br/>vtech/events · vtech/telemetry"]
    T --> R["talk-relay /events /telemetry"]
    R --> W2["webview 🔔 + charts"]
    T --> A["automations.py (rules.json)"]
```

`get params` triggers a `0x734` read; the bridge logs the decoded values:

```
talk: params: tempC=240 tempF=75 track=-1 timer=1800s sound_sens=3 volume=3 motion_sens=75
```

`src/relay/telemetry.py` polls this via the ctrl FIFO every N seconds,
parses the bridge log line from `docker logs -t vtech-bridge` (dedup by
log timestamp), appends to `data/telemetry/telemetry.jsonl` and optionally
publishes JSON to MQTT (`VTECH_MQTT_URL`, topic `VTECH_MQTT_TOPIC`,
default `vtech/telemetry`). `tempC`/`tempF` are camera-raw (°C × 10).
The webview reads `http://127.0.0.1:8091/telemetry?limit=N` (served by
talk-relay) and charts temperature; `GET /health` on the relay reports
daemon liveness.

The bridge runs a dedicated event-pump thread as the exclusive owner of
`avRecvIOCtrl`: it logs unsolicited IOCtrl pushes to stderr as
`[bridge] EVENT …` lines — `0x1fff` → `motion`/`sound`/`temp_high`/
`temp_low` (codes per kasoo kit), `0x7ac` → `state subtype=… value=…`,
`0x738` → `temp tempC=… tempF=… state=…`, `0x785` → `daynight night=…` —
and queues everything else for the talk/control paths (`wait_ioctl` and
the talk-session drains pop from that queue, so nothing is lost).
`telemetry.py` tails those lines into `data/events.jsonl` and publishes
them to MQTT (`vtech/events`). The relay serves `GET /events?limit=N`
(`{total, events:[{i, ts, raw}]}` with absolute line indices) and the
webview polls it to raise Firefox desktop notifications for new
motion/sound/temp events (opt-in bell button). Automations
(`src/relay/automations.py`) use the same events plus plain time rules
(`automations/rules.json`, example in `rules.example.json`).

Music through the camera speaker: the only writable audio path is the talk
uplink, so the relay embeds a `MusicPlayer` — `POST /music/start` with
`{"url": …}` (decoded via `yt-dlp | ffmpeg`) or `{"file": …}` (ffmpeg),
`POST /music/upload?name=…` stores files into `data/music/`, `POST
/music/stop` and `GET /music/status` control/query it. The player opens its
own talk session, pumps s16le 8 kHz mono into the talk-pcm fifo at realtime
pace and gives up after ~3 s without a fifo reader. While it is active the
relay rejects mic `/pcm` and `/start`/`/stop` with 409 so mic and music
cannot interleave; the webview disables Talk accordingly. Quality is
telephone-grade (8 kHz mono) and YouTube extraction is a grey area
regarding ToS — local files give the best results.

## Tooling used

- `readelf --use-dynamic` + custom symbol/disasm helpers for the legacy
  section-header-less ELF libs.
- Reference opcode docs: [Kasoo/vtech_baby](https://github.com/Kasoo/vtech_baby)
  LAN kit (Apache-2.0) — `0x7a2`, `0x735`, `0x715`, `talkback()` frame
  flags.
- Speaker sanity check: IOCtrl melody playback (temporary test feature,
  since removed).

> Proprietary VTech/Cams SDK libraries from the Baby Pro APK are used at
> runtime on the author's own device but are intentionally **not** part of
> this repository. See the README credits section.
