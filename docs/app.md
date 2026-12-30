# HyperLinux app (shipping vehicle)

HyperLinux ships as a **standalone Android app** (`com.angelokimhui.hyperlinux`). No external terminal app, adb, or shell is required by the user; the app itself runs the bundled root scripts through the device's temporary-root mechanism.

## What the app owns

- **UI:** status panel, live log, and actions: **Install / Update**, **Check**, **Switch to Linux**, **Return to HyperOS**, **Uninstall stage**, **Clear logs**.
- **Bundled bootstrap:** the APK embeds `scripts/*.sh` and the runtime `custom/` tree (helper binaries, rootfs config scripts, UCM/PipeWire/D-Bus files). Install always refreshes these into `/data/local/tmp/hyperlinux/` so the app and CLI workflows cannot drift.
- **Latest compiled payloads from GitHub:** the app queries the rolling `ci-latest` GitHub release of `angelokimhui/HyperLinux` (falling back to the latest release), downloads the published assets, verifies SHA-256 checksums, and installs them as root:
  - `hyperlinux-rootfs-arm64.tar.zst` — complete Debian 13 arm64 rootfs (Denial, desktop apps, custom Mesa kgsl, patched deniald, UCM/PipeWire configs).
  - `hyperlinux-scripts-custom-arm64.tar.gz` — latest `scripts/` + `custom/` tree.
  - `hyperlinux-helpers-arm64.tar.gz` — CI-rebuilt Android bionic helper binaries (demura, hang-kick, Bluetooth IBS/H4, network, AAudio audio bridge, return-chord, camera).
  - `hyperlinux-deniald-arm64` — latest patched `deniald` overlay (backup kept in rootfs `/root/denial-debian-backup`).
  - `hyperlinux-mesa-kgsl-arm64.tar.zst` — custom Mesa 26.3.3 kgsl runtime payload (also installed inside the rootfs image).
  - Each asset has a matching `.sha256` asset used for verification.
- **Rootfs updates:** a fresh install downloads and extracts the rootfs. Existing installs keep their rootfs unless it is missing; a release-marker file `.hyperlinux-release-id` allows future rootfs replacements when the release asset changes. To force a rootfs reinstall, use **Uninstall stage** and then **Install / Update**.
- **Stage layout:** `/data/local/tmp/hyperlinux/` (`rootfs/`, `scripts/`, `custom/`, `mesa-kgsl/`, `logs/`, `config/`, `markers/`, `install.properties`). This is plain userdata, never a system partition.

## Takeover / return workflow

1. **Install / Update** — fetches the latest release into the app cache, verifies checksums, and installs the stage; finishes by running `hyperlinux-ctl.sh check`.
2. **Check** — verifies root, device (`dada`), `/dev/kgsl-3d0`, `/dev/dri/card0`, rootfs, Denial, Mesa payload, audio/Bluetooth helpers and cooldown.
3. **Switch to Linux** — confirmation dialog then `su -c sh <stage>/scripts/hyperlinux-ctl.sh switch --confirmed`. The control script defaults to the full HyperLinux takeover:
   - `HYPERLINUX_FREEZE_FRAMEWORK=1` (keeps cellular PDN/Wi-Fi association by freezing `system_server` + phone processes while stopping display owners),
   - `HYPERLINUX_DEMURA=1` (panel calibration + HFC skip-blending planes),
   - `HYPERLINUX_AUDIO=1` (PipeWire + AAudio bridge through Android AudioReach to cs35l43),
   - `HYPERLINUX_BT=1` (IBS/H4 Bluetooth bridge + BlueZ),
   - `HYPERLINUX_NETDBUS=1`, `HYPERLINUX_BAREBONES=1` (stops non-essential Android init services and kills user apps while preserving the audio/Bluetooth/network/PDN path; services are restarted on return), `HYPERLINUX_HANKKICK=1`, `HYPERLINUX_LOG_SYNC=1`, `HYPERLINUX_HEALTH_CHECK=1`,
   - `HYPERLINUX_SESSION_TIMEOUT=0` (stays active until the user returns).
   Any of these can be overridden in the environment when invoking the ctl script manually.
