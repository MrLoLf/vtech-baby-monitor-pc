# RTSP export & recordings

```mermaid
flowchart LR
    CAM["📷 camera"] -->|"TUTK"| BR["vtech-bridge"]
    BR -->|"MPEG-TS"| G["go2rtc"]
    G -->|"rtsp://127.0.0.1:18554/vtech_baby"| REC["record.sh / snapshot.sh<br/>(-c copy, no re-encode)"]
    G --> VLC["VLC / ffplay / Frigate / HA"]
```

go2rtc re-serves the camera as standard RTSP on the loopback interface:

```
rtsp://127.0.0.1:18554/vtech_baby
```

(defined in `src/bridge/bridge/docker/go2rtc.yaml`, `rtsp:` section).

## Record / snapshot

```bash
scripts/record.sh          # 5 minutes -> recordings/rec-<timestamp>.mkv
scripts/record.sh 0        # until Ctrl-C
scripts/snapshot.sh        # one JPEG -> snapshots/snap-<timestamp>.jpg
```

Both stream-copy (`-c copy`, no re-encode) from the RTSP export, so they are
cheap. The stream must be running once first (open the webview or run
`record.sh` briefly) because go2rtc starts the bridge lazily on first consumer.

## Any other RTSP client (VLC, ffmpeg, Frigate, …)

```bash
ffplay rtsp://127.0.0.1:18554/vtech_baby
vlc rtsp://127.0.0.1:18554/vtech_baby
```

## Expose to the LAN (optional, less safe)

The export binds to `127.0.0.1` on purpose. To serve it to other devices
(edit `src/bridge/bridge/docker/go2rtc.yaml`, then `scripts/stop.sh &&
scripts/start.sh`):

```yaml
rtsp:
  :18554          # instead of 127.0.0.1:18554  -> all interfaces
```

go2rtc has no auth for RTSP by default — only do this on a trusted network.
The same edit works for `api:` (`:1984`) and `webrtc:` (`:8555`) if you want
to open the webview/go2rtc API beyond localhost.