# Denial compositor (patched for Xiaomi 15 msm_drm)

HyperLinux runs the [Denial WM](https://github.com/denialwm/denial) 0.7.12
compositor (`deniald`) inside the Debian 13 arm64 chroot. The distribution
binary cannot start on the Xiaomi 15 stock kernel without one small patch:

- **`patches/0001-msm-prefer-plane-129.patch`** — `msm_drm` exposes multiple
  KMS planes as `PRIMARY` with `possible_crtcs=0xff`. The kernel lists plane
  `97` first, but atomic commits on the DSI CRTC (`206`) with plane 97 are
  rejected with `EINVAL` (verified with a standalone libdrm probe: the same
  `TEST_ONLY` request succeeds on plane `129`, which SurfaceFlinger uses).
  Smithay's `create_surface` picks the first primary plane returned by
  `GETPLANERESOURCE`, so Denial selected plane 97 and failed at
  `Error testing state on device Some("/dev/dri/card0") (Invalid argument)`.
  The patch reorders the returned plane handles so plane `129` is preferred
  when both plane `97` and plane `129` exist (a Xiaomi 15 / SM8750-specific
  workaround; other devices keep the kernel order). It also hides the demura
  HFC skip-blending plane IDs listed in `HYPERLINUX_DEMURA_PLANES` from
  Denial's plane pool, so Denial's inherited-plane cleanup/overlays never
  reset the pre-attached HFC planes (see [`../demura/`](../demura/)).

- **`patches/0002-libinput-path-fallback.patch`** — adds an opt-in
  `DENIAL_LIBINPUT_PATH=1` path in `init_libinput` that constructs libinput
  with `new_from_path` and registers `/dev/input/event*` directly, bypassing
  udev. The chroot normally has no udevd; the supervisor first writes minimal
  `/run/udev/data/c13:*` entries (making libinput's udev enumeration treat the
  devices as initialized), and this env var is the fallback if udev discovery
  still misses devices.

- **`patches/0007-demura-safe-dpms.patch`** — when
  `HYPERLINUX_DEMURA_META` points at the demura helper's runtime metadata,
  Denial detaches the HFC skip-blending planes (and lets their disable path
  clear the demura colour features) before `power_off()` clears the CRTC, and
  reattaches the HFC planes plus the calibration CRTC properties immediately
  after the wake frame re-enables the CRTC. This fixes the Xiaomi 15 SDE kernel
  panic observed when turning the panel off with demura attached, without
  disabling screen-off/DPMS. Without demura metadata the path is untouched.

No other Denial changes are needed. The Flutter shell bundle and
`libflutter_engine.so` come from the signed `denial` /
`denial-flutter-engine` packages; only `/usr/bin/deniald` is rebuilt. The
original distribution binary is backed up to `/root/denial-debian-backup/deniald`
by `install.sh`.

## Output configuration (msm_drm Virtual connectors)

The same device also reports `Virtual-1` and `Virtual-2` connectors as
connected with modes (1200x2670x120cmd and 5120x2560), which are not real
display sinks. The rootfs provisioning installs
[`../rootfs/90-hyperlinux.conf`](../rootfs/90-hyperlinux.conf) as
`/etc/denial/outputs.conf.d/90-hyperlinux.conf`:

```
disabled=Virtual-1
disabled=Virtual-2
primary=DSI-1
```

This keeps Denial from trying to modeset the virtual connectors. It is a
package-supported drop-in; `/etc/denial/outputs.conf` itself stays untouched.

## Build

Run inside the staged Debian 13 arm64 rootfs as root (see
`dev/enter-chroot.sh`). `build.sh` installs the required development packages
from Debian (including `rustc`/`cargo` 1.99 from trixie-backports, since Denial
requires Rust >= 1.98), downloads and verifies the pinned v0.7.12 tarball,
applies `patches/`, and runs `cargo build --release --bin deniald --features
flutter`.

```sh
sh /mnt/host/custom/denial/build.sh     # -> /mnt/host/denial-install/usr/bin/deniald
sh /mnt/host/custom/denial/install.sh   # backs up + installs /usr/bin/deniald
```

- Upstream tarball: `https://github.com/denialwm/denial/archive/refs/tags/v0.7.12.tar.gz`
- SHA-256: `df6a58a95107a743955c9000aa096dae00e8f1550a8410f2b559123419eb20c1`
- Build trees: `/mnt/host/denial-src`, `/mnt/host/denial-build`
- Staged output: `/mnt/host/denial-install/usr/bin/deniald`

The `denial` packages' runtime dependencies (`libseat`, `libinput`,
`libxkbcommon`, `libgbm`, `libdrm`, `wayland`, EGL/GLES) are already installed
by `provision.sh`; Mesa's GPU path is supplied by the custom Mesa payload in
[`../mesa/`](../mesa/). `denialctl`, `denial-portal`, `denial-session` and the
Flutter bundle remain the distribution versions.

To build against a public fork of Denial, fork `denialwm/denial`, check out
the pinned tag, apply `patches/*.patch`, and update `upstream.env` (or pass
`DENIAL_TARBALL_URL` / `DENIAL_SHA256` to `build.sh`).

## Syncing with upstream denialwm/denial

The pinned upstream release lives in [`upstream.env`](upstream.env) (version,
tarball URL and SHA-256); `build.sh` reads it automatically. To check for and
adopt a new upstream release without losing the HyperLinux patches:

```sh
bash custom/denial/sync-upstream.sh --check   # test patches against latest release
bash custom/denial/sync-upstream.sh --update  # update upstream.env when patches apply
```

**Debian compatibility policy:** HyperLinux intentionally stays on the pinned
tarball (currently Denial 0.7.12) because Debian 13 trixie is a stable release
with fixed library versions; newer Denial releases may require newer
Rust/libraries not yet in trixie. Never bump the pin just because upstream
moved — first build the candidate in the Debian 13 `custom-build` workflow and
confirm the libs/Rust requirements are available, then run
`sync-upstream.sh --update` and test `deniald`.

`sync-upstream.sh --check` exits `0` when already up to date, `10` when a newer
release exists and all patches apply cleanly, `20` when patches conflict, and
`1` on a network/other error. `--update` rewrites `upstream.env` only in the
clean case; rebuild with `custom/denial/build.sh` or the `custom-build`
workflow (`workflow_dispatch` or push under `custom/denial/`) and test the
new `deniald` before deploying.

`.github/workflows/upstream-denial.yml` runs this check daily (and on
`workflow_dispatch`). It is advisory only: when a newer upstream release or a
patch conflict is found it opens a tracking issue (with the Debian
compatibility reminder) and never bumps the pin or opens a PR automatically.
Also run `git log`/checks on `denialwm/denial` `main` before adopting changes;
a new tag or merged `main` change is picked up the same way.
