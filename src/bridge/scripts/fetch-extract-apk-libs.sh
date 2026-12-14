#!/usr/bin/env bash
# Download or read a lawfully obtained VTech APK/XAPK and extract only the
# private ARM64 runtime libraries required by the bridge. It also recovers the
# local SDK license and OAuth application values without printing them.
set -euo pipefail

usage() {
    cat <<'EOF'
Usage:
  scripts/fetch-extract-apk-libs.sh
  scripts/fetch-extract-apk-libs.sh --package ANDROID_PACKAGE
  scripts/fetch-extract-apk-libs.sh --url HTTPS_URL
  scripts/fetch-extract-apk-libs.sh --file PATH_TO_APK_OR_XAPK

Options:
  --package ID    Download SDK libraries via pinned EFF apkeep/APKPure.
                  Default: com.cams.vtech.mvb.pro
  --secrets-package ID
                  Fallback package containing libsecrets.so.
                  Default: com.cams.vtech.mvb
  --url URL       Download an APK/XAPK from a concrete operator-selected URL.
  --file PATH     Use an existing local APK/XAPK.
  --output DIR    Private library output directory (default: device_apk_libs).
  --license-output FILE
                  Private SDK license output (default: LICENSE_KEY.txt).
  --cloud-env-output FILE
                  Generated OAuth environment (default: .env.cloud-generated).
  --keep-download Keep the downloaded APK/XAPK under private-extract/downloads.
  -h, --help      Show this help.

Use only software you are lawfully entitled to download and inspect. APKs,
XAPKs, extracted libraries, and local hashes are ignored by this repository.
EOF
}

SOURCE_URL=""
SOURCE_FILE=""
SOURCE_PACKAGE=""
DEFAULT_PACKAGE="com.cams.vtech.mvb.pro"
SECRETS_PACKAGE="com.cams.vtech.mvb"
OUTPUT_DIR="device_apk_libs"
LICENSE_OUTPUT="LICENSE_KEY.txt"
CLOUD_ENV_OUTPUT=".env.cloud-generated"
KEEP_DOWNLOAD=0

while [ "$#" -gt 0 ]; do
    case "$1" in
        --package)
            [ "$#" -ge 2 ] || { echo "--package requires a value" >&2; exit 2; }
            SOURCE_PACKAGE=$2
            shift 2
            ;;
        --secrets-package)
            [ "$#" -ge 2 ] || { echo "--secrets-package requires a value" >&2; exit 2; }
            SECRETS_PACKAGE=$2
            shift 2
            ;;
        --url)
            [ "$#" -ge 2 ] || { echo "--url requires a value" >&2; exit 2; }
            SOURCE_URL=$2
            shift 2
            ;;
        --file)
            [ "$#" -ge 2 ] || { echo "--file requires a value" >&2; exit 2; }
            SOURCE_FILE=$2
            shift 2
            ;;
        --output)
            [ "$#" -ge 2 ] || { echo "--output requires a value" >&2; exit 2; }
            OUTPUT_DIR=$2
            shift 2
            ;;
        --license-output)
            [ "$#" -ge 2 ] || { echo "--license-output requires a value" >&2; exit 2; }
            LICENSE_OUTPUT=$2
            shift 2
            ;;
        --cloud-env-output)
            [ "$#" -ge 2 ] || { echo "--cloud-env-output requires a value" >&2; exit 2; }
            CLOUD_ENV_OUTPUT=$2
            shift 2
            ;;
        --keep-download)
            KEEP_DOWNLOAD=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "unknown argument: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

source_count=0
[ -n "$SOURCE_PACKAGE" ] && source_count=$((source_count + 1))
[ -n "$SOURCE_URL" ] && source_count=$((source_count + 1))
[ -n "$SOURCE_FILE" ] && source_count=$((source_count + 1))
if [ "$source_count" -gt 1 ]; then
    echo "use only one of --package, --url, or --file" >&2
    exit 2
fi
if [ "$source_count" -eq 0 ]; then
    SOURCE_PACKAGE=$DEFAULT_PACKAGE
fi

for command_name in curl unzip file find grep go; do
    command -v "$command_name" >/dev/null || {
        echo "required command not found: $command_name" >&2
        exit 2
    }
done

