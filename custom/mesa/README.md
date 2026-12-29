# Mesa (Turnip / Freedreno + zink) with kgsl for Adreno 830

HyperLinux needs a Mesa that can talk to the Adreno 830 through Android's
`/dev/kgsl-3d0` node. Stock Debian 13 (trixie) Mesa cannot:

- trixie ships Mesa 25.0.x, which predates Adreno 8xx (`a8xx` / `a830`) support;
- Debian's Mesa builds omit the kgsl kernel-mode driver, so Turnip only probes
  `/dev/dri/renderD128` (the msm_drm display node) and finds no GPU;
- Mesa 26 only builds the `libdril_dri.so` / `zink_dri.so` Gallium target when
  GLX is DRI or the X11 platform is enabled, even when only Wayland + kgsl are
  wanted;
- Debian's `libEGL.so.1` / `libGLESv2.so.2` are GLVND wrappers that dispatch
  to `libEGL_mesa.so.0` / `libGLESv2_mesa.so.0` from the Debian Mesa version,
  so simply copying newer Mesa libraries in leaves EGL on the old Mesa.

This directory is the **custom Mesa component** of HyperLinux: pinned upstream
source + the small build-time patches we apply + the build/install recipe. It
is not a vendored copy of Mesa (the source tree is ~400 MB); the build script
downloads the pinned tarball, verifies its SHA-256, applies
`patches/*.patch`, and builds into a staging directory.

## Upstream

