# Base rootfs: Debian 13 (trixie) arm64 + Denial

## Why Debian 13

- Denial publishes **first-party signed ARM64 APT packages** for Debian 13 (trixie) — no source build needed to start.
- Denial binaries are gated to a **glibc ≤ 2.39 baseline**; trixie's glibc 2.41 is fine. (Alpine/musl is not a viable target: Denial's Alpine APKs are x86-64 only and the Flutter engine is glibc-based.)
- Stable, security-supported, broad arm64 package coverage, standard `systemd`/`logind` that Denial integrates with.
- Easy to rebuild reproducibly with `mmdebstrap`/`debootstrap --arch=arm64 trixie` or from an official Debian arm64 rootfs tarball.

Alternates if needed: Ubuntu 24.04/26.04 LTS arm64 (same APT repo, heavier), Fedora 44/45 aarch64 (DNF repo, newer stack).

## Rootfs plan

- **Location on device:** `/data/local/tmp/hyperlinux/rootfs` — plain userdata, not a system partition, fully removed with `rm -rf /data/local/tmp/hyperlinux`. Nothing is installed to `/system`, `/vendor` or `/data/adb` (see [safety.md](safety.md)).
- **Compressed tarball:** cached in the repo's release or built in CI, verified by sha256 before unpacking.
- **Build:** `mmdebstrap --arch=arm64 --variant=minbase trixie` (or debootstrap) with a small package set; pin the package list and snapshot date; strip docs/caches; output a `.tar.zst` + sha256.
- **Base packages (initial):**
  - `systemd` (or start with a minimal init + `dbus` + `seatd`), `seatd`, `dbus`, `udev`
  - `libinput`, `libxkbcommon`, `libdrm`, `mesa-utils`/`libegl1`/`libgles2`/`libvulkan1` (later custom Mesa with kgsl)
  - `fonts-dejavu`, `ca-certificates`, `curl`, `nano`/`vim`, `iproute2`, `resolvconf`
  - `pipewire`/`wireplumber` and `network-manager` — optional, phase 2
- **Denial install:**
  1. Run Denial's signed repository setup (`https://install.denialwm.org`) inside the rootfs (or replicate the pinned keyring + trixie `main` APT source with `Signed-By=/etc/apt/keyrings/denial.asc`).
  2. `apt update && apt install denial` (pulls the matching `denial-flutter-engine`).
  3. Pin the Denial version in the image manifest; validate with `denial-session --check`.
- **Do not install** KDE/Plasma packages or services.
- **Device identity:** set hostname `hyperlinux`, a normal user (or run the session as root initially), timezone, locale; keep `/etc/machine-id` generated on first boot.

## Session entry

- Bind mounts: `/dev`, `/dev/pts`, `/proc`, `/sys`, `/run` (tmpfs), `/tmp` (tmpfs), `/dev/shm` (tmpfs).
- No systemd PID 1 in the chroot (kernel has no user/PID namespaces): `denial-session` runs its no-systemd launcher path. Seat access uses `LIBSEAT_BACKEND=builtin` + `SEATD_VTBOUND=0` (Android has no `/dev/tty0`).
- Launch `/usr/bin/denial-session` with `DENIAL_SHELL_PROFILE=mobile`, `XDG_RUNTIME_DIR=/run/user/0`, and the custom Mesa GPU env:
  `MESA_LOADER_DRIVER_OVERRIDE=zink`,
  `VK_DRIVER_FILES=/usr/share/vulkan/icd.d/freedreno_icd.aarch64.json`.
- Fallback: `--software-rendering` (`kms_swrast` over softpipe) when GPU init fails.

## Open items to validate

- First guarded takeover: whether Denial's DRM backend takes over the already-moded card0 cleanly and restores HyperOS on return.
- Panel calibration / demura / HFC blocks in Denial's KMS commit path (see architecture §Display).