4. **Return to HyperOS** — Volume Up + Volume Down held ~1 s, the supervisor's automatic timeout (if configured), or the app's **Return to HyperOS** button (`hyperlinux-ctl.sh return`).

## Full install and uninstall workflow

### Install (fresh device)

1. Build/install `HyperLinux.apk` from the repo's `ci-latest` release (or Actions artifacts).
2. Enable the device's temporary root, open HyperLinux, allow the root prompt.
3. Tap **Install / Update** — downloads the latest rootfs/helpers from GitHub, verifies checksums, extracts to `/data/local/tmp/hyperlinux/`.
4. Tap **Check** to confirm all prerequisites pass.
5. Tap **Switch to Linux** for a full takeover session; return with Volume Up + Volume Down.

### Update

- Install the newer APK (same stable signing key, so it updates in place) and tap **Install / Update**. Small overlays (scripts/custom, helpers, patched `deniald`, Mesa payload) are refreshed from the latest release; the rootfs is kept unless missing/changed.

### Uninstall

1. Open HyperLinux and tap **Uninstall stage**.
   - If a takeover session is active, the app requests a return to HyperOS and waits for the supervisor to finish (up to 90 s; return manually with the volume chord if needed).
   - It then unmounts any rootfs bind mounts under `/data/local/tmp/hyperlinux/rootfs`, removes `/data/local/tmp/hyperlinux/` (rootfs, payloads, helpers, logs), and clears the app's payload download cache.
   - No HyperOS partitions, settings, or persistent properties are touched.
2. Uninstall the **HyperLinux** app normally from Android Settings → Apps. Uninstalling the APK alone does not remove `/data/local/tmp/hyperlinux/`; use the in-app **Uninstall stage** button first.

## Packaging / CI

- **`app/`** — Android project (Java, no external UI libraries; minSdk 29, targetSdk 35, compileSdk 35). Bundles `scripts/` and `custom/` from the repo root as APK assets via a Gradle sync task. Signed with the repo's public non-secret `app/keystore/hyperlinux.p12` so every CI build has a stable signature.
- **`.github/workflows/ci.yml`** — builds debug/release APKs; publishes `HyperLinux.apk` and `hyperlinux-scripts-custom-arm64.tar.gz` (+ `.sha256`) to the rolling `ci-latest` prerelease.
- **`.github/workflows/android-helpers.yml`** — builds all bionic helper binaries with the Android NDK (including `custom/audio` and `custom/bluetooth`); publishes `hyperlinux-helpers-arm64.tar.gz` (+ `.sha256`) to `ci-latest`.
- **`.github/workflows/custom-build.yml`** — builds patched `deniald` in Debian 13 arm64; publishes `hyperlinux-deniald-arm64` (+ `.sha256`) to `ci-latest`.
- **`.github/workflows/rootfs-payload.yml`** — manual native ARM64 workflow that builds a fresh Debian 13 rootfs with Denial, desktop apps, custom Mesa kgsl and patched deniald; publishes `hyperlinux-rootfs-arm64.tar.zst` and `hyperlinux-mesa-kgsl-arm64.tar.zst` (+ `.sha256`) to `ci-latest`.
- **Releases:** `ci-latest` is the rolling prerelease consumed by the app; tagged releases can carry versioned copies of the same artifacts.

## Safety

- No partition, boot, vendor, system, or persistent-property writes.
- No root persistence: the app invokes `su` per operation using the device's temporary-root mechanism; reboot removes root.
- All app-managed files stay in `/data/local/tmp/hyperlinux/` and the app's private cache; uninstall removes them.
- See [safety.md](safety.md).
