# Architecture and protocol notes

## Layers

The VM901 does not expose RTSP or ONVIF directly. The working path has four layers:

1. **TUTK/Kalay transport** — discovery, session establishment, AV channel, and relay/P2P behavior implemented by proprietary SDK libraries.
2. **Device authentication** — some VM901 firmware rejects the older UID-only connect path. The application uses `IOTC_Connect_ByUIDEx` with a per-device auth key.
3. **VTech application crypto** — X25519 key agreement followed by an HMAC-SHA256/HKDF-style derivation and ChaCha20-Poly1305 media protection.
4. **Media publication** — decrypted H.264 and G.711 are muxed by ffmpeg and served by go2rtc.

## Cloud credential bootstrap

The `cloud` command group reproduces the successful account flow after the account has completed its one-time email 2FA/device-trust step in the official application:

```text
account search
account conversion
AM1 v2 login
VSaaS token exchange
VSaaS devices request → camera UID and AV password
```

VSaaS refresh tokens are single-use. Each successful refresh is saved atomically before the new token is used again. If a refresh token is absent or rejected, the client falls back to login when account credentials are available in the environment. Account passwords are not stored in cloud state.

The SDK license and OAuth client values are recovered locally from `libsecrets.so`. The merchant authorization header and trusted app device UUID are imported once from a decrypted official-app login request and retained in the mode-0600 state file. Subsequent cloud commands require only account email and password. The devices endpoint does not return the VM901 auth key, so that value remains a separate input to the media bridge.

## Session sequence

The bridge performs the following high-level sequence:

```text
TUTK_SDK_Set_License_Key
TUTK_SDK_Set_Region
IOTC_Initialize2
avInitialize
IOTC_Get_SessionID
IOTC_Connect_ByUIDEx(uid, authKey)  # VM901 path
avClientStartEx(account, AV password)
AV IOCtrl 0x820                     # client handshake message
AV IOCtrl 0x821                     # camera response
X25519(client private, camera public)
HMAC-SHA256(camera salt, shared secret)
post-handshake camera IOCtrl setup
avRecvFrameData2 / avRecvAudioData
ChaCha20-Poly1305 frame decrypt
```

The exact SDK ABI is reconstructed locally in `bridge/vtech_native.c`; no vendor headers are redistributed. `cmd/vtech-vm901` validates configuration and calls `vtech_bridge_run` through cgo. The Android build compiles `internal/native/native_android.c`, which includes the C implementation into the same executable.

## Handshake

The application-layer handshake observed during research uses:

- an ephemeral X25519 key pair from the bridge;
- camera public key and salt returned by the camera;
- X25519 shared-secret derivation;
- HMAC-SHA256 extraction into a 32-byte PRK;
- a VTech-specific media key schedule using the `VTech-video-key` context;
- ChaCha20-Poly1305 authentication/decryption of media frames.

The bridge validates authentication before exposing plaintext. Sensitive ephemeral values are not logged unless `VTECH_DEBUG_KEYS=1` is explicitly enabled.

## Media

- Video: H.264 Annex-B, typically 1920×1080 at 15 fps.
- Audio: G.711 at 8 kHz mono. The SDK codec identifier was inconsistent with observed A-law/µ-law payloads across firmware, so `VTECH_AUDIO_CODEC` is configurable.
- Output: MPEG-TS containing copied H.264 plus AAC-transcoded audio.

## Runtime constraint

The available TUTK libraries are Android/bionic ARM64 binaries. `scripts/build-android.sh` uses the Android NDK with `GOOS=android`, `GOARCH=arm64`, `CGO_ENABLED=1` and produces one project executable: `vtech-vm901`. Its platform-independent `cloud` commands can also be built for the host, while `stream` embeds the C bridge and runs inside a minimal bionic chroot in the Debian ARM64 container. go2rtc and ffmpeg remain third-party container tools.

The operator supplies a minimal bionic runtime subset, account credentials, the one-time trusted-app request capture, and the camera auth key. SDK libraries, the SDK license, and OAuth client values are prepared automatically from the local application packages.

## Known limitations

- It is not a pure clean-room replacement for TUTK; proprietary transport libraries remain required.
- Initial email 2FA/device trust is a one-time manual step; this project automates subsequent login and refresh only.
- Cloud automation retrieves the camera UID and AV password, but the VM901 auth key remains a separate required value because the devices endpoint does not return it.
- The go2rtc endpoints need additional authentication/network controls before use on an untrusted network.
