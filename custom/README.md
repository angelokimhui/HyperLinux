# Custom components

Patches, build recipes and provisioning scripts for the device-specific pieces
HyperLinux ships, kept in-tree so the build is reproducible and forkable outside
this phone. The same tree is synced to the stage (`/data/local/tmp/hyperlinux/custom`,
seen as `/mnt/host/custom` inside the chroot).

| Directory | What it is |
|---|---|
| [`mesa/`](mesa/) | Custom Mesa 26.3.3 (Turnip + zink with `-Dfreedreno-kmds=kgsl` for Adreno 830): build patches, `build.sh`, `install.sh` (GLVND/EGL fix + payload packaging), runtime env |
| [`rootfs/`](rootfs/) | Debian 13 trixie arm64 rootfs provisioning: `provision.sh`, Denial signed-repo setup, headless diagnostic |

## What is patched / custom-built

| Item | Where | Why |
|---|---|---|
| Mesa 26.3.3 `0001-build-dril-with-kgsl.patch` | `mesa/patches/` | Build `libdril_dri.so` (+ `zink_dri.so`) with Wayland-only + kgsl, no X11/GLX |
| Mesa build recipe | `mesa/build.sh` | Pinned tarball (SHA-256) + flags: `-Dfreedreno-kmds=kgsl -Dgallium-drivers=freedreno,zink,softpipe -Dvulkan-drivers=freedreno -Dglvnd=disabled -Dplatforms=wayland` (`softpipe` = software fallback) |
| Mesa install / payload | `mesa/install.sh` | Replaces Debian GLVND wrappers so `libEGL.so.1`/`libGLESv2.so.2` use our 26.3.3 libs; packages `/mnt/host/mesa-kgsl`; backs up Debian Mesa to `/root/mesa-debian-backup` |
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
  `TEST_ONLY` state; pre-takeover it cannot apply the atomic commit because
  SurfaceFlinger owns DRM master.
- `--software-rendering` uses `kms_swrast` over `softpipe` (verified: `GL Renderer: "softpipe"`).

## Related runtime scripts (not in `custom/`)

- `scripts/hyperlinux-takeover.sh` — guarded takeover/return supervisor; sets
  the Denial GPU env above and starts `denial-session` (mobile profile).
- `dev/enter-chroot.sh` — development chroot helper with bind mounts.
- `dev/build-mesa-kgsl.sh` — wrapper for `custom/mesa/build.sh`.
