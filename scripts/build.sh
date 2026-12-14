#!/usr/bin/env bash
# Rebuild the vtech-bridge container image (ARM64, runs via qemu-user on
# x86_64 hosts). Assembles the docker build context (bionic chroot + Go/cgo
# bridge executable + legacy TUTK SDK libs), then builds the image.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
NDK_DIR=${NDK_DIR:-$HOME/android-sdk/ndk/28.2.13676358}
DOCKERFILE_DIR="$ROOT/src/bridge/bridge/docker"

[ -d "$ROOT/bionic-rootfs" ] || { echo "ERROR: missing $ROOT/bionic-rootfs (see docs/setup.md)" >&2; exit 1; }
[ -d "$NDK_DIR" ]            || { echo "ERROR: Android NDK not found at $NDK_DIR (set NDK_DIR=...)" >&2; exit 1; }

echo "[build] assembling docker build context ..."
docker run --rm \
    -v "$ROOT:/host" \
    -v "$NDK_DIR:/ndk:ro" \
    -e NDK=/ndk \
    -e GOCACHE=/tmp/gocache \
    -e ROOTFS_DIR=/host/bionic-rootfs \
    -e LEGACY_LIBS_DIR=/host/private/legacy_libs_tmp/lib/arm64-v8a \
    -e VTECH_LICENSE_OUTPUT=/host/private/LICENSE_KEY.txt \
    -e VTECH_CLOUD_ENV_OUTPUT=/host/private/.env.cloud-generated \
    -w /host/src/bridge/bridge/docker \
    golang:1.23-bookworm \
    bash build-context.sh

echo "[build] building image vtech-bridge:latest (linux/arm64) ..."
docker buildx build --platform linux/arm64 -t vtech-bridge:latest --load "$DOCKERFILE_DIR"

echo "[build] done. Restart with: scripts/start.sh"
