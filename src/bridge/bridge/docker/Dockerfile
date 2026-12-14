# VTech Baby Pro bridge container.
#
# Bundles:
#   - The bionic chroot (extracted from a real Android phone)
#   - The vtech-vm901 Go+cgo executable (Android/bionic ARM64; embeds the C bridge)
#   - dnsmasq (listens on 127.0.0.1:53; bionic resolver inside chroot needs this)
#   - ffmpeg (used by go2rtc for snapshot/MJPEG endpoints)
#   - go2rtc (serves RTSP/WebRTC/HLS/MJPEG to Frigate or any client)
#
# Build context is assembled by `build-context.sh` from your existing artifacts
# (bionic-rootfs.tar.gz + the vtech-bridge files).
#
# Build:
#   ./build-context.sh
#   docker buildx build --platform linux/arm64 -t vtech-bridge:latest .
#
# Run:
#   docker run -d --name vtech-bridge \
#       --network host \
#       --cap-add SYS_ADMIN --cap-add SYS_CHROOT \
#       -e VTECH_UID=<YOUR_CAMERA_UID> \
#       -e VTECH_ACCOUNT=admin \
#       -e VTECH_PASSWORD=<YOUR_PASSWORD> \
#       -e VTECH_AUTHKEY=<YOUR_CAMERA_AUTH_KEY> \
#       -v /host/path/LICENSE_KEY.txt:/chroot/data/local/tmp/LICENSE_KEY.txt:ro \
#       vtech-bridge:latest
#
# (Or use docker compose with a `.env` file - see ../../.env.example.)

FROM debian:bookworm-slim@sha256:88200866dfff7ea7f5cbcb6ec7c8a701889efe6fe859fe64d6990e4b07ea4171

# Runtime deps: dnsmasq for DNS, ffmpeg for go2rtc snapshot transcoding,
# wget+ca-certs to install go2rtc.
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        dnsmasq \
        ffmpeg \
        wget \
        ca-certificates \
        iproute2 \
    && rm -rf /var/lib/apt/lists/*

# Install the pinned go2rtc ARM64 binary and verify it before execution.
ARG GO2RTC_VERSION=v1.9.14
ARG GO2RTC_ARM64_SHA256=359fabade8a7a51e81a55fe6df6b0ef81764a5e1d63179577534eaaa71904b50
RUN test "$(dpkg --print-architecture)" = arm64 \
    && wget -q -O /usr/local/bin/go2rtc \
        "https://github.com/AlexxIT/go2rtc/releases/download/${GO2RTC_VERSION}/go2rtc_linux_arm64" \
    && echo "${GO2RTC_ARM64_SHA256}  /usr/local/bin/go2rtc" | sha256sum -c - \
    && chmod +x /usr/local/bin/go2rtc

# Bring in the bionic rootfs (~30 MB after extraction).
# build-context.sh assembled this directory.
COPY rootfs/ /chroot/

# Bridge wrapper, go2rtc + dnsmasq config, entrypoint
COPY vtech-bridge.sh /usr/local/bin/vtech-bridge.sh
COPY entrypoint.sh   /entrypoint.sh
COPY go2rtc.yaml     /etc/go2rtc/go2rtc.yaml
COPY dnsmasq.conf    /etc/dnsmasq.d/loopback-only.conf

RUN chmod +x /usr/local/bin/vtech-bridge.sh /entrypoint.sh \
        /chroot/data/local/tmp/vtech-vm901 \
        /chroot/system/bin/linker64

# go2rtc default ports
EXPOSE 1984 8554 8555

# Sane defaults - override at `docker run` time
ENV VTECH_UID="changeme" \
    VTECH_PASSWORD="changeme" \
    VTECH_AUTHKEY="" \
    VTECH_DURATION="0"

ENTRYPOINT ["/entrypoint.sh"]
