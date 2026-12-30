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
- **Android services / cellular PDN:** `netd` and `wificond` are not stopped by
  the supervisor; after the session they are restarted from zygote's
  `onrestart` path together with `vendor.ipacm` (and `audioserver`,
  `cameraserver`, `media`). **Important:** stopping `zygote` makes `init`
  SIGKILL all `/system` and `/apps` processes (`com.android.phone`,
  `com.qti.phone`, etc. — seen in `dmesg`), which tears down the cellular PDN;
  simply copying the route/address/table is not enough (TCP times out). Wi-Fi
  association survives because `wpa_supplicant` is frozen. Experimental
  `HYPERLINUX_FREEZE_FRAMEWORK=1` keeps zygote running and SIGSTOPs
  `system_server` + phone/qti.phone instead, stopping only SF/composer to free
  DRM; hang-kick keeps `/dev/Monitor_Hang` alive while `system_server` is
  frozen, and restore kills the frozen processes before restarting the
  framework cleanly. `HYPERLINUX_KEEP_FRAMEWORK=1` (stop only display, leave
  framework running) was tried and rejected: `system_server` crashes with
  `DEAD_OBJECT` in WindowManager transitions when SurfaceFlinger dies.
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
  was verified cleared by a DSI-1 DPMS off/on cycle; the supervisor automates
  it at startup with `wlopm` (Denial patch 0006 keeps one-shot output-power
  requests across client disconnect; the cycle now waits for initial power-on
  and polls 100 ms for off/on, still visible as a ~2 s flicker after desktop
  appears). Experimental `HYPERLINUX_PRE_DPMS=1` powers DSI-1 off via
  `modetest` before Denial starts so its first power-on is the cycle while the
  panel is dark; skipped automatically while demura is active.
- **Touch/keys:** libinput enumerates `/dev/input/event*`; because the chroot
  has no udevd, the supervisor writes minimal udev database entries in the
  volatile `/run/udev/data` tmpfs. `DENIAL_LIBINPUT_PATH=1` selects the
  libinput path backend as a fallback.
- **Return:** `custom/return-chord/bin/hyperlinux-return-chord` reads
  `/dev/input/event*` directly and writes `logs/return.request` once Volume
  Up+Down are held for 1 s (`HYPERLINUX_CHORD_MS` overrides; `logs/chord.log` records key state changes). The monitor is armed before HyperOS stops, restarted up to 5 times if it exits, and the supervisor returns as soon as `logs/return.request` appears.

## Audio handover

