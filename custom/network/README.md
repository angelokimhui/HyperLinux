# Network / Wi-Fi / SIM bridge helper

Android-side helper adapted from Hyper-iOS `relay/hostlinks-net.c` and
`relay/hostlinks-cellular.c` (MIT, same author) for HyperLinux's shared
network-namespace chroot.

- `hyperlinux-network --prepare STAGE ROOTFS` runs **before** HyperOS stops
  while `dumpsys`, `iw`, telephony and `wpa_supplicant` are live. It captures
  the active Wi-Fi and cellular default routes, DNS servers, Wi-Fi link/scan
  state, and SIM/telephony state into `STAGE/network/` (`plan`, `dns`,
  `state.json`, `wifi.json`, `cellular.json`, `cellular.bin` IDCL record).
- `hyperlinux-network --apply STAGE ROOTFS` runs after mount_rootfs: installs
  the captured default routes into private table `51820` with an
  `ip rule pref 520 uidrange 0-0` (fallback: all-uid rule), writes
  `ROOTFS/etc/resolv.conf`, and publishes the JSON state under
  `ROOTFS/run/hyperlinux/network/` and `ROOTFS/etc/hyperlinux/network/`.
  Linux root sockets (the chroot and Denial apps run as root) then have a
  working IPv4 default route over Wi-Fi (metric 100) with cellular data as a
  metric-200 fallback, plus real Android DNS.
- If Android tore down the interfaces after system_server stopped, `--apply`
  falls back to `ip link set up`, `ip addr replace`, connected link route and
  the captured default gateway (volatile; HyperOS netd reconfigures on return).
- `hyperlinux-network --cleanup STAGE ROOTFS` removes the private rule and
  flushes table `51820` before HyperOS restarts (also called on stale-session
  recovery so a crash cannot leave an interfering rule in HyperOS).

The ported parser functions keep the MIT SPDX header;
`cellular.bin` retains the 132-byte `IDCL` layout for compatibility with the
Hyper-iOS battery/cellular link.
