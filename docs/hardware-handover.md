# Hardware handover status (Xiaomi 15 `dada`)

This page tracks how each Android-owned subsystem is handed over to the
HyperLinux chroot session and restored to HyperOS on return. Everything here
is runtime-only (see [safety.md](safety.md)); nothing writes partitions or
persistent properties.

## Network handover (Wi-Fi + SIM/cellular)

HyperLinux runs in the same kernel network namespace as Android and does not
create a new namespace, so `wlan0` / `rmnet_data*` addresses remain valid.
Android's policy routing uses per-network fwmark rules/tables, and the main
table has no default route, so a plain chroot process cannot reach the internet
without a Linux-visible default route and DNS.

- **Port of Hyper-iOS hostlinks:** [`custom/network/hyperlinux-network`](../custom/network/hyperlinux-network)
  is adapted from Hyper-iOS `relay/hostlinks-net.c` and
  `relay/hostlinks-cellular.c` (MIT, same author). Before stopping HyperOS the
  supervisor runs `--prepare`: it captures Android `dumpsys connectivity`
  (active Wi-Fi/cellular default gateways, interface addresses, per-interface
  DNS, Wi-Fi SSID/BSSID/RSSI/standard), cached `iw dev wlan0 scan dump`, and
  `dumpsys telephony.registry` + SIM props into `logs/network/`.
- **Linux connectivity:** after `mount_rootfs`, `--apply` installs the captured
  IPv4 default routes in private table `51820` with `ip rule pref 520` scoped
  to `uidrange 0-0` (fallback: all-uid rule), writes the real Android DNS
  servers to rootfs `/etc/resolv.conf`, and publishes `state.json`,
  `wifi.json`, `cellular.json` and the 132-byte `cellular.bin` IDCL record under
  `/run/hyperlinux/network/` and `/etc/hyperlinux/`. Wi-Fi is metric 100;
  cellular mobile data is metric 200 fallback. `hyperlinux-network-status`
  (installed in `/usr/local/bin`) prints the captured Wi-Fi/SIM/route state.
- **Return/recovery:** `--cleanup` deletes rule pref 520 and flushes table
  51820 before HyperOS restarts; it is also called on stale-session recovery
  and at `start`, so a crashed session cannot leave an interfering rule.
- **Wi-Fi association:** `wpa_supplicant` is paused with `SIGSTOP` before
  `zygote` stops; the kernel association stays up. On return it is released
  (`SIGCONT`, then `TERM`/`KILL`) so init restarts it cleanly.
- **Android services:** `netd` and `wificond` are not stopped by the
  supervisor; after the session they are restarted from zygote's `onrestart`
  path together with `vendor.ipacm` (and `audioserver`, `cameraserver`,
  `media`). The Web/Android telephony services stop with `system_server`, so
  SIM/telephony is a pre-takeover snapshot and mobile data uses the surviving
  `rmnet_data*` PDN until return.
- **Validation:** inside the chroot check `ip rule`, `ip route show table
  51820`, `/etc/resolv.conf`, `getent hosts`/curl, and
  `hyperlinux-network-status`; after return confirm rule/table removed,
  `wlan0`/`rmnet_data*` routes, `netd`, `wificond`, and `wpa_supplicant` are
  back. On-screen validation is pending after the next guarded session.
- **Denial status bridge (Wi-Fi + SIM):** Denial Mobile reads
  `org.freedesktop.NetworkManager` for Wi-Fi/connectivity and `org.dmail` (or
  ModemManager) for cellular/SIM. The chroot has no real NetworkManager/Modem,
  so the supervisor starts a private system `dbus-daemon` plus
  [`custom/rootfs/hyperlinux-network-dbus.py`](../custom/rootfs/hyperlinux-network-dbus.py),
  which serves the NetworkManager manager/device/wireless/AP/settings surface
  from `wifi.json` and `org.dmail.Modem1/Data1` from `cellular.json`
  (`HYPERLINUX_NETDBUS=1`, logs `logs/dbus.log`, `logs/network-dbus.log`).
  Verified on a private bus: both names owned, dmail properties return the
  selected SIM carrier/technology/signal, and Wi-Fi AP properties decode
  correctly. Starting/stopping it is wired into the supervisor; on-screen
  validation pending a session.
- **Wi-Fi control / SIM SMS-calls:** status and routing are bridged; real
  NetworkManager control of `wlan0` still conflicts with Android's paused
  `wpa_supplicant`, and calls/SMS need Android's IMS/telephony stack (see
  earlier discussion).

## Camera handover

