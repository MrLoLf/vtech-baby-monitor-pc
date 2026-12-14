# Third-party notices

This repository integrates with or invokes the following third-party software. Their licenses apply to those components independently of this project's MIT License.

| Component | Version/pin | License | Use |
|---|---|---|---|
| go2rtc | v1.9.14, SHA-256 verified | MIT | RTSP/WebRTC publication in the local container |
| EFF apkeep | 1.0.0 container pinned by digest | MIT | Local APK acquisition helper |
| Debian | bookworm-slim image pinned by digest | Multiple; see package copyright files | Outer local container runtime |
| ffmpeg | Debian package | GPL/LGPL depending on Debian build | Local media muxing and audio conversion |
| dnsmasq | Debian package | GPL-2.0-or-later | DNS service for the local bionic chroot |
| libsodium | Extracted locally from the application package | ISC | X25519 and ChaCha20-Poly1305 runtime primitives |
| actions/checkout | commit-pinned v5 | MIT | Continuous integration |
| actions/setup-go | commit-pinned v6 | MIT | Continuous integration |
| android-actions/setup-android | commit-pinned v3 | MIT | Continuous integration |

Upstream project links:

- https://github.com/AlexxIT/go2rtc
- https://github.com/EFForg/apkeep
- https://www.debian.org/
- https://ffmpeg.org/
- https://thekelleys.org.uk/dnsmasq/doc.html
- https://github.com/jedisct1/libsodium
- https://github.com/actions/checkout
- https://github.com/actions/setup-go
- https://github.com/android-actions/setup-android

TUTK/ThroughTek libraries, VTech applications, Android/bionic runtime files, and SDK license material are not distributed by this repository. Operators prepare them locally. Locally assembled images retain Debian package copyright files under `/usr/share/doc` and must not be published by this project.
