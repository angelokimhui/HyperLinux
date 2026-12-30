# Custom components

Patches, build recipes and provisioning scripts for the device-specific pieces
HyperLinux ships, kept in-tree so the build is reproducible and forkable outside
this phone. The same tree is synced to the stage (`/data/local/tmp/hyperlinux/custom`,
seen as `/mnt/host/custom` inside the chroot).

| Directory | What it is |
|---|---|
| [`mesa/`](mesa/) | Custom Mesa 26.3.3 (Turnip + zink with `-Dfreedreno-kmds=kgsl` for Adreno 830): build patches, `build.sh`, `install.sh` (GLVND/EGL fix + payload packaging), runtime env |
| [`denial/`](denial/) | Patched Denial 0.7.12 compositor: `patches/0001-msm-prefer-plane-129.patch` (Xiaomi 15 msm_drm primary-plane selection), `build.sh`, `install.sh` |
| [`rootfs/`](rootfs/) | Debian 13 trixie arm64 rootfs provisioning: `provision.sh`, Denial signed-repo setup, `90-hyperlinux.conf` outputs config/drop-in, headless diagnostic |
| [`return-chord/`](return-chord/) | Static volume-key return monitor (`hyperlinux-return-chord`, bionic/aarch64) built from source: reads `/dev/input/event*` and writes `return.request` after holding Volume Up+Down for 1 s |
| [`camera/`](camera/) | Android-side Camera2 NDK camera handover helper (`hyperlinux-camera`): lens capabilities + NV12 preview/still bridge over a stage socket (verified `--capabilities` pre-takeover) |
| [`audio/`](audio/) | Android-side AAudio bridge helper (`hyperlinux-audio-bridge`): reads PipeWire `pipe-tunnel` FIFO (`/run/hyperlinux/audio.pcm`) and streams S16 stereo 48 kHz through AudioFlinger/AudioReach to the cs35l43 speaker amps. Needed because the downstream ALSA card is control-only (dummy CPU DAIs, no DMA) |
| [`bluetooth/`](bluetooth/) | IBS/H4 UART bridge (`hyperlinux-btattach`): raw `ttyHS0` at 8 Mbaud (BOTHER + CRTSCTS) ↔ PTY with kernel `N_HCI`/H4, handling Qualcomm IBS `0xFD/0xFE/0xFC` markers that generic H4 rejects (`-84`). Creates `hci0` for BlueZ |
| [`demura/`](demura/) | Panel demura helper (`hyperlinux-demura`): snapshots live HyperOS calibration/HFC skip-blending planes and pre-attaches them before Denial starts (adapts Hyper-iOS MIT panel relay; `--apply` added) |

## What is patched / custom-built

| Item | Where | Why |
|---|---|---|
| Mesa 26.3.3 `0001-build-dril-with-kgsl.patch` | `mesa/patches/` | Build `libdril_dri.so` (+ `zink_dri.so`) with Wayland-only + kgsl, no X11/GLX |
| Mesa build recipe | `mesa/build.sh` | Pinned tarball (SHA-256) + flags: `-Dfreedreno-kmds=kgsl -Dgallium-drivers=freedreno,zink,softpipe -Dvulkan-drivers=freedreno -Dglvnd=disabled -Dplatforms=wayland` (`softpipe` = software fallback) |
| Mesa install / payload | `mesa/install.sh` | Replaces Debian GLVND wrappers so `libEGL.so.1`/`libGLESv2.so.2` use our 26.3.3 libs; packages `/mnt/host/mesa-kgsl`; backs up Debian Mesa to `/root/mesa-debian-backup` |
| Denial `0001-msm-prefer-plane-129.patch` | `denial/patches/` | Xiaomi 15 msm_drm plane 97 rejects atomic commits on the DSI CRTC with `EINVAL`; prefer plane 129 (the one SurfaceFlinger uses) |
| Denial build/install | `denial/build.sh`, `denial/install.sh` | Pinned v0.7.12 source + cargo build of `deniald`; distribution binary backed up to `/root/denial-debian-backup` |
| Denial outputs config | `rootfs/90-hyperlinux.conf` | Installed as `/etc/denial/outputs.conf.d/90-hyperlinux.conf` and `/root/.config/denial/outputs.conf`: disables msm_drm `Virtual-1`/`Virtual-2`, sets `primary=DSI-1` and `scale=DSI-1,2.5` (480 dpi = 3x) |
| Return chord monitor | `return-chord/` | Replaces buffered `getevent` parsing: works around missing `getevent` flush and requires a 1 s Volume Up+Down hold (armed before takeover; `HYPERLINUX_CHORD_MS` overrides) |
| Camera handover helper | `camera/` | Android Camera2 NDK bridge for lenses/preview/stills (Linux consumer wiring pending); camera services restart on return |
| Denial GPU env | `mesa/README.md`, `scripts/hyperlinux-takeover.sh` | `MESA_LOADER_DRIVER_OVERRIDE=zink` + `VK_DRIVER_FILES=.../freedreno_icd.aarch64.json` + `LIBSEAT_BACKEND=builtin` + `SEATD_VTBOUND=0` (GLES via zink → Turnip; Flutter Impeller via Turnip) |
| Rootfs provisioning | `rootfs/` | Reproducible Denial install from signed repo + runtime packages |

## Runtime path on Xiaomi 15 (`dada`)

- Adreno 830 is reachable only through `/dev/kgsl-3d0` (Android KGSL). The
  msm_drm node (`/dev/dri/card0`) is display-only for our purposes.
- Mesa 26.3.3 Turnip (Vulkan) supports kgsl; Mesa's Gallium freedreno driver
  does not have a kgsl winsys, so GLES/EGL goes through **zink** over Turnip.
- `vulkaninfo` → `Adreno (TM) 830` / `turnip Mesa driver` / `Mesa 26.3.3`.
- `eglinfo -B -p gbm` with the env above → `zink Vulkan 1.4(Adreno (TM) 830 (MESA_TURNIP))`.
- `deniald` (GLES compositor) initializes EGL/GLES and reaches the atomic KMS
  `TEST_ONLY` state. On the stock kernel HyperOS SurfaceFlinger owns DRM master
  until takeover; the plane-selection patch makes Denial choose plane 129 for
  DSI-1 (see `denial/README.md`). The full on-screen mobile-session test is
  still pending.
- `--software-rendering` uses `kms_swrast` over `softpipe` (verified: `GL Renderer: "softpipe"`).

## Off-device builds

Do not compile large components on the phone when it is hot/charging slowly:
`.github/workflows/custom-build.yml` builds the patched `deniald` in a Debian 13
arm64 container on an ARM64 GitHub Actions runner (`workflow_dispatch` or
changes under `custom/denial/`) and uploads the `deniald-hyperlinux-aarch64`
artifact. The small Android helper binaries in `custom/return-chord/bin/` and
`custom/camera/bin/` are checked in; rebuild them with their `build.sh`
scripts (Android NDK clang) only when their sources change.

## Related runtime scripts (not in `custom/`)

- `scripts/hyperlinux-takeover.sh` — guarded takeover/return supervisor; sets
  the Denial GPU env above and starts `denial-session` (mobile profile).
- `dev/enter-chroot.sh` — development chroot helper with bind mounts.
- `dev/build-mesa-kgsl.sh` — wrapper for `custom/mesa/build.sh`.
