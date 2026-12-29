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
- `denial-session --check` passes: compositor, control client, Flutter bundle, output config, DRM `/dev/dri/card0`, render device `/dev/dri/card0`, driver `msm_drm`, Mesa rendering hardware/default, shell profile `mobile`, Flutter renderer `impeller (Slimpeller)`, Xwayland.
- Rootfs provisioning scripts live in [`custom/rootfs/`](../custom/rootfs/).

## GPU / Vulkan / EGL

- Debian trixie Mesa 25.0.7 does **not** support Adreno 830 (`a8xx`), and Debian's Mesa build omits the kgsl KMD. Trixie-backports Mesa 26.1.6 knows `a830` but still has no kgsl KMD compiled in.
- **Custom Mesa 26.3.3** is built from pinned upstream source with `-Dfreedreno-kmds=kgsl -Dgallium-drivers=freedreno,zink -Dvulkan-drivers=freedreno -Dglvnd=disabled` via [`custom/mesa/build.sh`](../custom/mesa/build.sh) (patch `0001-build-dril-with-kgsl.patch`) and installed with [`custom/mesa/install.sh`](../custom/mesa/install.sh). Source of truth for patches and recipe is `custom/mesa/`.
- **Vulkan verified in chroot**: `vulkaninfo --summary` shows `Adreno (TM) 830` / `turnip Mesa driver` / `Mesa 26.3.3` (plus llvmpipe fallback).
- **EGL/GLES verified in chroot**: `eglinfo -B -p gbm` with
  `MESA_LOADER_DRIVER_OVERRIDE=zink` and
  `VK_DRIVER_FILES=/usr/share/vulkan/icd.d/freedreno_icd.aarch64.json`
  reports `zink Vulkan 1.4(Adreno (TM) 830 (MESA_TURNIP))` and `OpenGL ES 3.2 Mesa 26.3.3`.
  - Mesa 26.3.3 has no Gallium freedreno kgsl winsys; zink → Turnip is the GLES path to `/dev/kgsl-3d0`.
- **GLVND fix (required):** Debian's `libEGL.so.1` / `libGLESv2.so.2` are GLVND wrappers around `libEGL_mesa.so.0` / Debian Mesa 26.1.6. If they are left in place, EGL loads Debian Mesa 26.1.6 next to our 26.3.3 `libgbm`/`libgallium` and `eglInitialize` fails with `failed to add any EGLConfigs`. `custom/mesa/install.sh` backs up the Debian files to `/root/mesa-debian-backup` and points `libEGL.so.1`, `libGLESv2.so.2`, `libGLESv1_CM.so.1`, `libgbm.so.1` at our 26.3.3 libs.
- Without `MESA_LOADER_DRIVER_OVERRIDE=zink`, EGL tries freedreno `msm_dri.so` on the msm_drm node and fails (no GPU winsys on this kernel).

## KMS / Denial backend test

