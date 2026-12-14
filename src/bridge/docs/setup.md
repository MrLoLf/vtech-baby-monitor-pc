# Docker-only setup

The project has one project-owned runtime executable: `vtech-vm901`, built as Android/bionic ARM64 Go+cgo. It embeds the C TUTK/media bridge. go2rtc and ffmpeg remain third-party tools in the container.

This document intentionally does not distribute vendor credentials or proprietary binaries. See [extract-private-runtime.md](extract-private-runtime.md) for instructions to extract the required private libraries and bionic files from software/devices you are lawfully entitled to use.

## Prerequisites

- Apple Silicon/macOS or x86-64 Linux build host with Docker;
- Go 1.23 or newer;
- Android NDK 29 (or compatible NDK with API 24 compiler);
- a VTech account that has completed its initial email 2FA/device-trust step in the official application;
- the VM901 auth key, which is not returned by the cloud devices endpoint;
- one decrypted login request from the official app installation that completed 2FA;
- minimal ARM64 Android/bionic runtime files.

Expected private SDK files in `device_apk_libs/`:

```text
libTUTKGlobalAPIs.so
libIOTCAPIs.so
libAVAPIs.so
libsCHL.so          # VM901-era SDK; optional on newer generations
libsodium.so
libsecrets.so       # local license and OAuth-value recovery
```

These files are ignored by Git and must never be committed. When they are missing, `bridge/docker/build-context.sh` automatically invokes `scripts/fetch-extract-apk-libs.sh` for package `com.cams.vtech.mvb.pro`. Set `VTECH_AUTO_FETCH_APK=0` to require pre-existing files or `VTECH_APK_PACKAGE` to override the package ID. Extraction and architecture-verification steps are documented in [extract-private-runtime.md](extract-private-runtime.md).

## Build the Go+cgo executable

`scripts/build-android.sh` selects the NDK compiler and runs:

```text
CGO_ENABLED=1 GOOS=android GOARCH=arm64 \
CC=aarch64-linux-android24-clang go build ./cmd/vtech-vm901
```

Build directly when validating the toolchain:

```bash
NDK=/path/to/android-ndk ./scripts/build-android.sh
file bridge/vtech-vm901
```

The output is an untracked Android/bionic ARM64 executable. The Docker context helper also runs this build automatically.

## Prepare the private bionic runtime

Create `~/bionic-rootfs.tar.gz` containing only the runtime files required by the Go+cgo executable and SDK libraries. Do not add it to Git.

The context helper accepts either:

```text
ROOTFS_TARBALL=~/bionic-rootfs.tar.gz
ROOTFS_DIR=~/bionic-rootfs
```

## Configure and retrieve camera credentials

```bash
cp .env.example .env
chmod 600 .env
$EDITOR .env
```

Normal cloud configuration has two environment variables:

| Variable | Purpose |
|---|---|
| `VTECH_CLOUD_EMAIL` | VTech account email |
| `VTECH_CLOUD_PASSWORD` | VTech account password; never persisted in state |

First prepare the APK runtime. This also creates mode-0600 `LICENSE_KEY.txt` and `.env.cloud-generated` containing the recovered OAuth client values:

```bash
scripts/fetch-extract-apk-libs.sh
go build -o build/vtech-vm901 ./cmd/vtech-vm901
```

The initial email 2FA/device-trust operation remains manual in the official application. Save one decrypted account-search login request from that trusted installation with these two header lines:

```text
authorization: <captured value>
x-mobile-notification-id: <captured value>
```

Import them into the protected state without printing their values:

```bash
./build/vtech-vm901 cloud import-request --input /private/login-request.txt
```

After that one-time import, automate login, refresh, and camera discovery:

```bash
set -a
. ./.env.cloud-generated
. ./.env
set +a

./build/vtech-vm901 cloud login
./build/vtech-vm901 cloud refresh
./build/vtech-vm901 cloud devices       # full device JSON; treat as sensitive
(umask 077; ./build/vtech-vm901 cloud env > .camera.env)
test "$(stat -f %Lp .camera.env 2>/dev/null || stat -c %a .camera.env)" = 600
set -a
. ./.camera.env
set +a
```

`cloud env` emits shell-quoted `VTECH_UID`, `VTECH_ACCOUNT`, and `VTECH_PASSWORD`. It also emits `VTECH_AUTHKEY` when that separately supplied value is present in cloud state. The VSaaS devices endpoint does not provide the VM901 auth key, so set `VTECH_AUTHKEY` separately before the first cloud command.

Refresh tokens rotate on every use. Run `cloud refresh` periodically using the same state file; a missing or rejected refresh token automatically falls back to login while `VTECH_CLOUD_EMAIL` and `VTECH_CLOUD_PASSWORD` remain available.

`LICENSE_KEY.txt`, `.env.cloud-generated`, `.cloud-state.json`, and `.camera.env` match Git ignore rules and must remain private.

## Assemble and run

```bash
cd bridge/docker
NDK=/path/to/android-ndk \
ROOTFS_TARBALL=~/bionic-rootfs.tar.gz \
./build-context.sh

docker buildx build --platform linux/arm64 -t vtech-vm901-bridge:local .
```

Load `.env` and the generated camera variables, then run the container:

```bash
set -a
. ../../.env.cloud-generated
. ../../.env
. ../../.camera.env
set +a

docker run -d --name vtech-vm901 \
  --restart unless-stopped \
  --network host \
  --cap-add SYS_ADMIN \
  --cap-add SYS_CHROOT \
  -e VTECH_UID \
  -e VTECH_ACCOUNT \
  -e VTECH_PASSWORD \
  -e VTECH_AUTHKEY \
  -e VTECH_AUDIO_CODEC \
  -e VTECH_DISABLE_AUDIO \
  -v "$(pwd)/../../LICENSE_KEY.txt:/chroot/data/local/tmp/LICENSE_KEY.txt:ro" \
  vtech-vm901-bridge:local
```

The generated license is mounted read-only at runtime and is not copied into the Docker image.

## Verify

```bash
docker logs --tail=100 vtech-vm901
ffprobe rtsp://127.0.0.1:8554/vtech_baby
```

Expected stream URL:

```text
rtsp://HOST:8554/vtech_baby
```

## Home Assistant

Use the RTSP source directly or register it in an existing go2rtc/Frigate setup. A generic example is in `home-assistant/vtech_baby.example.yaml`. Do not expose go2rtc or RTSP ports outside the trusted network.

## Troubleshooting

- no discovery: verify that the runtime can reach the camera network;
- cloud login asks for trust/2FA: complete the initial email verification once in the official application, then retry;
- cloud refresh fails: verify the account environment and state-file permissions; login fallback requires the account password to remain available;
- `-68` during connect: verify the separately supplied VM901 auth key;
- SDK symbol errors: verify that all private libraries come from one compatible application/architecture version;
- silent/garbled audio: switch `VTECH_AUDIO_CODEC=alaw`/`mulaw`;
- key material in logs: ensure `VTECH_DEBUG_KEYS=0`, delete logs, and rotate any exposed long-lived credential.