- **Why ALSA cannot drive the speaker:** reference device trees/source from [xiaomi-dada](https://github.com/xiaomi-dada) (`dada-audio.dtsi`, `sun.c`, `msm_dailink.h`) show every PCM on `card0` is linked to `snd-soc-dummy-dai` + `snd-soc-dummy` (no DMA buffer). `hw:0,31` (SEC TDM) is opened by Android's HAL only to configure the cs35l43 amplifiers and TDM clocks; ALSA writes fail with `EINVAL`/`EPIPE`. Actual audio samples are streamed by Android's AudioReach/GSL stack (`libar-gsl`, `/dev/aud_pasthru_adsp`, `/dev/msm_audio_ion`).
- **Linux path:** [`custom/rootfs/99-hyperlinux-audio-bridge.conf`](../custom/rootfs/99-hyperlinux-audio-bridge.conf) loads `libpipewire-module-pipe-tunnel` in sink mode: PipeWire apps play to `hyperlinux_android_out`, which writes raw S16_LE stereo 48 kHz PCM to `/run/hyperlinux/audio.pcm`. The Android-side [`custom/audio/bin/hyperlinux-audio-bridge`](../custom/audio/) reads that FIFO and writes to an AAudio stream (`USAGE_MEDIA`, low latency). AudioFlinger/HAL then drives the real cs35l43 path.
- **Supervisor lifecycle:** AAudio stream creation must run **before** `system_server` is frozen (AudioTrack setup blocks on frozen framework), so `start_audio_bridge_early` launches the helper before the freeze; the helper waits for the FIFO created later by PipeWire. `start_audio` starts PipeWire/WirePlumber/PipeWire-Pulse, sets `default.configured.audio.sink = hyperlinux_android_out`, and `stop_audio` terminates the helper before PipeWire. `prepare_media_volume` raises Android media volume to `HYPERLINUX_MEDIA_VOLUME` (default 90/150) when lower and `restore_media_volume` restores the saved original after HyperOS returns.
- **Verified:** user confirmed a 440 Hz tone played from `pw-play` in a Denial session was audible; `dmesg` showed both cs35l43 amps starting with `PLL Lock INT`. Media volume on this phone is 0..150, so low media volume (e.g. 13) makes the bridge nearly inaudible.

## Bluetooth handover

- **Hardware/firmware:** `sun-peach-bt-v8.dtsi` describes the `qcom,peach-bt` controller on the HS UART `qupv3_se14_4uart` (RTS/CTS flow control, wakeup byte `0xFD`), with Android HAL `android.hardware.bluetooth@aidl-service-qti` owning `/dev/ttyHS0` and loading Brahma firmware (`brhbtfw20.*`, `brhbtnv20.b36`) at 8 Mbaud (termios BOTHER).
- **IBS framing:** after firmware load, the controller interleaves Qualcomm IBS control bytes with H4 frames: `0xFD` WAKE_IND, `0xFE` SLEEP_IND, `0xFC` WAKE_ACK. The generic kernel H4 line discipline rejects them as invalid packet types (`Frame reassembly failed (-84)`); the kernel QCA protocol expects to download firmware itself at 115200 and is not suitable for an already-initialized controller.
- **Linux path:** [`custom/bluetooth/hyperlinux-btattach.c`](../custom/bluetooth/) opens `ttyHS0` raw at 8 Mbaud with CRTSCTS, creates a PTY pair, attaches the kernel `N_HCI` H4 discipline to the PTY slave (creating `hci0`), and bridges in userspace: host→controller H4 is forwarded after a startup IBS WAKE_IND/WAKE_ACK handshake; controller→host IBS markers are handled locally (`WAKE_IND` answered with `WAKE_ACK`, `SLEEP_IND` ignored because the host never sleeps the controller's RX side) and only complete H4 frames are written to the PTY. On exit the helper clears CRTSCTS/flushes the UART and `_exit`s to avoid blocking in `tty_wait_until_sent`.
- **Supervisor lifecycle:** `prepare_bluetooth` freezes Android Bluetooth apps and stops the vendor HAL without powering the controller down; `start_bluetooth` runs the helper, copies [`custom/rootfs/hyperlinux-bluetooth.py`](../custom/rootfs/hyperlinux-bluetooth.py) into the chroot, and starts `bluetoothd` on the private system bus. Power-on is requested asynchronously through `bluetoothctl power on` so HCI setup does not delay Denial and does not race a separate `btmgmt` client. On return, `bluetoothd` is stopped, the helper terminated with timeout/KILL fallback, and frozen Android BT apps are released.
- **Verified:** in a Denial session `hci0` appeared, BlueZ reported the adapter powered (`Powered: yes`), and `bluetoothctl scan on` discovered nearby devices. Final validation in Denial Settings' Bluetooth page was not completed before the user revoked temporary root and requested no further device-side testing; do not re-run takeovers without explicit user approval.

## Barebones Android mode

- `HYPERLINUX_BAREBONES=1` (default in `hyperlinux-ctl.sh switch` and the app) reduces Android-side bloat while HyperOS is frozen:
  - **Kept running:** core init/storage/security services, `zygote`, display allocator, audio stack (`audioserver`, `vendor.audio-hal-aidl`, audio DSP services), Bluetooth HAL (or already stopped for the Linux BT handover), and the network/telephony/data path (`netd`, `wificond`, `wpa_supplicant` paused, `cnss-daemon`, `ipacm`, `vendor.qcrild*`, `vendor.ims*`, `vendor.data*`, etc.) so cellular PDN, Wi-Fi association and the AAudio/Bluetooth bridges keep working.
  - **Stopped:** media/camera/video HALs, sensors/GNSS/NFC/IR/cast, MIUI/vendor daemons (performance, thermal, power, health, video, etc.). The stopped service names are recorded in `logs/barebones.stopped` and `setprop ctl.start` is issued for each when HyperOS returns.
  - **User apps:** processes with uid >= 10000 are killed to reclaim RAM, except the HyperLinux app, the frozen phone/Bluetooth packages, and packages in `HYPERLINUX_BAREBONES_KEEP_PKGS` (comma-separated). App data is untouched; HyperOS relaunches apps on demand after return.
  - Logs record `MemAvailable` and process count before/after, e.g. `barebones: stopped N services, killed M app processes (MemAvailable X->YkB ...)`.
- Set `HYPERLINUX_BAREBONES=0` to disable this mode; during development keep the development shell package in `HYPERLINUX_BAREBONES_KEEP_PKGS` so the session controller is not killed.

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
