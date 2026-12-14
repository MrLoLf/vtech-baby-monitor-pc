# VTech VM901 → Home Assistant bridge

> Independent interoperability research and an experimental bridge for a **personally owned VTech VM901** camera.

This repository documents how the VM901 protocol stack was reverse engineered and contains the source of the bridge that turns the camera's H.264/G.711 stream into RTSP/WebRTC/HLS through go2rtc.

## Status

- VM901 connects through the TUTK/Kalay SDK used by the official application.
- One Go+cgo executable provides cloud login/refresh commands and embeds the Android/bionic ARM64 C TUTK/media bridge.
- VTech's application-layer X25519 + ChaCha20-Poly1305 handshake is implemented in the embedded C layer.
- H.264 video and G.711 audio are decrypted locally.
- go2rtc exposes the result to Home Assistant, Frigate, VLC, or other RTSP/WebRTC clients.
- The complete runtime executes inside Docker.
- Android/bionic ARM64 runtime; tested during the original research on a local camera.

## Repository map

```text
cmd/vtech-vm901/      Go CLI (`stream` and `cloud` modes)
internal/appsecrets/   local APK license and OAuth-value recovery
internal/cloud/        cloud login, token rotation, and device retrieval
internal/native/       cgo boundary that includes the C bridge
bridge/
  vtech_native.c/.h   TUTK/VTech bridge and media decryptor
  docker/              bionic chroot and go2rtc wrapper
scripts/
  build-android.sh     reproducible Android/ARM64 NDK+cgo build
  fetch-extract-apk-libs.sh
                       extract ARM64 libs, SDK license, and OAuth values
home-assistant/
  vtech_baby.example.yaml
docs/
  architecture.md      Protocol and runtime architecture
  setup.md             Reproducible local deployment outline
  extract-private-runtime.md
                       Extract private SDK libraries and bionic runtime
SECURITY.md             Safety and vulnerability-reporting policy
LICENSE                 MIT license for repository source
NOTICE.md               Provenance and artifact publication policy
THIRD_PARTY_NOTICES.md   Third-party components and licenses
```

## How it works

```text
VM901 camera
    │ TUTK/Kalay + VTech X25519/ChaCha20-Poly1305
    ▼
vtech-vm901 stream mode (Go+cgo, bionic/ARM64)
    ├── H.264 Annex-B video
    └── G.711 A-law/µ-law audio
             │
             ▼
          ffmpeg
             │ MPEG-TS
             ▼
          go2rtc
    ├── RTSP :8554
    ├── WebRTC :8555
    └── API :1984
             │
             ▼
      Home Assistant / Frigate / VLC
```

See [docs/architecture.md](docs/architecture.md), [docs/setup.md](docs/setup.md), and [docs/extract-private-runtime.md](docs/extract-private-runtime.md).

## Configuration

The APK preparation script automatically extracts the ARM64 SDK libraries and locally recovers the TUTK license, OAuth client ID, and OAuth client secret. It writes them to ignored mode-0600 files without printing their contents.

Complete email 2FA/device trust once in the official application, capture its decrypted login request, and import the `authorization` and `x-mobile-notification-id` headers without printing them:

```bash
vtech-vm901 cloud import-request --input /private/login-request.txt
```

After that one-time bootstrap, normal cloud configuration is only the VTech account email and password. Source `.env.cloud-generated` and `.env`, then use the same binary:

```bash
vtech-vm901 cloud login
vtech-vm901 cloud refresh
vtech-vm901 cloud env
```

The cloud API returns the camera UID and AV password. The VM901 auth key is recovered once from the official Android application's authenticated `IOTC_Connect_ByUIDEx` call and stored locally as `VTECH_AUTHKEY`; it is not returned by the devices endpoint. A minimal bionic root filesystem is still required for the Android SDK binaries. See [docs/setup.md](docs/setup.md) for the complete workflow.

Copy `.env.example` to `.env`. Never commit `.env`, cloud state, SDK keys, APKs, captures, tokens, or extracted libraries. Locally assembled container images include proprietary runtime libraries and must not be pushed to a public registry.

## Home Assistant

After go2rtc is running, the stream is available as:

```text
rtsp://HOST:8554/vtech_baby
```

It can be added to Home Assistant through a generic camera/go2rtc/Frigate configuration. Keep the bridge and camera on a trusted local network.

## License

Repository source and documentation are available under the [MIT License](LICENSE). Third-party software and locally extracted runtime components retain their own terms; see [NOTICE.md](NOTICE.md) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

## AI disclosure

AI coding agents were used extensively during research, experimentation, documentation, and implementation. Findings were validated against local captures, logs, disassembly, and a real camera where stated.
