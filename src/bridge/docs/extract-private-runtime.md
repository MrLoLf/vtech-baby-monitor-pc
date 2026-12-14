# Extracting private runtime components

The repository does not distribute VTech applications, TUTK SDK libraries, Android system files, or SDK license keys. The operator must supply these components privately from software and devices they are lawfully entitled to use.

Do not commit any extracted file. The relevant paths are covered by `.gitignore`.

## Requirements

- A lawfully obtained VTech APK/XAPK compatible with your camera.
- Go 1.23, `unzip`, `file`, and `sha256sum` or `shasum`.
- Android SDK Build Tools providing `apksigner` and `aapt`.
- An ARM64 Android device or runtime that you are authorized to inspect when preparing the optional bionic rootfs.

Prefer the [official MyVTech Baby Pro Google Play listing](https://play.google.com/store/apps/details?id=com.cams.vtech.mvb.pro) or another source you are legally permitted to use. Do not download APKs from untrusted mirrors.

## Automated library extraction

The repository includes an extractor that downloads an operator-selected HTTPS URL or accepts an existing APK/XAPK, finds the ARM64 split, verifies the required `.so` files, and invokes the Go secret decoder:

```bash
# Automatic: pinned EFF apkeep downloads package com.cams.vtech.mvb.pro
# through its APKPure integration, then extracts the ARM64 split.
scripts/fetch-extract-apk-libs.sh

# Existing local APK/XAPK
scripts/fetch-extract-apk-libs.sh --file /private/path/MyVTechBabyPro.xapk

# Concrete operator-selected lawful HTTPS source
scripts/fetch-extract-apk-libs.sh --url 'https://example.invalid/path/MyVTechBabyPro.xapk'
```

Automatic mode runs the EFF `apkeep` 1.0.0 container pinned to registry digest `sha256:746390416931dc8d0e3b968d42ef62875836106e3d319608aa984d652ac50079` and requests the `arm64-v8a` variant from APKPure. Before extraction, the script verifies every candidate APK with `apksigner`, requires a pinned VTech signing-certificate digest, and checks the Android package identity with `aapt`. The Pro package supplies the SDK libraries; when it has no `libsecrets.so`, the script downloads the compatible `com.cams.vtech.mvb` package as a local fallback. It writes libraries to ignored `device_apk_libs/`, the SDK license to `LICENSE_KEY.txt`, and the OAuth client values to `.env.cloud-generated`. All private outputs use mode 0600 and their contents are never printed. Use `--license-output` and `--cloud-env-output` to override the private output paths. Add `--keep-download` only when retaining the package locally is necessary.

The manual process below explains exactly what the script does.

## 1. Locate the ARM64 APK

An XAPK is normally a ZIP archive containing a base APK and architecture/locale split APKs:

```bash
mkdir -p private-extract/xapk
unzip MyVTechBabyPro.xapk -d private-extract/xapk
find private-extract/xapk -maxdepth 1 -type f -name '*.apk' -print
```

The ARM64 libraries are commonly stored in a split named similarly to:

```text
config.arm64_v8a.apk
```

Some releases instead keep them directly in the base APK. APK files are ZIP archives, so no Android decompiler is needed for this step.

Inspect candidates without extracting them:

```bash
unzip -l private-extract/xapk/config.arm64_v8a.apk | grep 'lib/arm64-v8a/.*\.so$'
```

If that split does not exist, run the same command against the base APK.

## 2. Extract only the required SDK libraries

From an ARM64 split:

```bash
mkdir -p device_apk_libs

unzip -j private-extract/xapk/config.arm64_v8a.apk \
  'lib/arm64-v8a/libTUTKGlobalAPIs.so' \
  'lib/arm64-v8a/libIOTCAPIs.so' \
  'lib/arm64-v8a/libAVAPIs.so' \
  'lib/arm64-v8a/libsCHL.so' \
  'lib/arm64-v8a/libsodium.so' \
  'lib/arm64-v8a/libsecrets.so' \
  -d device_apk_libs
```

If the files are in the base APK, replace the APK path accordingly.

`libsCHL.so` is used by VM901-era SDK builds but may not exist in every newer release. Do not combine libraries from unrelated application versions: their private ABI must match.

Expected private directory:

```text
device_apk_libs/
├── libTUTKGlobalAPIs.so
├── libIOTCAPIs.so
├── libAVAPIs.so
├── libsCHL.so
├── libsodium.so
└── libsecrets.so
```

## 3. Verify architecture and record local hashes

```bash
file device_apk_libs/*.so
```

Each library should report an ARM aarch64/ARM64 Android ELF object. Reject x86, x86-64, and 32-bit ARM variants.

Record hashes locally so accidental version mixing is visible:

```bash
if command -v sha256sum >/dev/null; then
  sha256sum device_apk_libs/*.so > device_apk_libs/SHA256SUMS.local
else
  shasum -a 256 device_apk_libs/*.so > device_apk_libs/SHA256SUMS.local
fi
```

`SHA256SUMS.local` is private build metadata and should not be committed because it can fingerprint the proprietary application build.

## 4. Prepare a minimal private bionic rootfs

The Go+cgo executable is built for Android/bionic ARM64 because the SDK libraries are Android binaries. The Docker runtime therefore needs a minimal bionic filesystem containing the dynamic linker and runtime dependencies.

On an authorized ARM64 Android device with suitable shell access, create a private staging directory and copy only the required runtime files. Exact locations vary by Android version; common sources include:

```text
/system/bin/linker64
/apex/com.android.runtime/lib64/bionic/
/apex/com.android.runtime/lib64/libc++.so
/system/lib64/liblog.so
/system/lib64/libutils.so
/system/lib64/libcutils.so
/system/lib64/libbase.so
/system/lib64/libnetd_client.so
```

For example, when authorized root access is available:

```bash
mkdir -p private-extract/bionic-rootfs

adb exec-out su -c "tar -hcf - \
  /apex/com.android.runtime \
  /system/bin/linker64 \
  /system/lib64/liblog.so \
  /system/lib64/libutils.so \
  /system/lib64/libcutils.so \
  /system/lib64/libbase.so \
  /system/lib64/libnetd_client.so \
  2>/dev/null" \
  | tar -xf - -C private-extract/bionic-rootfs

mkdir -p private-extract/bionic-rootfs/{proc,sys,dev,data/local/tmp,system/etc,etc}
tar -czf "$HOME/bionic-rootfs.tar.gz" \
  -C private-extract bionic-rootfs
```

The `-h` option dereferences Android's absolute symlinks. Verify the resulting archive before using it:

```bash
tar -tzf "$HOME/bionic-rootfs.tar.gz" | sed -n '1,80p'
```

Never publish this archive. It contains Android runtime files with their own licenses and redistribution conditions.

## 5. Recover local application values

`vtech-vm901 extract-app-secrets` parses the section-header-stripped AArch64 ELF through its program headers and dynamic tables. It locates the exported `getTkLK`, `getTkClientI`, and `getTkClientS` JNI getters, decodes their ARM64 `ADRP`/`ADD` blob references and loop lengths, and performs the application XOR operation locally.

```bash
go run ./cmd/vtech-vm901 extract-app-secrets \
  --library device_apk_libs/libsecrets.so \
  --license-output LICENSE_KEY.txt \
  --cloud-env-output .env.cloud-generated
```

The command prints only a generic success message. `LICENSE_KEY.txt` and `.env.cloud-generated` are ignored and written with mode 0600.

## 6. Build without adding private files to Git

After preparing `device_apk_libs/`, `LICENSE_KEY.txt`, and the rootfs archive:

```bash
cd bridge/docker
ROOTFS_TARBALL="$HOME/bionic-rootfs.tar.gz" ./build-context.sh
docker build -t vtech-vm901-bridge:local .
```

Before every commit, verify that private artifacts remain untracked:

```bash
git status --short
git ls-files | grep -E '\.(apk|xapk|so)$|LICENSE_KEY|bionic-rootfs' && {
  echo 'ERROR: private runtime artifact is tracked' >&2
  exit 1
} || true
```