find_android_tool() {
    local name=$1
    if command -v "$name" >/dev/null 2>&1; then
        command -v "$name"
        return
    fi
    local sdk_root=${ANDROID_SDK_ROOT:-${ANDROID_HOME:-}}
    if [ -n "$sdk_root" ]; then
        find "$sdk_root" -type f -name "$name" -print 2>/dev/null | sort -V | tail -1
    fi
}

APKSIGNER=${APKSIGNER:-$(find_android_tool apksigner)}
AAPT=${AAPT:-$(find_android_tool aapt)}
if [ -z "$APKSIGNER" ] || [ ! -x "$APKSIGNER" ]; then
    echo "Android SDK apksigner is required to verify downloaded APKs" >&2
    exit 2
fi
if [ -z "$AAPT" ] || [ ! -x "$AAPT" ]; then
    echo "Android SDK aapt is required to verify APK package identity" >&2
    exit 2
fi

# SHA-256 certificate digests for the official legacy and Pro applications.
# An explicit environment override supports a future verified signer rotation.
DEFAULT_SIGNERS="c4bb72ff93db804dc92d39d2f4e890ab3760950563215ef59967cef6678f2d5c ed69a488a0ff3700490436c0795aa292ad8b3821edbe9c4b608b509f5bbe2d40"
ALLOWED_SIGNERS=${VTECH_APK_SIGNER_SHA256:-$DEFAULT_SIGNERS}
verify_apk() {
    local apk=$1 expected_package=${2:-}
    local signer package_name
    signer=$("$APKSIGNER" verify --print-certs "$apk" 2>/dev/null |
        sed -n 's/^Signer #1 certificate SHA-256 digest: //p' | head -1)
    [ -n "$signer" ] || { echo "APK signature verification failed" >&2; exit 1; }
    case " $ALLOWED_SIGNERS " in
        *" $signer "*) ;;
        *) echo "APK signer certificate is not an allowed VTech signer" >&2; exit 1 ;;
    esac
    package_name=$("$AAPT" dump badging "$apk" 2>/dev/null |
        sed -n "s/^package: name='\([^']*\)'.*/\1/p" | head -1)
    [ -n "$package_name" ] || { echo "APK package identity could not be read" >&2; exit 1; }
    if [ -n "$expected_package" ] && [ "$package_name" != "$expected_package" ]; then
        echo "APK package mismatch: expected $expected_package, got $package_name" >&2
        exit 1
    fi
}

