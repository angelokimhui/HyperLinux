# Backend bring-up status (pre-takeover)

Development scratch stage: `/data/local/tmp/hyperlinux/` on the maintainer's phone. All checks below were done inside a plain `chroot` while HyperOS stayed running on the real screen — **no takeover, no service stops, no system writes**.

## Device facts

- Kernel: `6.6.118-android15-8-g0908354dac1b-ab16143355-4k` (aarch64 GKI).
- Temporary root: `su` works (uid 0, `u:r:ksu:s0`), SELinux Enforcing.
- DRM: `/dev/dri/card0` (msm_drm, SDE) with connector `card0-DSI-1` mode `1200x2670x120cmd`, plus `renderD128`; `/dev/kgsl-3d0` present (`Adreno830v2`).
- Input: `/dev/input/event0..10` (touch/keys).
- Kernel config: `CONFIG_CGROUPS=y`, `CONFIG_NAMESPACES=y`, **no `CONFIG_USER_NS`**, **no `CONFIG_PID_NS`**, **no `CONFIG_KEXEC`**.
  - Consequence: use plain `chroot` + bind mounts (no user/PID namespaces, no systemd-as-PID1); Denial's no-systemd launcher path is required.
- `/data/local/tmp` is `shell_data_file`; a root-created subdirectory needs the Termux app SELinux context (`chcon u:object_r:app_data_file:s0:c16,c257,c512,c768`) for Termux-user access during development. The shipped app manages its own stage via root.
- Backlight: `/sys/class/backlight/panel0-backlight` (max 8191).

## Rootfs

- Debian 13 (trixie) arm64 rootfs from `debuerreotype/docker-debian-artifacts` (`dist-arm64v8/trixie/oci/blobs/rootfs.tar.gz`, 48 MB compressed, ~149 MB unpacked before packages).
- Extracted to `/data/local/tmp/hyperlinux/rootfs` with numeric ownership.
- `chroot` with bind mounts `/dev`, `/proc`, `/sys`, `/dev/pts`, tmpfs `/run`, `/tmp`; DNS via `/etc/resolv.conf` (`1.1.1.1`, `8.8.8.8`).
- Denial installed from the signed first-party APT repo (fingerprint `AE4108FA5E91E26BE0EE331E0F5B3AD16E023091`): **denial 0.7.12-1** + **denial-flutter-engine 0.7.12-1** (rootfs ~1.3 GB after deps).
- `denial-session --check` passes: compositor, control client, Flutter bundle, output config, DRM `/dev/dri/card0`, render device `/dev/dri/card0`, driver `msm_drm`, Mesa rendering hardware/default, desktop profile (set `DENIAL_SHELL_PROFILE=mobile` for phone shell), Xwayland.

## GPU / Vulkan

- Debian trixie Mesa 25.0.7 does **not** support Adreno 830 (`a8xx`), and Debian's Mesa build omits the kgsl KMD (`/dev/kgsl-3d0` string absent from `libvulkan_freedreno.so` / `libdril_dri.so`).
- Trixie-backports has Mesa 26.1.6 (arm64); it knows `a830` but still has no kgsl KMD compiled in (Turnip only probes `/dev/dri/renderD128` msm_drm SDE and finds no physical GPU).
- Termux's `mesa-vulkan-icd-freedreno` 26.3.3 (bionic, kgsl enabled) **does** enumerate `Adreno (TM) 830` via Turnip on this kernel — so kgsl + Turnip works on the device.
- Action: build Mesa 26.3.3 from source for Debian/glibc with `-Dfreedreno-kmds=kgsl -Dgallium-drivers=freedreno,zink -Dvulkan-drivers=freedreno` and install into the rootfs; this becomes the `hyperlinux-mesa-kgsl` payload shipped by the app.

## KMS / Denial backend test

- `deniald --device /dev/dri/card0` (TEST_ONLY mode without `--flutter-bundle`) cannot acquire the DRM device while SurfaceFlinger owns master (`EAGAIN`); this is expected before takeover.
- `seatd` inside the chroot cannot activate a VT (`/dev/tty0` absent on Android), so the session must use libseat's builtin backend (or run directly with root DRM master) once HyperOS userspace is stopped.
- Full Denial modeset/UI verification therefore belongs to the first guarded takeover; all non-display checks are done here first.

## Next

1. Finish Mesa-kgsl build, verify `vulkaninfo` shows Adreno 830 inside the chroot.
2. Package rootfs + Mesa overlay, add payload manifest/checksums.
3. Port takeover/return scripts (Hyper-iOS safety rules) and run a guarded takeover test.