- **Android services:** `cameraserver` and `vendor.camera-provider` are init
  services. They are not needed by the current Linux session. On return the
  supervisor restarts `cameraserver` (in the zygote `onrestart` service loop),
  starts `vendor.camera-provider` if it is not running, and logs both states
  after `system_server`/activity are back.
- **Hardware facts:** `/dev/video0` (`cam-req-mgr`), `/dev/video1` (`cam_sync`)
  and `/dev/video32`/`/dev/video33` are Qualcomm camera kernel nodes, not
  standard V4L2 capture devices; `/dev/media0..2` are media-controller nodes.
  A plain Linux V4L2 app cannot capture frames from them without the Qualcomm
  camera stack.
- **Linux camera path (planned backend):** a native Android-side helper using
  Camera2 NDK (the approach proven in Hyper-iOS `relay/hostlinks-camera.c`,
  MIT) can run beside the supervisor while `cameraserver` and the provider are
  alive, open the logical back/ultra-wide/front cameras, convert
  `YUV_420_888` to NV12, and publish stills/preview frames on a stage Unix
  socket. Linux-side consumers (PipeWire source or a helper CLI) can then
  expose camera frames to apps. Validation requires a follow-up session after
  the display/input bring-up is stable.

## Display and input

- **Display:** Denial owns `/dev/dri/card0` via the guarded takeover. Demura
  backend is implemented in [`custom/demura/`](../custom/demura/): the
  supervisor snapshots the live HyperOS calibration properties + HFC
  skip-blending planes before stopping anything, then `--apply` mirrors the
  Hyper-iOS SDE handshake (reset CRTC/connector + inherited planes, commit
  mode-only, attach a normalized full-panel primary plane + HFC skip planes +
  calibration properties in one `TEST_ONLY`-checked commit). Denial hides the
  HFC plane IDs via `HYPERLINUX_DEMURA_PLANES`; a holder process keeps the
  DRM fd/framebuffers alive while releasing master, and detaches HFC+primary
  planes/removes framebuffers on return. Pending on-screen verification after
  the next guarded session. The 20-40px full-width noise band on cold handoff
  is cleared by a DSI-1 DPMS off/on cycle; the supervisor automates it at
  startup with `wlopm` (Denial patch 0006 keeps one-shot output-power
  requests across client disconnect).
- **Touch/keys:** libinput enumerates `/dev/input/event*`; because the chroot
  has no udevd, the supervisor writes minimal udev database entries in the
  volatile `/run/udev/data` tmpfs. `DENIAL_LIBINPUT_PATH=1` selects the
  libinput path backend as a fallback.
- **Return:** `custom/return-chord/bin/hyperlinux-return-chord` reads
  `/dev/input/event*` directly and writes `logs/return.request` once Volume
  Up+Down are held for 1 s (`HYPERLINUX_CHORD_MS` overrides; `logs/chord.log` records key state changes). The monitor is armed before HyperOS stops, restarted up to 5 times if it exits, and the supervisor returns as soon as `logs/return.request` appears.

## Stability watchdog (hang_detect)

- Xiaomi's kernel `hangdetect` module watches a heartbeat from HyperOS
  `system_server` on `/dev/Monitor_Hang` (`ioctl(fd, 0x8004700a, 120)` via
  `libscout.so` `ScoutSystemMonitor.WDTMonitor`, every ~30 s). Stopping
  `zygote`/`system_server` stops the heartbeat, and the kernel reboots the phone
  about **120 s later** — this caused the 22:43/00:38 reboots (including the
  one that hit during return to Android).
- [`custom/hang-kick/`](../custom/hang-kick/) repeats the same ioctl every 20 s
  from the supervisor, started before HyperOS stops and stopped after restore
  (`logs/hangkick.log`, `logs/hangkick.pid`). It is purely userspace/volatile;
  do **not** unload the kernel module (`rmmod` leaves its kthreads running and
  destabilises the kernel).
- A display health watchdog also returns to HyperOS if `denialctl status` stops
  answering for ~15 s.

## Reference hardware notes

- [xiaomi-dada](https://github.com/xiaomi-dada) — LineageOS 24 port for the
  Xiaomi 15 (device trees, kernel, display HAL, vendor blobs); confirms the
  480 dpi density for a 1200 px-wide display, touch driver setup, and the
  `demura-service` / `vendor.display.*demura*` properties.
- [Hyper-iOS](https://github.com/angelokimhui/Hyper-iOS) — takeover, demura
  snapshots, evdev return chord and hostlink bridge reference.