REPO=$(cd "$(dirname "$0")/.." && pwd)
case "$OUTPUT_DIR" in
    /*) ;;
    *) OUTPUT_DIR="$REPO/$OUTPUT_DIR" ;;
esac
case "$LICENSE_OUTPUT" in
    /*) ;;
    *) LICENSE_OUTPUT="$REPO/$LICENSE_OUTPUT" ;;
esac
case "$CLOUD_ENV_OUTPUT" in
    /*) ;;
    *) CLOUD_ENV_OUTPUT="$REPO/$CLOUD_ENV_OUTPUT" ;;
esac

WORK=$(mktemp -d "${TMPDIR:-/tmp}/vtech-apk-extract.XXXXXX")
cleanup() {
    rm -rf "$WORK"
}
trap cleanup EXIT INT TERM

APKEEP_IMAGE="ghcr.io/efforg/apkeep@sha256:746390416931dc8d0e3b968d42ef62875836106e3d319608aa984d652ac50079"
INPUT=""
if [ -n "$SOURCE_PACKAGE" ]; then
    command -v docker >/dev/null || {
        echo "Docker is required for automatic package download" >&2
        exit 2
    }
    # EFF apkeep 1.0.0 image pinned by registry digest. The image is amd64;
    # compatible container runtimes can emulate it on other architectures.
    mkdir -p "$WORK/downloads"
    echo "[extract] downloading ${SOURCE_PACKAGE} arm64-v8a via pinned EFF apkeep/APKPure" >&2
    docker run --rm --platform linux/amd64 \
        -v "$WORK/downloads:/output" "$APKEEP_IMAGE" \
        -a "$SOURCE_PACKAGE" -d apk-pure -o 'arch=arm64-v8a' /output
    INPUT=$(find "$WORK/downloads" -maxdepth 1 -type f \( -name '*.apk' -o -name '*.xapk' \) -print -quit)
    [ -n "$INPUT" ] || { echo "apkeep did not produce an APK/XAPK" >&2; exit 1; }
elif [ -n "$SOURCE_URL" ]; then
    case "$SOURCE_URL" in
        https://*) ;;
        *) echo "--url accepts HTTPS URLs only" >&2; exit 2 ;;
    esac
    INPUT="$WORK/download"
    echo "[extract] downloading operator-supplied URL" >&2
    curl --fail --location --proto '=https' --tlsv1.2 \
        --retry 3 --connect-timeout 20 \
        --output "$INPUT" "$SOURCE_URL"
else
    case "$SOURCE_FILE" in
        /*) INPUT=$SOURCE_FILE ;;
        *) INPUT="$PWD/$SOURCE_FILE" ;;
    esac
fi

[ -f "$INPUT" ] || { echo "input file not found" >&2; exit 2; }
unzip -tq "$INPUT" >/dev/null || {
    echo "input is not a valid APK/XAPK ZIP archive" >&2
    exit 2
}

# A normal APK contains lib/... directly. An XAPK contains one or more APK
# archives, usually including config.arm64_v8a.apk.
CANDIDATE_DIR="$WORK/candidates"
mkdir -p "$CANDIDATE_DIR"
input_listing=$(unzip -Z1 "$INPUT")
if grep -q '^lib/arm64-v8a/.*\.so$' <<<"$input_listing"; then
    cp "$INPUT" "$CANDIDATE_DIR/input.apk"
else
    while IFS= read -r member; do
        [ -n "$member" ] || continue
        safe_name=$(printf '%s' "$member" | tr '/ ' '__')
        unzip -p "$INPUT" "$member" > "$CANDIDATE_DIR/$safe_name"
    done < <(unzip -Z1 "$INPUT" | grep -E '\.apk$' || true)
fi

if [ -z "$(find "$CANDIDATE_DIR" -type f -name '*.apk' -print -quit)" ]; then
    echo "no APK containing ARM64 split candidates was found" >&2
    exit 1
fi

LIBRARIES=(
    libTUTKGlobalAPIs.so
    libIOTCAPIs.so
    libAVAPIs.so
    libsCHL.so
    libsodium.so
    libsecrets.so
)
REQUIRED=(
    libTUTKGlobalAPIs.so
    libIOTCAPIs.so
    libAVAPIs.so
    libsodium.so
    libsecrets.so
)

STAGED="$WORK/output"
mkdir -p "$STAGED"
for apk in "$CANDIDATE_DIR"/*.apk; do
    [ -f "$apk" ] || continue
    verify_apk "$apk" "$SOURCE_PACKAGE"
    listing=$(unzip -Z1 "$apk")
    for library in "${LIBRARIES[@]}"; do
        [ -f "$STAGED/$library" ] && continue
        member="lib/arm64-v8a/$library"
        if grep -Fxq "$member" <<<"$listing"; then
            unzip -p "$apk" "$member" > "$STAGED/$library"
            echo "[extract] found $library" >&2
        fi
    done
done

# The Pro package supplies the current SDK stack, while the earlier 1080p
# package supplies the compatible stripped libsecrets.so. Fetch that package
# locally only when the selected APK/XAPK did not contain the library.
if [ ! -s "$STAGED/libsecrets.so" ]; then
    if ! command -v docker >/dev/null; then
        echo "libsecrets.so is absent and Docker is required for the fallback package" >&2
        exit 1
    fi
    SECRETS_DOWNLOAD="$WORK/secrets-download"
    mkdir -p "$SECRETS_DOWNLOAD"
    echo "[extract] downloading ${SECRETS_PACKAGE} for local libsecrets.so recovery" >&2
    docker run --rm --platform linux/amd64 \
        -v "$SECRETS_DOWNLOAD:/output" "$APKEEP_IMAGE" \
        -a "$SECRETS_PACKAGE" -d apk-pure -o 'arch=arm64-v8a' /output
    SECRETS_INPUT=$(find "$SECRETS_DOWNLOAD" -maxdepth 1 -type f \( -name '*.apk' -o -name '*.xapk' \) -print -quit)
    [ -n "$SECRETS_INPUT" ] || { echo "fallback package download produced no APK/XAPK" >&2; exit 1; }
    unzip -tq "$SECRETS_INPUT" >/dev/null || { echo "fallback package is not a valid APK/XAPK" >&2; exit 1; }
    secrets_listing=$(unzip -Z1 "$SECRETS_INPUT")
    if grep -Fxq 'lib/arm64-v8a/libsecrets.so' <<<"$secrets_listing"; then
        verify_apk "$SECRETS_INPUT" "$SECRETS_PACKAGE"
        unzip -p "$SECRETS_INPUT" 'lib/arm64-v8a/libsecrets.so' > "$STAGED/libsecrets.so"
    else
        SECRETS_CANDIDATES="$WORK/secrets-candidates"
        mkdir -p "$SECRETS_CANDIDATES"
        while IFS= read -r member; do
            [ -n "$member" ] || continue
            safe_name=$(printf '%s' "$member" | tr '/ ' '__')
            unzip -p "$SECRETS_INPUT" "$member" > "$SECRETS_CANDIDATES/$safe_name"
        done < <(unzip -Z1 "$SECRETS_INPUT" | grep -E '\.apk$' || true)
        for apk in "$SECRETS_CANDIDATES"/*.apk; do
            [ -f "$apk" ] || continue
            verify_apk "$apk" "$SECRETS_PACKAGE"
            if unzip -Z1 "$apk" | grep -Fxq 'lib/arm64-v8a/libsecrets.so'; then
                unzip -p "$apk" 'lib/arm64-v8a/libsecrets.so' > "$STAGED/libsecrets.so"
                break
            fi
        done
    fi
    if [ ! -s "$STAGED/libsecrets.so" ]; then
        echo "fallback package does not contain ARM64 libsecrets.so" >&2
        exit 1
    fi
    echo "[extract] found libsecrets.so" >&2
fi

for library in "${REQUIRED[@]}"; do
    if [ ! -s "$STAGED/$library" ]; then
        echo "required ARM64 library not found: $library" >&2
        exit 1
    fi
done
if [ ! -s "$STAGED/libsCHL.so" ]; then
    echo "[extract] note: libsCHL.so is absent; some SDK generations do not ship it" >&2
fi

for library in "$STAGED"/*.so; do
    description=$(file -b "$library")
    case "$description" in
        *aarch64*|*ARM64*) ;;
        *)
            echo "unexpected architecture for $(basename "$library"): $description" >&2
            exit 1
            ;;
    esac
done

mkdir -p "$OUTPUT_DIR"
find "$OUTPUT_DIR" -maxdepth 1 -type f \( -name '*.so' -o -name 'SHA256SUMS.local' \) -delete
cp "$STAGED"/*.so "$OUTPUT_DIR/"
chmod 600 "$OUTPUT_DIR"/*.so

if command -v sha256sum >/dev/null; then
    (cd "$OUTPUT_DIR" && sha256sum ./*.so > SHA256SUMS.local)
else
    (cd "$OUTPUT_DIR" && shasum -a 256 ./*.so > SHA256SUMS.local)
fi
chmod 600 "$OUTPUT_DIR/SHA256SUMS.local"

echo "[extract] recovering private application values" >&2
(
    cd "$REPO"
    go run ./cmd/vtech-vm901 extract-app-secrets \
        --library "$OUTPUT_DIR/libsecrets.so" \
        --license-output "$LICENSE_OUTPUT" \
        --cloud-env-output "$CLOUD_ENV_OUTPUT"
)
chmod 600 "$LICENSE_OUTPUT" "$CLOUD_ENV_OUTPUT"

if { [ -n "$SOURCE_URL" ] || [ -n "$SOURCE_PACKAGE" ]; } && [ "$KEEP_DOWNLOAD" = "1" ]; then
    DOWNLOAD_DIR="$REPO/private-extract/downloads"
    mkdir -p "$DOWNLOAD_DIR"
    cp "$INPUT" "$DOWNLOAD_DIR/vtech-app-$(date +%Y%m%d-%H%M%S).xapk"
    chmod 600 "$DOWNLOAD_DIR"/*
    echo "[extract] kept private download under $DOWNLOAD_DIR" >&2
fi

printf '[extract] ready: %s\n' "$OUTPUT_DIR" >&2
printf '[extract] private license and OAuth environment are ready\n' >&2
file "$OUTPUT_DIR"/*.so