- Project: [Mesa3D/mesa](https://gitlab.freedesktop.org/mesa/mesa) (GitHub mirror: [Mesa3D/mesa](https://github.com/Mesa3D/mesa))
- Version: **26.3.3** (`https://archive.mesa3d.org/mesa-26.3.3.tar.xz`)
- SHA-256: `36d5dd6f96244ceb3ab27e93cd20da63c8c57800151d032955d4d7adc81df025`

To maintain a public fork, fork `Mesa3D/mesa`, check out tag `mesa-26.3.3`,
and apply the patches in `patches/` (or copy them into a `hyperlinux/kgsl`
branch). This directory stays the source of truth for the patches and the
exact configure flags.

## Patches

- `patches/0001-build-dril-with-kgsl.patch` — build the Gallium `dril` target
  (`libdril_dri.so`, which provides the `zink_dri.so` / `msm_dri.so` /
  `kgsl_dri.so` / `kms_swrast_dri.so` / `swrast_dri.so` symlinks) when
  `freedreno-kmds` contains `kgsl`, without requiring X11 or GLX.

No changes to Mesa's graphics code are needed: Mesa 26.3.3 already has Turnip's
kgsl backend (`src/freedreno/vulkan/tu_knl_kgsl.cc`) and zink's GBM/EGL path.

## How Denial uses it on the Xiaomi 15

Mesa 26.3.3 has **no Gallium freedreno kgsl winsys** (only Turnip Vulkan has
kgsl). So on this device:

- **Flutter (Impeller / Slimpeller)** renders with Vulkan directly through
  Turnip on `/dev/kgsl-3d0`.
- **Denial's compositor** renders GLES through EGL/GBM, which we route through
  **zink**: GLES → zink (Gallium) → Vulkan → Turnip → `/dev/kgsl-3d0`.

Required runtime environment (set by `scripts/hyperlinux-takeover.sh`):

```
MESA_LOADER_DRIVER_OVERRIDE=zink
VK_DRIVER_FILES=/usr/share/vulkan/icd.d/freedreno_icd.aarch64.json
LIBSEAT_BACKEND=builtin
SEATD_VTBOUND=0
```

With that, inside the chroot (even before takeover, without DRM master):

- `eglinfo -B -p gbm` reports
  `OpenGL ES profile renderer: zink Vulkan 1.4(Adreno (TM) 830 (MESA_TURNIP))`,
  `OpenGL ES profile version: OpenGL ES 3.2 Mesa 26.3.3`;
- `vulkaninfo --summary` reports `Adreno (TM) 830` / `turnip Mesa driver` /
  `Mesa 26.3.3`;
- `deniald --device /dev/dri/card0 --output-config /etc/denial/outputs.conf`
  gets all the way to `testing initial atomic scanout state` and only fails
  then fails in cleanup (`crtc::Handle(271) has no active mode to restore`)
  because SurfaceFlinger still holds DRM master and the atomic commit cannot
  be applied. After takeover stops HyperOS's display owners it is expected to
  proceed (first guarded takeover test pending).

Without `MESA_LOADER_DRIVER_OVERRIDE=zink`, EGL tries the freedreno `msm`
Gallium driver on the msm_drm node (no GPU winsys on this kernel) and fails.
`--software-rendering` (Denial's `kms_swrast` over Mesa **softpipe**, built
with `-Dllvm=disabled`) is the fallback; it needs `softpipe` in
`-Dgallium-drivers`.

## Build

Run inside the staged Debian 13 arm64 rootfs as root (see
`dev/enter-chroot.sh`). The scripts expect the stage mounted at `/mnt/host`
and write:

- `/mnt/host/mesa-src` — extracted + patched source
- `/mnt/host/mesa-build` — Meson/Ninja build tree
- `/mnt/host/mesa-install` — staged runtime files (`usr/lib/...`)

```sh
sh /mnt/host/custom/mesa/build.sh     # download/verify/patch/build/install to stage
sh /mnt/host/custom/mesa/install.sh   # package payload + install into the rootfs
```

The key flags are:

```
-Dplatforms=wayland
-Dgallium-drivers=freedreno,zink,softpipe
-Dvulkan-drivers=freedreno
-Dfreedreno-kmds=kgsl
-Dglvnd=disabled -Dglx=disabled -Dllvm=disabled -Dtools=
-Dbuildtype=release -Dstrip=true
```

## Install (`install.sh`)

`install.sh` does two things:

1. Packages the runtime payload at `/mnt/host/mesa-kgsl`
   (`$STAGE/mesa-kgsl`, the directory the app control script checks for).
2. Installs it into the rootfs, preserving Debian's Mesa in
   `/root/mesa-debian-backup`:
   - removes the Debian GLVND wrappers (`libEGL.so.1.1.0`,
     `libEGL_mesa.so.0*`, `libGLESv2.so.2.1.0`, `libGLESv1_CM.so.1.1.0`) and
     points `libEGL.so.1` / `libGLESv2.so.2` / `libGLESv1_CM.so.1` at our
     `libEGL.so.1.0.0` / `libGLESv2.so.2.0.0` / `libGLESv1_CM.so.1.1.0`;
   - moves Debian's `libgallium-<other>.so` and `dri/` directory to the backup,
     installs our `libgallium-26.3.3.so`, `dri/` (with a `.hyperlinux-mesa`
     marker) and `gbm/dri_gbm.so`;
   - installs `libgbm.so.1`, `libvulkan_freedreno.so`, drirc defaults and the
     Vulkan ICD `/usr/share/vulkan/icd.d/freedreno_icd.aarch64.json`.

This GLVND fix matters: with the Debian wrappers left in place, EGL loads
Debian Mesa 26.1.6 next to our 26.3.3 GBM/Gallium and `eglInitialize` fails
with `failed to add any EGLConfigs`.

## Runtime payload (`/mnt/host/mesa-kgsl`)

- `usr/lib/aarch64-linux-gnu/libvulkan_freedreno.so` (Turnip)
- `usr/lib/aarch64-linux-gnu/libgallium-26.3.3.so`
- `usr/lib/aarch64-linux-gnu/libEGL.so.1.0.0` + `libEGL.so.1` symlink
- `usr/lib/aarch64-linux-gnu/libGLESv2.so.2.0.0` + `libGLESv2.so.2` symlink
- `usr/lib/aarch64-linux-gnu/libGLESv1_CM.so.1.1.0` + `libGLESv1_CM.so.1` symlink
- `usr/lib/aarch64-linux-gnu/libgbm.so.1.0.0` + `libgbm.so.1` symlink
- `usr/lib/aarch64-linux-gnu/gbm/dri_gbm.so`
- `usr/lib/aarch64-linux-gnu/dri/libdril_dri.so` (+ `zink_dri.so`, `msm_dri.so`, `kgsl_dri.so`, `swrast_dri.so`, `kms_swrast_dri.so` symlinks)
- `usr/share/vulkan/icd.d/freedreno_icd.aarch64.json`
- `usr/share/drirc.d/00-{mesa,turnip,zink,msm}-defaults.conf`

Installing the payload over the Debian Mesa package is intentional: Debian's
Mesa files remain backed up in `/root/mesa-debian-backup` for rollback, while
the payload supplies Turnip with kgsl, zink, and the `softpipe`/`kms_swrast`
software fallback.
