# Rootfs provisioning recipe (Debian 13 trixie arm64)

Project-specific scripts used to build the on-device development rootfs at
`/data/local/tmp/hyperlinux/rootfs`. Run them **inside the chroot as root**
(see [`dev/enter-chroot.sh`](../../dev/enter-chroot.sh)); nothing here writes
outside the stage rootfs.

| Script | Purpose |
|---|---|
| `provision.sh` | Install runtime helpers (`vulkan-tools`, `mesa-utils`, `weston`, `strace`, EGL/GLES/GBM/Vulkan loader libs) and then Denial |
| `setup-denial.sh` | Add Denial's signed APT repo (key fingerprint pinned) and install the `denial` package (pulls `denial-flutter-engine`) |
| `denial-nested-test.sh` | Diagnostic only: Weston headless + `deniald --wayland`. Fails before takeover because `deniald` needs DRM master; see `docs/backend-status.md` |

Order for a fresh rootfs:

```sh
# from the host/Termux shell, enter the chroot:
su -c 'sh dev/enter-chroot.sh /bin/bash'
# inside the chroot:
sh /mnt/host/custom/rootfs/provision.sh
sh /mnt/host/custom/mesa/build.sh
sh /mnt/host/custom/mesa/install.sh
```

Notes:

- Do **not** enable `trixie-backports` Mesa: the custom Mesa 26.3.3 build in
  `custom/mesa/` replaces EGL/GLES/GBM/Gallium and Turnip and is the only
  supported GPU stack. Debian's original Mesa files are backed up by
  `install.sh` to `/root/mesa-debian-backup`.
- `setup-denial.sh` pins Denial's signing key to
  `AE4108FA5E91E26BE0EE331E0F5B3AD16E023091`.
- Denial must run through its no-systemd launcher path (`denial-session`
  detects that `systemctl --user` has no user manager in the chroot). There is
  no `systemd` PID 1 in the chroot.
