# Windows guide (WSL2)

```mermaid
flowchart TB
    subgraph WIN["Windows"]
        FF["Firefox :8090<br/>(localhost forwarding)"]
        subgraph WSL["WSL2 — Ubuntu (systemd optional)"]
            SV["webview + talk-relay<br/>(systemd user services or bg processes)"]
            DK["Docker Desktop (WSL2 engine)"]
            CT["vtech-bridge container<br/>(arm64 via binfmt/qemu)"]
        end
    end
    FF -->|"localhost"| SV
    SV -->|"fifos in ~/"| CT
    DK --> CT
    CT <--> CL["☁️ TUTK cloud"] <--> CAM["📷 camera"]
```

There is no native Windows build — the bridge is an Android/ARM64 binary and
the helpers assume a POSIX environment. The supported way on Windows is
**WSL2** (Windows Subsystem for Linux). Everything then runs exactly as on
Linux; Firefox on Windows reaches the services via `localhost` forwarding.

## 1. Install WSL2 + Docker Desktop

In PowerShell (admin):

```powershell
wsl --install -d Ubuntu        # installs Ubuntu + WSL2
```

Install [Docker Desktop](https://www.docker.com/products/docker-desktop/) and
enable **Settings → General → Use WSL2 based engine**, plus
**Settings → Resources → WSL Integration → Ubuntu**.

## 2. Enable systemd inside WSL (optional but recommended)

```bash
sudo tee /etc/wsl.conf <<'EOF'
[boot]
systemd=true
EOF
```

Then in PowerShell: `wsl --shutdown`, reopen Ubuntu. With systemd active,
`scripts/install-services.sh` works as on Linux (autostart via linger).
**Without systemd the start/stop scripts still work** — they then run
webview/talk-relay as background processes (PID files in `run/`).

## 3. Clone the repo *inside* the WSL filesystem

```bash
git clone https://github.com/<you>/vtech-baby-monitor-pc.git ~/vtech-baby-monitor-pc
cd ~/vtech-baby-monitor-pc
```

> ⚠️ Do **not** run from `/mnt/c/...`: the talk fifos and Docker bind mounts
> are unreliable/slow on Windows drive mounts.

## 4. Prerequisites inside WSL

```bash
sudo apt update
sudo apt install -y python3 docker.io   # or rely on Docker Desktop's docker CLI
# qemu binfmt for linux/arm64 (once):
docker run --privileged --rm tonistiigi/binfmt --install arm64
```

Check: `docker run --rm --platform linux/arm64 alpine uname -m` → `aarch64`.

## 5. Credentials + secrets

Same as on Linux — see [setup.md](setup.md) step 1. Put the files in
`private/` (chmod 600). Nothing here needs Windows tooling.

## 6. Build the bridge image

Needs the Android NDK (linux-x86_64) and a bionic rootfs inside WSL:

```bash
# NDK (once)
mkdir -p ~/android-sdk && cd ~/android-sdk
wget https://dl.google.com/android/repository/commandlinetools-linux-11076708_latest.zip
unzip commandlinetools-linux-*.zip -cmdline-tools-tmp
mkdir -p cmdline-tools/latest && mv cmdline-tools-tmp/cmdline-tools/* cmdline-tools/latest/
rm -rf cmdline-tools-tmp commandlinetools-linux-*.zip
yes | cmdline-tools/latest/bin/sdkmanager --install "ndk;28.2.13676358" "build-tools;35.0.0"

# bionic rootfs from an API-29 emulator system.img (copy the .img into WSL first)
sudo mkdir -p bionic-rootfs
sudo mount -o loop system-raw.img bionic-rootfs    # or: debugfs -R "rdump / bionic-rootfs" system-raw.img

cd ~/vtech-baby-monitor-pc
scripts/build.sh          # NDK_DIR=$HOME/android-sdk/ndk/28.2.13676358 by default
```

## 7. Start / stop

```bash
scripts/start.sh
scripts/status.sh
scripts/stop.sh
```

Open **http://127.0.0.1:8090/index.html** in Firefox on Windows — WSL2
forwards the localhost ports automatically. The microphone works because
`127.0.0.1` counts as a secure context; allow mic access for the site when
Firefox prompts.

## Autostart on Windows boot (optional)

- **With systemd in WSL:** `scripts/install-services.sh` + linger, plus a
  Task Scheduler task running `wsl -d Ubuntu -- bash -lc "~/vtech-baby-monitor-pc/start.sh"`
  at logon (the Docker container itself has `--restart unless-stopped`).
- **Without systemd:** same Task Scheduler task is enough; `start.sh` runs
  the helpers in background.

## Windows-specific gotchas

| Problem | Fix |
|---|---|
| `mkfifo: Operation not supported` | repo is on `/mnt/c` → move it into `~/` |
| Ports not reachable from Windows browser | `wsl --shutdown` and reopen; check `netstat -ano \| findstr 8090` |
| Docker says no matching manifest for arm64 | run the binfmt step (4) again after Docker Desktop updates |
| Mic silent in Firefox | check Windows privacy settings allow desktop apps to use the microphone |
| Slow video | expected: qemu-user emulation only handles the bridge control path; decoding is in the browser |
