# Notices and source provenance

## Project license

The source code and documentation in this repository are published under the MIT License. See [LICENSE](LICENSE).

The MIT License applies only to material distributed in this repository. It does not grant rights to VTech applications, TUTK/ThroughTek SDK libraries or licenses, Android system files, firmware, account data, or other third-party artifacts.

## Source provenance

The initial native bridge and Docker wrapper were adapted from public interoperability research in:

- https://github.com/JonGilmore/vtech-baby-pro-bridge
- upstream revision observed during this work: `16e52da`

This project adds VM901-specific authentication, cloud integration, application-secret extraction, Android/ARM64 Go+cgo packaging, media handling, tests, and deployment automation.

Additional third-party components and their licenses are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

## Artifact and release policy

Repository commits, GitHub releases, packages, and published container images must not include:

- VTech APK/XAPK files or decompiled application source;
- TUTK/VTech proprietary shared libraries;
- recovered SDK license keys or OAuth values;
- account tokens, camera passwords, auth keys, UID values, email addresses, merchant authorization values, or request captures;
- Android root filesystems, firmware, patched applications, or device dumps.

The build scripts acquire or extract required private runtime inputs locally. Generated files are gitignored and remain on the operator's machine. Locally assembled container images contain proprietary SDK libraries and must not be pushed to a public registry.