- Denial's `deniald` always opens `/dev/dri/card0` through libseat and needs DRM master. There is **no nested/headless backend**: `--wayland` only enables the Wayland frontend + Flutter bundle; it still opens the DRM device. Weston's headless backend cannot host `deniald` (`custom/rootfs/denial-nested-test.sh` is the diagnostic that proved this).
- `seatd` inside the chroot cannot activate a VT (`/dev/tty0` absent on Android). Use `LIBSEAT_BACKEND=builtin` and `SEATD_VTBOUND=0`.
- Without `--flutter-bundle`, `deniald` performs an atomic `TEST_ONLY` and exits (no scanout change) — this is the mode used by `HYPERLINUX_MODE=test-only`.
- With the custom Mesa + zink/Turnip env, pre-takeover `deniald --device /dev/dri/card0 --output-config /etc/denial/outputs.conf` initializes both EGL/GLES contexts (compositor and Flutter), allocates output pools and reaches `testing initial atomic scanout state ... outputs=3`. SurfaceFlinger still owns DRM master, so the atomic commit cannot be applied and cleanup fails with `crtc::Handle(271) has no active mode to restore` (after `kernel lacks DRM CLOSEFB; using legacy framebuffer removal`).
- The software fallback also works with custom Mesa: `--software-rendering` selects `kms_swrast` and initializes both GL contexts with `GL Renderer: "softpipe"` (`-Dgallium-drivers=freedreno,zink,softpipe`, no LLVM), then reaches the same KMS point and fails only on DRM master ownership.
- **Guarded takeover verified** (test-only, 2 runs): `scripts/hyperlinux-takeover.sh` cleared volatile `crashrecovery.*` before starting, stopped `zygote`/`system_server`/SurfaceFlinger/composer, let `deniald` become DRM master, and restored HyperOS cleanly in ~6 s (`system_server` + `activity` found, Wi-Fi released/restarted, `crashrecovery.*` reset again before zygote start). Termux/OpenCode stayed alive throughout.
- **msm_drm output quirks found during takeover:**
  - `Virtual-1` and `Virtual-2` are reported connected with modes but are not real sinks; they must be disabled in Denial's `outputs.conf`. The project ships [`custom/rootfs/90-hyperlinux.conf`](../custom/rootfs/90-hyperlinux.conf) (`disabled=Virtual-1`, `disabled=Virtual-2`, `primary=DSI-1`, `scale=DSI-1,2.5`), installed both as the system drop-in `/etc/denial/outputs.conf.d/90-hyperlinux.conf` and as `/root/.config/denial/outputs.conf` (HyperLinux runs the session as root, so the writable root user config is the one `denial-session` resolves; the supervisor copies the stage config into the rootfs at every start). With it Denial sees `outputs=1` (DSI-1).
  - After HyperOS stops, all KMS planes have `CRTC_ID=0`/`FB_ID=0` while CRTC `206` (DSI-1) keeps its active mode; `RestoreState::capture` reports `no predecessor KMS scanout detected`.
  - Denial then failed `Error testing state on device Some("/dev/dri/card0") (Invalid argument)`. A standalone libdrm probe (`/root/drmprobe`) reproduced it: atomic `TEST_ONLY` with GBM `XR30` linear (and even `XR24` dumb) on **plane 97** returns `EINVAL`, while the identical request on **plane 129** succeeds (`errno=0`). `msm_drm` exposes every SSPP plane as `PRIMARY` with `possible_crtcs=0xff`; kernel lists plane 97 first but SurfaceFlinger uses plane 129 on CRTC 206. Smithay picks the first primary plane, hence the EINVAL.
  - Fix: [`custom/denial/`](../custom/denial/) rebuilds Denial 0.7.12 with `patches/0001-msm-prefer-plane-129.patch`, which reorders `plane_handles()` to prefer plane 129 when plane 97 is also present. Distribution binary is backed up to `/root/denial-debian-backup/deniald`.
- **Full-session attempt interrupted by a reboot:** after installing the patched `deniald` (`deniald 0.7.12 build hyperlinux-0.7.12`), a real `denial-session` takeover start coincided with a device reboot before logs reached storage (`takeover.log`/`denial.log` contain zero-filled tails and stale `takeover.session`/`takeover.pid` markers remain in the stage). The reboot restored HyperOS as designed, but the temporary root disappeared (expected after reboot), so the full Denial UI and the cause of the reboot still need to be verified after temporary root is re-enabled.
- **Clean custom Mesa path verified:** `custom/mesa/build.sh` (Wayland-only, `-Dglvnd=disabled`, `softpipe`) ran end-to-end and `custom/mesa/install.sh` regenerated the rootfs payload; `custom/denial/build.sh` + `install.sh` built and installed the patched compositor (distribution binary backed up in `/root/denial-debian-backup`).

