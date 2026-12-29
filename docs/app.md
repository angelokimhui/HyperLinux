# HyperLinux app (shipping vehicle)

HyperLinux is delivered as a **standalone Android app** (`com.angelokimhui.hyperlinux`). Termux is never required for users — it is only a development scratch shell on the maintainer's phone.

## What the app owns

- **UI:** tabs for **Linux** (status, Prepare, Switch to Linux, Return to HyperOS), **Logs** (streamed command output), **Settings** (rootfs/runtime source, diagnostics).
- **Payload management:** downloads/imports the Debian 13 arm64 rootfs tarball and the Mesa-kgsl runtime package from this repo's GitHub releases (or a user-picked file in shared `Download`), verifies SHA-256, and caches them in the shared Download folder so resets do not re-download.
- **Stage extraction:** as root, unpacks payloads into `/data/local/tmp/hyperlinux/` (`rootfs/`, `runtime/`, `config/`, `logs/`, `markers/`) — plain userdata, never system partitions.
- **Bundled scripts:** `scripts/hyperlinux-ctl.sh`, takeover/return, and probe scripts are copied from APK assets into the stage so app and CLI workflows cannot drift.
- **Session control:** runs the takeover script as root (temporary root via the device's root mechanism), shows live logs, and keeps **Return to HyperOS** available while the Linux session runs. No Termux, no adb, no shell required from the user.

## App flow

1. **First run:** check root + device prerequisites; offer **Download runtime** (rootfs + Mesa package) into shared `Download` and **Prepare stage**.
2. **Ready:** run preflight (root, kgsl, DRM, stage files, checksums, cooldown timer).
3. **Switch to Linux:** confirm dialog → `su -c sh <stage>/scripts/hyperlinux-ctl.sh switch --confirmed`.
4. **Session:** Denial WM runs inside the rootfs; the Volume Up + Volume Down chord (or the app's Return button) returns to HyperOS.
5. **Return:** the return path restores runtime state, restarts HyperOS services, verifies no crash/recovery entries, and starts the 3-minute cooldown.

## Packaging / CI

- **`app/`** — Android project (Java, no external UI libraries, same conventions as the Hyper-iOS app; minSdk 29, targetSdk 35, compileSdk 35, public non-secret keystore for CI signing).
- **`rootfs/`** — Debian 13 arm64 build recipe and manifest (pinned package list, Denial repo, Mesa-kgsl overlay).
- **`scripts/`** — on-device root scripts, synced into APK assets by Gradle.
- **Releases:** `ci-latest` rolling prerelease carries `HyperLinux-ci.apk`; tagged releases carry the APK + `hyperlinux-rootfs-<version>.tar.zst` + `hyperlinux-mesa-kgsl-<version>.tar.zst` with SHA-256 files.
- **No Termux dependency:** scripts must use only `/system/bin` tools plus binaries inside the rootfs/runtime payloads.

## Safety

The app never requests partition, storage-write, install-packages or reboot permissions beyond what the user-initiated download/root command path needs. All writes are confined to shared Download caches, `/data/local/tmp/hyperlinux/`, and volatile runtime state (see [safety.md](safety.md)).
