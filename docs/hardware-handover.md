# Hardware handover status (Xiaomi 15 `dada`)

This page tracks how each Android-owned subsystem is handed over to the
HyperLinux chroot session and restored to HyperOS on return. Everything here
is runtime-only (see [safety.md](safety.md)); nothing writes partitions or
persistent properties.

## Network handover

HyperLinux runs in the same kernel network namespace as Android and does not
create a new namespace, so `wlan0` / `rmnet_data*` IP addresses and routes
remain valid during the session.

- **Wi-Fi association:** `wpa_supplicant` is paused with `SIGSTOP` before
  `zygote` is stopped; the kernel association stays up. On return it is
  released (`SIGCONT`, then `TERM`/`KILL`) so init restarts it cleanly.
- **Network services:** `netd` and `wificond` are not stopped by the supervisor;
  after the session they are restarted from zygote's `onrestart` path together
  with `vendor.ipacm` (and `audioserver`, `cameraserver`, `media`).
- **DNS:** netd's resolver belongs to the stopped framework, so the supervisor
  reads the live network DNS servers from `dumpsys connectivity`
  (`DnsAddresses:`) before stopping anything, writes them plus public fallbacks
  (`1.1.1.1`, `8.8.8.8`) to `$ROOTFS/etc/resolv.conf`, and logs the addresses,
  routes, and interface states to `$STAGE/logs/network.log` at
  `before-takeover`, `session-start`, and `after-restore`.
- **Validation:** inside the chroot `ip addr`, `ip route`, and DNS resolution
  should still work during a session (e.g. `curl`/`getent hosts`). After return
  `wlan0`/`rmnet_data2` routes, `netd`, `wificond`, and `wpa_supplicant` should
  be up again (the return log prints all three service states).
- **Optional later:** NetworkManager inside those rootfs managing `wlan0`
  directly, or a socket bridge if a future namespaced session is introduced.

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
  skip-blending planes before stopping anything, pre-attaches them in one
  atomic commit before Denial starts, and Denial hides those HFC plane IDs via
  `HYPERLINUX_DEMURA_PLANES` so its own commits leave them attached. Pending
  on-screen verification after the next guarded session. See
  [backend-status.md](backend-status.md).
- **Touch/keys:** libinput enumerates `/dev/input/event*`; because the chroot
  has no udevd, the supervisor writes minimal udev database entries in the
  volatile `/run/udev/data` tmpfs. `DENIAL_LIBINPUT_PATH=1` selects the
  libinput path backend as a fallback.
- **Return:** `custom/return-chord/bin/hyperlinux-return-chord` reads
  `/dev/input/event*` directly and writes `logs/return.request` once Volume
  Up+Down are held for 1 s (`HYPERLINUX_CHORD_MS` overrides; `logs/chord.log` records key state changes). The monitor is armed before HyperOS stops, restarted up to 5 times if it exits, and the supervisor returns as soon as `logs/return.request` appears.

## Reference hardware notes

- [xiaomi-dada](https://github.com/xiaomi-dada) — LineageOS 24 port for the
  Xiaomi 15 (device trees, kernel, display HAL, vendor blobs); confirms the
  480 dpi density for a 1200 px-wide display, touch driver setup, and the
  `demura-service` / `vendor.display.*demura*` properties.
- [Hyper-iOS](https://github.com/angelokimhui/Hyper-iOS) — takeover, demura
  snapshots, evdev return chord and hostlink bridge reference.
