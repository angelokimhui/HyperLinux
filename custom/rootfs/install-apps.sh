#!/bin/bash
# Install the HyperLinux desktop/app set into the Debian 13 arm64 rootfs.
# Run inside the chroot as root after setup-denial.sh/provision.sh.
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
apt-get update
apt-get install -y --no-install-recommends \
  foot firefox-esr imv mpv nautilus gnome-text-editor gnome-calculator \
  mousepad thunar adwaita-icon-theme fonts-noto-color-emoji desktop-file-utils \
  grim wlopm iproute2 iw rfkill wpasupplicant network-manager modemmanager python3-dbus python3-gi bluez \
  pipewire pipewire-pulse wireplumber alsa-ucm-conf alsa-utils
# The Android vendor kernel names the SM8750 machine driver sun-asoc-snd, while
# Debian's UCM2 SM8750 config is installed under conf.d/sm8750. Add card-driver
# aliases so PipeWire's ALSA monitor finds the speaker/headphone/mic UCM verbs.
# The card's snd_card driver field is truncated to 15 chars (sun-mtp-snd-car)
# and its long name is sun-mtp-snd-card; the platform driver is sun-asoc-snd.
mkdir -p /usr/share/alsa/ucm2/conf.d/sun-asoc-snd /usr/share/alsa/ucm2/conf.d/sun-mtp-snd-car
# HyperLinux custom SM8750 UCM (cs35l43 smart amps + TDM secondary speaker PCM)
if [ -f /mnt/host/custom/rootfs/ucm2/HyperLinux/sm8750/HiFi.conf ]; then
  mkdir -p /usr/share/alsa/ucm2/HyperLinux/sm8750
  cp -a /mnt/host/custom/rootfs/ucm2/HyperLinux/sm8750/. /usr/share/alsa/ucm2/HyperLinux/sm8750/
fi
ln -sfn ../../HyperLinux/sm8750/SM8750-HyperLinux.conf /usr/share/alsa/ucm2/conf.d/sun-asoc-snd/sun-mtp-snd-card.conf
ln -sfn ../../HyperLinux/sm8750/SM8750-HyperLinux.conf /usr/share/alsa/ucm2/conf.d/sun-asoc-snd/sun-asoc-snd.conf
ln -sfn ../../HyperLinux/sm8750/SM8750-HyperLinux.conf /usr/share/alsa/ucm2/conf.d/sun-mtp-snd-car/sun-mtp-snd-card.conf
ln -sfn ../../HyperLinux/sm8750/SM8750-HyperLinux.conf /usr/share/alsa/ucm2/conf.d/sun-mtp-snd-car/sun-mtp-snd-car.conf
# The downstream SM8750 ALSA card is control-only (dummy CPU DAIs, no DMA).
# PipeWire sends the default sink to a FIFO consumed by the Android-side
# AAudio bridge helper, which streams through AudioReach to the cs35l43 amps.
if [ -f /mnt/host/custom/rootfs/99-hyperlinux-audio-bridge.conf ]; then
  mkdir -p /etc/pipewire/pipewire.conf.d
  cp /mnt/host/custom/rootfs/99-hyperlinux-audio-bridge.conf \
    /etc/pipewire/pipewire.conf.d/99-hyperlinux-audio-bridge.conf
fi
update-desktop-database /usr/share/applications >/dev/null 2>&1 || true
