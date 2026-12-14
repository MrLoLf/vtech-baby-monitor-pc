# Security policy

## Authorized use only

Use this project only with cameras and accounts you own or are explicitly authorized to test. Do not use it to discover, connect to, monitor, or modify third-party devices.

## Never publish or commit

- camera UID, AV password, or auth key;
- VTech account credentials or OAuth tokens;
- TUTK SDK license keys;
- vendor client secrets, encryption keys, or KMS envelopes;
- APKs, proprietary `.so` files, firmware, rootfs images, or patched apps;
- packet/TLS captures containing identifiers or payloads.

The bridge suppresses sensitive diagnostics by default. `VTECH_DEBUG_KEYS=1`, `VTECH_DEBUG_SDK=1`, `VTECH_DEBUG_IDENTIFIERS=1`, and `VTECH_DEBUG_MEDIA=1` are for isolated debugging only; resulting logs must be treated as secrets and deleted after use.

## Network isolation

Run the bridge on a trusted LAN/VLAN. RTSP and go2rtc endpoints are not configured with authentication by this repository. Do not expose ports 1984, 8554, or 8555 directly to the Internet.

Never create a Docker subnet overlapping the physical LAN. The original research accidentally disrupted host routing this way.

## Reporting vulnerabilities

Do not open a public issue containing a working universal credential, access token, private device identifier, or an exploit against deployed cameras. Contact the repository owner privately and coordinate disclosure with the affected vendor. In France, CERT-FR can also coordinate vulnerability reports: https://cert.ssi.gouv.fr/signalements/
