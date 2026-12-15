# Setup Guide

```mermaid
flowchart TD
    A["1️⃣ Camera credentials<br/>src/tools/vtech_cloud_credentials_pro.py<br/>→ private/camera-credentials.env (600)"]
    B["2️⃣ Bionic rootfs (build machine only)<br/>system.img → bionic-rootfs/"]
    C["3️⃣ Install services<br/>scripts/install-services.sh<br/>(systemd user units + linger)"]
    D["4️⃣ Build bridge image<br/>scripts/build.sh<br/>(NDK + bionic rootfs + legacy SDK libs)"]
    E["5️⃣ Start<br/>scripts/start.sh"]
    F["🌐 http://127.0.0.1:8090/index.html"]

    A --> E
    B --> D --> E --> F
    C --> E
```

## Prerequisites

| Requirement | Why |
|---|---|
| Linux + systemd (user services, linger) | autostart without login |
| Docker + `binfmt`/qemu-user for `linux/arm64` | the bridge is an ARM64/bionic executable |
| python3 | webview + talk-relay |
| Android NDK (r28, linux-x86_64 host toolchain) | only for `scripts/build.sh` |
| Firefox (or any Chromium browser) | localhost mic access works without HTTPS |

qemu-user binfmt for arm64:

```bash
docker run --privileged --rm tonistiigi/binfmt --install arm64
```

## 1. Camera credentials

The camera needs the credentials that VTech's cloud assigns to your device.
Recover them from your own Baby Pro account:

```bash
# Baby Pro login (email + password + emailed 2FA code).
# Ask interactively; values are written to private/.env.cloud-generated.
python3 src/tools/vtech_cloud_credentials_pro.py
```

The camera UID/account/password/authkey end up in
`private/camera-credentials.env` (mode 600). A template describing each
field is in `private/camera-credentials.env.example`.

> ⚠️ Every fresh Baby Pro login invalidates the previously emailed 2FA code.
> ⚠️ `VTECH_PWD` is the **device** password from the QR label/app, *not*
> your Baby Pro account password.

## 2. Bionic rootfs (build machine only)

`scripts/build.sh` needs an Android bionic chroot tree at `bionic-rootfs/`.
Any API-29-ish ARM64 `system.img` works, e.g. extracted from an emulator
system image:

```bash
# system.img -> bionic-rootfs/ (raw ext4 image)
mkdir bionic-rootfs
sudo mount -o loop,ro system-raw.img bionic-rootfs   # or use debugfs/sim2img
```

## 3. Install services (once)

```bash
scripts/install-services.sh
```

Installs `vtech-webview.service` + `vtech-talk-relay.service` as systemd
**user** services, enables them and turns on linger, so they start at boot
without a login session.

## 4. Build the bridge image (once / after code changes)

```bash
scripts/build.sh
```

This runs the canonical docker build: it assembles the docker build context
(bionic rootfs + Go/cgo ARM64 bridge + legacy TUTK SDK libs from
`private/legacy_libs_tmp/`) and builds `vtech-bridge:latest` for
`linux/arm64`.

## 5. Start / stop / status

```bash
scripts/start.sh    # fifos + systemd services + bridge container
scripts/status.sh   # services, container, loopback ports, last log lines
scripts/stop.sh
```

Then open **http://127.0.0.1:8090/index.html**.

> No systemd available (e.g. WSL without `systemd=true`)? `start.sh`/`stop.sh`
> detect that and run the helpers as background processes instead. Windows
> setup: [windows.md](windows.md).

## Troubleshooting

- **No video**: the bridge only starts when a viewer connects the stream.
  Watch `docker logs -f vtech-bridge`; a successful connect prints
  `CB password_auth(uid='') -> pwd len=0` and `avServStartEx(ch=1) = 1`.
- **Camera offline**: the camera must be powered and connected to Wi-Fi;
  the PC is never L2-adjacent to it (it lives behind the camera's own
  192.168.30.x AP), so all traffic goes through VTech's TUTK cloud relay.
- **Talk silent**: check `enc_fail=0 send_fail=0` in the bridge log when
  releasing the Talk button; see `docs/protocol.md` for the frame format.
- **Rebuild after code changes**: `scripts/build.sh && scripts/stop.sh && scripts/start.sh`.
