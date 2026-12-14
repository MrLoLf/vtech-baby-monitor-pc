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

## Video / audio downlink

- Camera dials the AV serv channel with `uid=""` and an **empty** password
  (supplying the device password causes `-20011` timeouts).
- NULL callbacks are rejected (`-20041`); 8 native callbacks must be
  registered (bypassed with `VTECH_TALK_NOAUTH=1`).
- Frames arrive H.264 + G.711µ; the bridge decrypts and muxes MPEG-TS.

## Talk uplink (browser mic → camera speaker)

Sequence that works (matches the Baby Pro app):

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
| `0x715` | 0/1/2 | night vision auto / IR on / off |
| `0x735` | 0–9 | play lullaby track (0 = play all; ack via `0x736`) |
| `0x735` | -1 | stop lullaby (sent automatically after handshake so a handset- or timer-started lullaby is killed) |
| `0x731` | – | lullaby volume/timer params (not implemented) |
| `0x32b` | – | codec query (camera answered 138) |

The `0x7d4`/`0x7c8`/`0x7cc` shapes were recovered from Baby Pro app
smali (baksmali) and Kasoo's `35-other-model-opcodes.md`. This RM2751
firmware honors the `0x7d4` RGB and on/off and the `0x7c8` brightness
(live-tested); `0x7cc` (timer) is still unverified.

### Ctrl commands (talk-ctrl FIFO / relay `/ctrl`)

`night <0-3>`, `nv <0|1|2>`, `lullaby <0-9>`, `lullabystop`,
`nightrgb R G B`, `nlnew <0|1>`, `nlbright <0|1> <lvl>`,
`nltimer <0|1> <mins>`, `raw <hexop> <hexpl>` (generic probe, payload
≤64 B), `start`, `stop`.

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
