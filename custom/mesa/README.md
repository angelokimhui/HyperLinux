# Mesa (Turnip / Freedreno) with kgsl for Adreno 830

HyperLinux needs a Mesa that can talk to the Adreno 830 through Android's
`/dev/kgsl-3d0` node. Stock Debian 13 (trixie) Mesa cannot:

- trixie ships Mesa 25.0.x, which predates Adreno 8xx (`a8xx` / `a830`) support;
- Debian's Mesa builds omit the kgsl kernel-mode driver, so Turnip only probes
  `/dev/dri/renderD128` (the msm_drm display node) and finds no GPU;
- Mesa 26 only builds the `libdril_dri.so` / `kgsl_dri.so` Gallium target when
  GLX is DRI or the X11 platform is enabled, even when only Wayland + kgsl are
  wanted.

This directory is the **custom Mesa component** of HyperLinux: pinned upstream
source + the small build-time patches we apply + the build recipe. It is not a
vendored copy of Mesa (the source tree is ~400 MB); the build script downloads
the pinned tarball, verifies its SHA-256, applies `patches/*.patch`, and builds
into a staging directory.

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
  (`libdril_dri.so`, which provides `kgsl_dri.so` / `msm_dri.so` / `zink_dri.so`)
  when `freedreno-kmds` contains `kgsl`, without requiring X11 or GLX.

## Build

Run inside the staged Debian 13 arm64 rootfs as root (see
`dev/enter-chroot.sh`). The script expects the stage mounted at `/mnt/host`
and writes:

- `/mnt/host/mesa-src` — extracted + patched source
- `/mnt/host/mesa-build` — Meson/Ninja build tree
- `/mnt/host/mesa-install` — staged runtime files (`usr/lib/...`)

```sh
sh /mnt/host/custom/mesa/build.sh
```

The key flags are:

```
-Dplatforms=wayland
-Dgallium-drivers=freedreno,zink
-Dvulkan-drivers=freedreno
-Dfreedreno-kmds=kgsl
-Dglx=disabled -Dllvm=disabled -Dtools=
-Dbuildtype=release -Dstrip=true
```

`libvulkan_freedreno.so` (Turnip) is the driver Denial uses for both its
compositor and Flutter shell on this device. Verified inside the chroot:
`vulkaninfo --summary` reports `Adreno (TM) 830` / `turnip Mesa driver` /
`Mesa 26.3.3`.

## Runtime payload

The shipped `hyperlinux-mesa-kgsl-<version>.tar.zst` payload contains the
runtime files from `mesa-install`:

- `usr/lib/aarch64-linux-gnu/libvulkan_freedreno.so`
- `usr/lib/aarch64-linux-gnu/libgallium-26.3.3.so`
- `usr/lib/aarch64-linux-gnu/libEGL.so.1.0.0`
- `usr/lib/aarch64-linux-gnu/libGLESv2.so.2.0.0`
- `usr/lib/aarch64-linux-gnu/libgbm.so.1.0.0`
- `usr/lib/aarch64-linux-gnu/gbm/dri_gbm.so`
- `usr/lib/aarch64-linux-gnu/dri/libdril_dri.so` (+ `kgsl_dri.so`, `msm_dri.so`, `zink_dri.so` symlinks)
- `usr/share/vulkan/icd.d/freedreno_icd.aarch64.json`

Installing the payload over the Debian Mesa package is intentional: Debian's
Mesa remains as the llvmpipe software fallback, while the payload supplies
Turnip with kgsl.
