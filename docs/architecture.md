# Architecture

## Components

| Component | Runs as | Binds | Purpose |
|---|---|---|---|
| Webview | systemd user service (`vtech-webview.service`) | `127.0.0.1:8090` | Static HTML/JS UI: video player, Talk button, settings |
| go2rtc | inside `vtech-bridge` container | `127.0.0.1:1984` (API), `:8555` (WebRTC), `:18554` (RTSP) | Serves H.264/AAC to the browser; spawns the bridge on first stream request |
| vtech-bridge | Go+cgo ARM64 executable in a bionic chroot inside the container | – | TUTK cloud connection to the camera; decrypts frames, outputs MPEG-TS; runs the talk uplink thread |
| talk-relay | systemd user service (`vtech-talk-relay.service`) | `127.0.0.1:8091` | HTTP → fifo bridge for mic PCM and settings commands |
| Docker container | `vtech-bridge` (`--restart unless-stopped`, host network, loopback-only binds) | – | Isolation: bionic chroot + dnsmasq + go2rtc + ffmpeg |

The bridge executable is **ARM64/bionic**; on an x86_64 PC it runs through
`qemu-user` (binfmt). This is fine for control/talk traffic; video decoding
happens in the browser, not on the PC.

## Data flow

```mermaid
flowchart LR
    subgraph PC["Your PC (all binds 127.0.0.1)"]
        subgraph Browser["Firefox"]
            UI["webview UI :8090"]
            W["talk-worklet.js<br/>(mic → PCM)"]
        end
        TR["talk-relay.py :8091"]
        G["go2rtc<br/>:1984 API / :8555 WebRTC"]
        subgraph Container["docker: vtech-bridge"]
            CH["bionic chroot (qemu-user, arm64)"]
            B["vtech-bridge<br/>(TUTK client + talk)"]
            DNS["dnsmasq 127.0.0.1:53"]
        end
        FIFO[("talk fifos<br/>~/baby-monitor-pc/talk/")]
    end

    CLOUD["VTech / TUTK<br/>cloud relay"]
    CAM["📷 VTech RM2751<br/>camera"]

    UI -- "WebRTC (H.264 + AAC)" --> G
    G -- "exec: MPEG-TS stdout" --> B
    UI -- "POST /pcm, /ctrl, /start, /stop" --> TR
    TR -- "fifo write" --> FIFO
    FIFO -- "bind mount" --> B
    CH --- DNS
    B -- "TUTK P2P (X25519 handshake,<br/>relay through cloud)" --> CLOUD
    CLOUD <--> CAM
    CAM -- "RTSP-like AV stream" --> CLOUD --> B
```

## Video path

1. go2rtc receives a viewer request and starts the `exec:` source
   `vtech-bridge.sh`.
2. The wrapper chroots into the Android bionic tree and runs the ARM64
   `vtech-vm901` executable.
3. The bridge performs the TUTK handshake with the camera (through VTech's
   cloud relay — the PC is **not** L2-adjacent to the camera's private
   192.168.30.x network, so LAN-direct is impossible by design), starts the
   AV session, and decrypts H.264 + G.711µ frames.
4. `ffmpeg` inside the wrapper muxes video + audio into MPEG-TS on stdout;
   go2rtc repackages it as WebRTC/RTSP for the browser.

## Talk (uplink) path

1. Browser: `getUserMedia` → AudioWorklet captures 8 kHz mono s16le PCM and
   POSTs chunks to `talk-relay /pcm`.
2. `talk-relay` writes the PCM into the `talk-pcm` fifo (bind-mounted into
   the container); `start`/`stop` and settings commands go into `talk-ctrl`.
3. The bridge's talk thread reads the fifos, encodes PCM with the
   `libMediaConvert.so` encoder (G.711-A, 8 kHz, 20 ms / 160 B frames) and
   pushes frames via `avSendAudioData()` on a dedicated IOTC channel after
   `SPEAKERSTART (0x350)` + `avServStartEx`. Protocol details:
   [protocol.md](protocol.md).

## Settings path

Webview dropdowns → `talk-relay /ctrl` (strict whitelist) → `talk-ctrl`
fifo → bridge `handle_setting_cmd()` → TUTK IOCtrl:

| Command | IOCtrl | Meaning |
|---|---|---|
| `night 0-3` | `0x7a2` | night light off / yellow / orange / red |
| `nv 0|1|2` | `0x715` | night vision auto / on (IR) / off |
| `lullaby 0-9` | `0x735` | play lullaby track |
| `lullabystop` | `0x735` | stop lullaby (also sent automatically on connect) |

## Security posture

- All listeners bind to `127.0.0.1` only — verified not reachable from the
  LAN.
- Secrets live in `private/` (mode 600, gitignored) and are passed to the
  container as environment variables; they are never baked into the image.
- The relay applies a strict regex whitelist before anything reaches the
  camera-control fifo.
- The container uses `--cap-add SYS_ADMIN --cap-add SYS_CHROOT` (required
  for the bionic chroot) but exposes no non-loopback ports.
