#!/usr/bin/env bash
# Build the single project-owned Go+cgo bridge executable for Android/bionic ARM64.
set -euo pipefail

REPO=$(cd "$(dirname "$0")/.." && pwd)
OUTPUT=${OUTPUT:-$REPO/bridge/vtech-vm901}
ANDROID_API=${ANDROID_API:-24}

if [ -z "${NDK:-}" ]; then
    for candidate in \
        "$HOME/Library/Android/sdk/ndk/29.0.14206865" \
        /opt/homebrew/Caskroom/android-ndk/29/AndroidNDK14206865.app/Contents/NDK; do
        if [ -d "$candidate" ]; then
            NDK=$candidate
            break
        fi
    done
fi
: "${NDK:?set NDK to an installed Android NDK directory}"

case "$(uname -s)-$(uname -m)" in
    Darwin-arm64)
        PREBUILT=darwin-x86_64
        echo "note: Android NDK 29 uses an x86_64 Darwin toolchain; Rosetta 2 must work" >&2
        ;;
    Darwin-x86_64) PREBUILT=darwin-x86_64 ;;
    Linux-x86_64)  PREBUILT=linux-x86_64 ;;
    Linux-aarch64)
        echo "unsupported build host: the Android NDK ships a linux-x86_64 toolchain; use an amd64 builder/emulation explicitly" >&2
        exit 2
        ;;
    *) echo "unsupported build host: $(uname -s)-$(uname -m)" >&2; exit 2 ;;
esac

CC="$NDK/toolchains/llvm/prebuilt/$PREBUILT/bin/aarch64-linux-android${ANDROID_API}-clang"
if [ ! -x "$CC" ]; then
    echo "Android compiler not found: $CC" >&2
    exit 2
fi

mkdir -p "$(dirname "$OUTPUT")"
cd "$REPO"
CGO_ENABLED=1 GOOS=android GOARCH=arm64 CC="$CC" \
    go build -trimpath -buildvcs=false -o "$OUTPUT" ./cmd/vtech-vm901

echo "built $OUTPUT"
