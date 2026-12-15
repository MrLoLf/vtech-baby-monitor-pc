# VTech Baby Monitor on PC

Watch your **VTech RM2751 (Baby Pro)** camera in any browser on your PC —
live video + sound, two-way talk, and remote camera settings — without the
baby-unit handset and without the mobile app. Everything runs locally on
your own machine; no third-party cloud services besides VTech's own
(TUTK) relay that the camera already talks to.

> **Scope:** this is a personal, single-user project for your own device.
> It uses the camera credentials you recover from your own VTech Baby Pro
> account. Never commit them.

> 🤖 **AI disclosure:** this project was written **100% by an AI**
> (Qwen4 35B A3B, run via the OpenCode agent) — all source code, scripts,
> documentation and reverse-engineering tooling in this repository, with no
> hand-written human code. The hardware (VTech RM2751 camera), the VTech
> cloud/app, and the referenced third-party projects are of course not AI.

<p align="center">
  <img src="docs/images/webview.jpg" alt="Webview with live baby camera feed" width="700">
</p>

## Features

- 🎥 **Live 1080p H.264 video + audio** in Firefox via a local webview
  (WebRTC through [go2rtc](https://github.com/AlexxIT/go2rtc))
- 🎙️ **Two-way talk** — browser microphone → camera speaker (reverse
  engineered uplink protocol, see [docs/protocol.md](docs/protocol.md))
- 💡 **Remote settings** — night light color (RGB/brightness), night-vision
  mode, lullaby track/volume/timer, LED, sensitivity, temperature alert,
  video quality — full app parity
- ⏺️ **Recordings & snapshots** — `scripts/record.sh` / `scripts/snapshot.sh`
  stream-copy from a local RTSP export (`rtsp://127.0.0.1:18554/vtech_baby`),
  see [docs/rtsp.md](docs/rtsp.md)
- 📈 **Telemetry** — temperature/sensor history as a chart in the webview,
  JSONL log, optional MQTT publishing; 🔁 **automations** (scheduled +
  event-based rules) in `automations/rules.json`
- 🎵 **Custom lullabies & music** — play your own audio files or a YouTube
  URL through the camera speaker (webview panel or `scripts/lullaby-file.py`;
  8 kHz mono uplink — Spotify/Amazon don't work due to DRM)
- 🌙 **Sleep analysis** — multi-person motion tracking over recordings with
  a nightly HTML report (`src/analysis/sleep_analysis.py`)
- 🏠 **Home Assistant** — standard RTSP camera + MQTT sensors, no custom
  component, see [docs/home-assistant.md](docs/home-assistant.md)
- 📱 **Installable as a PWA** — manifest + offline app shell
- 🔒 **Local only** — every service binds to `127.0.0.1`; nothing is
  exposed to the LAN or internet
- 🚀 **Runs unattended** — systemd user services + Docker restart policy;
  autostarts on boot without a login session

## Architecture (short version)

<p align="center">
  <a href="docs/architecture.md"><img src="docs/images/architecture.svg" alt="Architecture overview: PC components, docker container, TUTK cloud and camera" width="900"></a>
</p>

```mermaid
flowchart LR
    UI["Firefox webview :8090<br/>video · talk · settings"]
    TR["talk-relay :8091<br/>whitelisted /pcm /ctrl"]
    F[("talk fifos")]
    subgraph D["docker vtech-bridge"]
        G["go2rtc<br/>:1984 · :8555 · :18554"]
        B["vtech-bridge<br/>ARM64/bionic via qemu"]
    end
    CL["☁️ VTech TUTK cloud"]
    CAM["📷 RM2751 camera"]

    UI -->|"WebRTC video+audio"| G
    G -->|"exec: MPEG-TS"| B
    UI -->|"POST /pcm · /ctrl"| TR --> F -->|"bind mount"| B
    B <-->|"TUTK P2P relay"| CL <--> CAM
```

Full diagrams (video/talk/settings sequence flows) and component details:
[docs/architecture.md](docs/architecture.md)

## Quick start

```bash
# 1. prerequisites: Docker (+ qemu binfmt for arm64), python3, systemd, Android NDK
#    see docs/setup.md for details

# 2. put your camera credentials in place (never commit these!)
cp private/camera-credentials.env.example private/camera-credentials.env
chmod 600 private/camera-credentials.env   # edit the values

# 3. install autostart services (once)
scripts/install-services.sh

# 4. build the bridge image (once, or after code changes)
scripts/build.sh

# 5. start / stop / status
scripts/start.sh
scripts/status.sh
scripts/stop.sh
```

Then open **http://127.0.0.1:8090/index.html** in Firefox.

> **Windows users:** see [docs/windows.md](docs/windows.md) — the stack runs
> under WSL2 (Docker Desktop + systemd optional; the start/stop scripts fall
> back to background processes without systemd).

## Repository layout

```
scripts/       start/stop/status/build/install + record/snapshot/lullaby tools
src/
  bridge/      Go+cgo bridge executable source + Docker build context
               (fork of Termina1/vtech-vm901-home-assistant, heavily modified:
               custom TUTK connect, talk uplink, camera control IOCTRs)
  webview/     browser UI (video, talk, settings, temperature chart) + PWA
  relay/       talk-relay.py (browser → bridge fifos), telemetry.py
               (sensor collector), automations.py (rule engine),
               mqtt_client.py (dependency-free MQTT publisher)
  analysis/    sleep_analysis.py — multi-person motion analysis for recordings
  tools/       Baby Pro cloud credential recovery helper, icon generator
automations/   rules.json (+ rules.example.json) — scheduled/event rules
deploy/
  systemd/     user service units (webview, talk-relay, telemetry, automations)
docs/
  architecture.md       component diagram + data flows
  protocol.md           reverse-engineered TUTK/talk protocol notes
  setup.md              full installation guide
  rtsp.md               RTSP export, recordings, LAN-bind
  home-assistant.md     HA integration via RTSP + MQTT
  windows.md            WSL2 setup
recordings/    recordings from record.sh (gitignored)
snapshots/     snapshots from snapshot.sh (gitignored)
data/          telemetry/events/analysis output (gitignored)
private/       credentials, license key, extracted SDK libs (gitignored)
bionic-rootfs/ Android bionic chroot used to build/run the bridge (gitignored)
archive/       RE work-in-progress material, APKs, reference repos (gitignored)
```

## Credits, licenses & third-party material

This project is built on the work of others — all components keep their
own licenses:

| Component | Source | License | Role here |
|---|---|---|---|
| Bridge base | [Termina1/vtech-vm901-home-assistant](https://github.com/Termina1/vtech-vm901-home-assistant) | MIT | Go+cgo TUTK bridge (heavily modified fork, see `src/bridge/`) |
| WebRTC serving | [go2rtc](https://github.com/AlexxIT/go2rtc) | MIT | serves H.264/AAC to the browser |
| Protocol research | [Kasoo/vtech_baby](https://github.com/Kasoo/vtech_baby) | Apache-2.0 | LAN-kit opcode docs (`0x7a2`, `0x735`, `0x715`, talkback frame format) |
| Prior art | [JonGilmore/vtech-baby-pro-bridge](https://github.com/JonGilmore/vtech-baby-pro-bridge), [rinosaur681/vtech-baby-pro-bridge](https://github.com/rinosaur681/vtech-baby-pro-bridge) | – | credential-recovery scripting references |

**Not distributed (proprietary, required from your own device/app):**

- VTech/Cams TUTK SDK libraries (`libTUTKGlobalAPIs.so`, `libIOTCAPIs.so`,
  `libAVAPIs.so`, `libMediaConvert.so`, `libsecrets.so`) — extracted from
  the VTech Baby Pro APK for interoperability with your own camera; they
  are **not** part of this repository and must not be redistributed.
- The Baby Pro APK/XAPK and Android system images.
- Your camera credentials, QR-code authkey and license key.

`libsodium` (ISC) is only used as a build-time dependency of the extracted
SDK libs and is likewise not redistributed here.

This repository's own code: MIT (see [LICENSE](LICENSE)). See also
`src/bridge/NOTICE.md` and `src/bridge/THIRD_PARTY_NOTICES.md` for the
upstream fork's notices.

VTech, Baby Care and RM2751 are trademarks of VTech Electronics Ltd. This
project is not affiliated with or endorsed by VTech. It is published for
personal, interoperability purposes with devices the author owns.