- **First on-screen Denial session observed** (the patched `deniald` worked from page cache): Denial's screen setup rendered on the panel. Issues the user reported and the pending backend fixes:
  - **Demura/panel calibration absent** — Denial does not attach the `SDE_DEMURA_*`/DSPP calibration properties and the 256×2670 skip-blending HFC planes by itself. Captured fresh pre-takeover snapshots with the Hyper-iOS-derived probe while HyperOS was active: `calib.bin` (10 props, 67 KB) and `hfc.bin` (fb 256×2670 ARGB, 2 skip planes 153 real + 178 virtual, 2.7 MB). Backend fix added in `custom/demura/`: the supervisor snapshots them before stopping HyperOS, pre-attaches calibration props + HFC planes in one `TEST_ONLY`-checked atomic commit before starting Denial, and passes `HYPERLINUX_DEMURA_PLANES=153,178`; Denial's patched `plane_handles()` hides those planes so its commits keep the HFC planes attached. Pre-takeover `libinput`/helper tests pass; on-screen demura validation pending the next guarded session.
  - **Scale/DPI too small** — Denial defaulted to scale 1.0 (1200×2670 logical). Added `scale=DSI-1,2.5` (HyperOS 480 dpi for 1200 px width; matches Hyper-iOS 2.5× phone layout 400×890 logical).
  - **Touch/keys not working** — the chroot has no udevd, so `/run/udev/data` is empty and libinput's udev enumeration skips uninitialized `event*` devices. The supervisor now writes minimal udev database entries (`/run/udev/data/c13:N` with `ID_INPUT=1`, `ID_SEAT=seat0`, plus the subtype tag libinput requires: `ID_INPUT_TOUCHSCREEN=1` for `Xiaomi_Touch_Input_0`, `ID_INPUT_KEY=1` for gpio/pmic/button devices, `ID_INPUT_SWITCH=1` for the headset jack) for every `/sys/class/input/event*` into the volatile `/run` tmpfs. **Verified pre-takeover without stopping HyperOS:** `libinput list-devices` inside the chroot now lists `Xiaomi_Touch_Input_0` (`/dev/input/event7`, capabilities `touch`) and keyboard devices `gpio-keys` (`event0`), `pmic_resin` (`event3`), `pmic_pwrkey`, `uinput-xiaomi`, and the button jack. Added `custom/denial/patches/0002-libinput-path-fallback.patch` (`DENIAL_LIBINPUT_PATH=1` uses libinput's path backend for `/dev/input/event*`) as a fallback and the supervisor passes the env through.
  - **Volume Up+Down return chord failed; hard restart required** — the old `getevent` pipeline did not reliably deliver key state to the supervisor. Replaced with `custom/return-chord/` (`hyperlinux-return-chord`, bionic aarch64 binary built from C): opens `/dev/input/event*` read-only, logs key state to `logs/chord.log`, and writes `logs/return.request` after holding Volume Up+Down for 1 s (default; `HYPERLINUX_CHORD_MS` overrides). On this phone the keys are on `event0` (`gpio-keys`, Volume Up) and `event3` (`pmic_resin`, Volume Down). The chord monitor is armed before stopping HyperOS, watches `event0` (volume up) and `event3` (volume down), restarts up to 5 times if it dies, and logs every key transition to `logs/chord.log`. `HYPERLINUX_SESSION_TIMEOUT` provides an optional auto-return timer.
  - The hard restart zero-filled newly written unflushed files (the patched `deniald` binary and its backup, stage logs); `custom/mesa/install.sh` and `custom/denial/install.sh` now `sync` after installing, and the Denial binary is rebuilt with the new patch.
- **Network handover:** the supervisor now logs interface/route/DNS/service state to `logs/network.log` before takeover, at session start, and after restore; writes the live Android DNS servers from `dumpsys connectivity` plus public fallbacks into `$ROOTFS/etc/resolv.conf`; and keeps `wpa_supplicant` paused/restored, restarting `netd`/`wificond`/`ipacm` with the framework on return. Camera services (`cameraserver`, `vendor.camera-provider`) are checked/restarted on return; see [`docs/hardware-handover.md`](hardware-handover.md).

## Next

1. Next session: verify udev/path libinput discovery (pre-takeover `deniald` log shows `New device` for `Xiaomi_Touch_Input_0` and keys), confirm `scale=3.0` layout, and test the new return chord + `HYPERLINUX_SESSION_TIMEOUT` without a hard restart. Touch/scale/return fixes are implemented but not yet re-verified on-screen (no takeovers while the user sleeps).
2. Verify network handover inside the chroot (`ip addr/route`, DNS resolution) and camera service recovery after return.
3. Wire the camera helper (`custom/camera/hyperlinux-camera`) to a Linux-side consumer/PipeWire source and add supervisor lifecycle control.
4. Demura/panel calibration: helper + supervisor pre-attach + Denial hidden-plane patch are implemented; validate on-screen demura with the next guarded session and confirm cleanup restores HyperOS cleanly.
5. Package rootfs + `mesa-kgsl` + `denial-install` payloads into release artifacts; wire the app's `switch`/`return` controls to the bundled takeover script.
