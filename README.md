# VTech Baby Monitor on PC

Watch your **VTech RM2751 (Baby Pro)** camera in any browser on your PC —
live video + sound, two-way talk, and remote camera settings — without the
baby-unit handset and without the mobile app. Everything runs locally on
your own machine; no third-party cloud services besides VTech's own
(TUTK) relay that the camera already talks to.

> **Scope:** this is a personal, single-user project for your own device.
> It uses the camera credentials you recover from your own VTech Baby Pro
> account. Never commit them.

## Features

- 🎥 **Live 1080p H.264 video + audio** in Firefox via a local webview
  (WebRTC through [go2rtc](https://github.com/AlexxIT/go2rtc))
- 🎙️ **Two-way talk** — browser microphone → camera speaker (reverse
  engineered uplink protocol, see [docs/protocol.md](docs/protocol.md))
- 💡 **Remote settings** — night light color, night-vision mode, lullaby
  playback/stop
- 🔒 **Local only** — every service binds to `127.0.0.1`; nothing is
  exposed to the LAN or internet
- 🚀 **Runs unattended** — systemd user services + Docker restart policy;
  autostarts on boot without a login session

## Architecture (short version)

```
Firefox (webview :8090)
   │  video: WebRTC                │  mic PCM: HTTP POST /pcm
   ▼                               ▼
go2rtc (:1984/:8555)          talk-relay (:8091)
   │                               │ fifos
   ▼                               ▼
vtech-bridge container  ◄── bionic chroot, ARM64 via qemu-user ──►  TUTK cloud ──► Camera
```

Full diagram and component details: [docs/architecture.md](docs/architecture.md)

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

## Repository layout

```
scripts/       start/stop/status/build/install shell scripts
src/
  bridge/      Go+cgo bridge executable source + Docker build context
               (fork of Termina1/vtech-vm901-home-assistant, heavily modified:
               custom TUTK connect, talk uplink, camera control IOCTRs)
  webview/     browser UI (video, talk button, settings)
  relay/       talk-relay.py — browser mic/settings → bridge fifos
  tools/       Baby Pro cloud credential recovery helper
deploy/
  systemd/     user service units (webview, talk-relay)
docs/
  architecture.md   component diagram + data flows
  protocol.md       reverse-engineered TUTK/talk protocol notes
  setup.md          full installation guide
private/       credentials, license key, extracted SDK libs (gitignored)
bionic-rootfs/ Android bionic chroot used to build/run the bridge (gitignored)
archive/       RE work-in-progress material, APKs, reference repos (gitignored)
```

## Credits & license

- Bridge base: [Termina1/vtech-vm901-home-assistant](https://github.com/Termina1/vtech-vm901-home-assistant) (MIT)
- Protocol references: kasoo-vtech LAN kit docs, VTech Baby Pro app (reverse
  engineering, personal use only)
- [go2rtc](https://github.com/AlexxIT/go2rtc) (MIT) for WebRTC serving

This repository's own code: MIT (see [LICENSE](LICENSE)). Third-party
components keep their own licenses; see
`src/bridge/THIRD_PARTY_NOTICES.md` and `src/bridge/NOTICE.md`.

VTech, Baby Care and RM2751 are trademarks of VTech Electronics Ltd. This
project is not affiliated with or endorsed by VTech.
