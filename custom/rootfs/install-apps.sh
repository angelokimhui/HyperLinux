#!/bin/bash
# Install the HyperLinux desktop/app set into the Debian 13 arm64 rootfs.
# Run inside the chroot as root after setup-denial.sh/provision.sh.
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
apt-get update
apt-get install -y --no-install-recommends \
  foot firefox-esr imv mpv nautilus gnome-text-editor gnome-calculator \
  mousepad thunar adwaita-icon-theme fonts-noto-color-emoji desktop-file-utils \
  grim wlopm iproute2 iw rfkill wpasupplicant network-manager modemmanager python3-dbus python3-gi bluez
update-desktop-database /usr/share/applications >/dev/null 2>&1 || true
