# Rootfs provisioning recipe (Debian 13 trixie arm64)

Project-specific scripts used to build the on-device development rootfs at
`/data/local/tmp/hyperlinux/rootfs`. Run them **inside the chroot as root**
(see [`dev/enter-chroot.sh`](../../dev/enter-chroot.sh)); nothing here writes
outside the stage rootfs.

| Script | Purpose |
|---|---|
| `provision.sh` | Install runtime helpers (`vulkan-tools`, `mesa-utils`, `weston`, `strace`, EGL/GLES/GBM/Vulkan loader libs) and then Denial |
| `setup-denial.sh` | Add Denial's signed APT repo (key fingerprint pinned), install the `denial` package (pulls `denial-flutter-engine`), install the `90-hyperlinux.conf` output config, and set `DENIAL_SHELL_PROFILE=mobile` in `/etc/denial/session.conf` |
| `90-hyperlinux.conf` | Disables the unusable msm_drm `Virtual-1`/`Virtual-2` connectors, sets `primary=DSI-1` and default `scale=DSI-1,2.5` (**250%**, configurable in Denial Settings and preserved across sessions). Installed as `/etc/denial/outputs.conf.d/90-hyperlinux.conf` and seeded into `/root/.config/denial/outputs.conf` (the supervisor preserves an existing user `scale=DSI-1,...`) |
| `99-hyperlinux-audio-bridge.conf` | PipeWire `libpipewire-module-pipe-tunnel` sink `hyperlinux_android_out` writing S16 stereo 48 kHz to `/run/hyperlinux/audio.pcm`, consumed by the Android-side `custom/audio` AAudio helper. Installed under `/etc/pipewire/pipewire.conf.d/` and copied by the supervisor per session (`HYPERLINUX_AUDIO_BRIDGE=1`) |
| `hyperlinux-network-status` | Installed to `/usr/local/bin`: prints captured Wi-Fi, DNS, route and SIM/cellular status from `/run/hyperlinux/network/state.json` (`--json` dumps raw JSON) |
| `hyperlinux-network-dbus.py`, `dbus-system.conf` | Chroot system D-Bus status bridge: owns `org.freedesktop.NetworkManager` (Wi-Fi devices/APs from `wifi.json`) and `org.dmail` (SIM/cellular from `cellular.json`) so Denial Mobile shows Wi-Fi and SIM status; started/stopped by the supervisor |
| `denial-settings-mobile.json` | Seed `/root/.config/denial/settings.json` (only if absent) with Denial Mobile power settings: idle DPMS/lock disabled, suspend off, so bring-up sessions do not blank+lock after 30 s |
| `install-apps.sh` | Install the curated desktop app set (`foot`, `firefox-esr`, `nautilus`, `gnome-text-editor`, `gnome-calculator`, `imv`, `mpv`, plus X11 `mousepad`/`thunar`), icons/emoji fonts, `grim`, `wlopm`, `iproute2`, `iw`, `rfkill`, `wpasupplicant`, NetworkManager/ModemManager |
| `denial-nested-test.sh` | Diagnostic only: Weston headless + `deniald --wayland`. Fails before takeover because `deniald` needs DRM master; see `docs/backend-status.md` |

Order for a fresh rootfs:

```sh
# from the host development shell, enter the chroot:
su -c 'sh dev/enter-chroot.sh /bin/bash'
# inside the chroot:
sh /mnt/host/custom/rootfs/provision.sh
sh /mnt/host/custom/mesa/build.sh
sh /mnt/host/custom/mesa/install.sh
sh /mnt/host/custom/denial/build.sh
sh /mnt/host/custom/denial/install.sh
sh /mnt/host/custom/rootfs/install-apps.sh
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
- The supervisor re-copies `custom/rootfs/90-hyperlinux.conf` into the rootfs
  at each session start (see `install_output_config` in
  `scripts/hyperlinux-takeover.sh`), so output config edits in the stage take
  effect without reinstalling Denial.
