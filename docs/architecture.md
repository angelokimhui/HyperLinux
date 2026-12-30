# Architecture

## Target

- **Device:** Xiaomi 15 (`dada`, `24129PN74G`), Snapdragon 8 Elite / SM8750, Adreno 830.
- **Host kernel:** stock Android GKI kernel (Linux) — used as-is. No kexec, no mainline kernel, no partition writes.
- **Root:** temporary root, same model as Hyper-iOS; root never persists and no root daemon/module is installed.
- **No system modification:** nothing outside `/data/local/tmp/hyperlinux/` and volatile runtime state is written. See [safety.md](safety.md) for the full invariant list (no partition/system edits, no `persist.*` writes, SELinux restored on return).
- **Stage:** `/data/local/tmp/hyperlinux/` (rootfs, config, logs, runtime, markers) — plain userdata, removable with `rm -rf`.

## Session lifecycle

```
HyperOS running
      │  user triggers switch
      ▼
hyperlinux-takeover.sh
  ├─ cooldown guard (>= 3 min since last takeover unless override)
  ├─ snapshot panel calibration + HFC demura planes (before composer stops)
  ├─ stop zygote / zygote_secondary, surfaceflinger, composer, optional heavy services
  ├─ keep wpa_supplicant alive (Wi-Fi association survives)
  ├─ reset volatile crashrecovery.* window/counters (RescueParty guard)
  ├─ bind /dev /proc /sys /dev/pts into rootfs, enter mount/pid namespace + chroot
  └─ start session init (Denial session, or console MVP)
      │
      │  Volume Up + Volume Down held ~1 s  (evdev)
      ▼
hyperlinux-takeover.sh return path
  ├─ SIGTERM session processes, release DRM master
  ├─ restore brightness / input state
  ├─ restart init services from zygote's onrestart (netd, wificond, media, ...)
  ├─ wait for HyperOS boot_completed
  └─ record timestamp for cooldown; verify no new crash/recovery entries
```

### Safety rules carried over from Hyper-iOS

- **Never start a second session before the cooldown expires.** Two rapid switch/return cycles triggered Xiaomi RescueParty factory-reset prompts; 3 minutes is the validated minimum, 15 minutes is the conservative default for unattended runs.
- **Reset only volatile `crashrecovery.*` properties** before HyperOS restarts; never write `persist.*` or other persistent factory-reset state.
- **Restore runtime state on return:** backlight, temporary frequency floors, SELinux enforcing if toggled, DRM/evdev release — per the return checklist in [safety.md](safety.md).
- **No system writes, ever:** the session never touches partitions, `/system`, `/vendor`, `/boot`, `/metadata`, or `/data/adb`; a reboot always returns clean stock HyperOS.
- **Keep `wpa_supplicant` alive** and restore services through zygote's `onrestart` path; `netd` comes back cleanly with it.
- **All probing is read-only** unless a test is explicitly armed.

## Display / KMS

The display path is the main integration point.

- **Hardware:** SM8750 SDE (`/dev/dri/card0`), 1200×2670 panel, 1170×2604 guest mode at 3× scale.
- **Required panel programming (proven in Hyper-iOS):**
  - single full-width SDE plane preferred (avoids split-plane centre seam)
  - 256-byte aligned pitch (4864 for 1170 px)
  - calibration property snapshot (IGC/GC/gamut/SPR/demura/backlight blocks)
  - HFC demura snapshot: 256×2670 ARGB framebuffer attached to the skip-blending planes together with the demura properties in the same atomic commit
  - gamma-2.0 slider brightness mapping with safe floor
- **Two integration options:**

| Option | How | Trade-off |
| --- | --- | --- |
| **A. Denial owns DRM** | `denial-session` opens `/dev/dri/card0` via libseat/seatd and does its own atomic commits. Port the calibration + HFC commit into Denial's DRM backend (or a small pre/post hook) so the panel stays calibrated. | Zero-copy, direct scanout, 120 Hz; requires a small Denial patch (GPL-3.0-or-later) or upstreamable hook. |
| **B. Relay stays KMS master** | Keep the Hyper-iOS `hyperios-panel` relay as display server; run Denial nested on a headless Wayland host and forward frames over the panel-link socket. | Reuses proven display code unchanged; adds one compositing hop and a readback per frame. |

Start with **A with software rendering** for the first Denial bring-up; fall back to **B** if patching the DRM backend blocks progress.

## GPU

- Android exposes Adreno 830 through **kgsl** (`/dev/kgsl-3d0`), not a DRM render node. `/dev/dri/card0` (`msm_drm`) is display-only for our purposes.
- **Mesa Turnip** (Vulkan) has a kgsl backend. Mesa 26.3.3 has **no Gallium freedreno kgsl winsys**, so GLES/EGL reaches the GPU through **zink** (GLES → zink → Vulkan → Turnip → kgsl). Flutter's Impeller renderer uses Turnip directly; Denial's compositor uses GLES through zink.
- Kernel kgsl loads Adreno firmware from `/vendor`; GPU clock/thermal stay on stock `msm-adreno-tz`.
- **Resolved:** Denial's Smithay/GBM output path needs a DRM node (it opens `/dev/dri/card0` via libseat and requires DRM master), but its EGL/GBM display works on that node with `MESA_LOADER_DRIVER_OVERRIDE=zink` and `VK_DRIVER_FILES=.../freedreno_icd.aarch64.json`; GBM buffers are allocated on card0 and Turnip renders on `/dev/kgsl-3d0`.
- **Custom Mesa:** built from pinned Mesa 26.3.3 with `-Dfreedreno-kmds=kgsl -Dgallium-drivers=freedreno,zink -Dvulkan-drivers=freedreno -Dglvnd=disabled`; the patch, build script and install script live in [`custom/mesa/`](../custom/mesa/). `install.sh` must replace Debian's GLVND `libEGL.so.1`/`libGLESv2.so.2` wrappers or EGL stays on Debian's Mesa version.
- **Fallback:** Denial `--software-rendering` (Mesa `kms_swrast` over `softpipe`); fine for bring-up on 8 cores.
- `LIBSEAT_BACKEND=builtin` + `SEATD_VTBOUND=0` is required inside the chroot (Android has no `/dev/tty0` for VT activation).

## Userspace / chroot

- Debian 13 arm64 minimal rootfs unpacked under `/data/local/tmp/hyperlinux/rootfs`.
- Enter with a plain `chroot` + bind mounts of `/dev`, `/proc`, `/sys`, `/dev/pts` (the stock kernel has `CONFIG_USER_NS`/`CONFIG_PID_NS` unset, so `unshare` is unavailable); `/vendor` and `/system` stay available read-only if firmware/tools need them.
- Session environment: `/run`, `/tmp`, `/dev/shm` on tmpfs; `/data` shared paths for home/config if desired.
- Android's `init` remains PID 1 outside the namespace; HyperOS userspace services stay stopped for the session.

## Denial WM requirements on this platform

- **Session launcher:** `/usr/bin/denial-session` (resolves DRM, validates output config, starts `deniald` + Flutter shell).
- **Seat/device access:** `seatd` (or logind if systemd is running) for DRM + evdev; `libinput`, `libxkbcommon`, `udev` as packaged.
- **D-Bus:** system bus for polkit/NetworkManager/portals if available; session bus for desktop services. Without a systemd user manager Denial still runs: the launcher owns the compositor lifecycle and D-Bus activation still receives the session endpoints.
- **Services:** Polkit agent, portals (`denial-portal.service`), Xwayland (optional), PipeWire/WirePlumber (audio, optional initially), NetworkManager (optional; the Wi-Fi bridge can supply `wlan0` + DNS directly).
- **Do not install KDE packages** — Denial explicitly warns that leftover KDE services break sessions.

## Input

- evdev devices: `event7` touch, `event1` `pmic_pwrkey`, `event0`/`event2` volume keys (verify with the probe; indices may shift).
- The takeover supervisor listens for the Volume Up + Volume Down chord; Linux/Denial opens the same evdev nodes directly for touch and keys (evdev broadcasts to all readers).
- Power-key sleep/blanking is handled by Denial's logind/idle logic where available; the supervisor restores brightness on return.

## Networking

- Keep `wpa_supplicant` running so the Wi-Fi association is not deauthenticated when `system_server` stops.
- The Linux session uses the existing `wlan0` IP; write `resolv.conf` with the current DNS servers (or a local resolver) because `netd`'s resolver is gone with the framework.
- Optional later: NetworkManager inside the rootfs managing `wlan0` directly.

## Shipping (standalone Android app)

The user-facing product is a standalone Android app (`com.angelokimhui.hyperlinux`): it fetches and verifies the latest compiled rootfs, helpers, patched deniald and Mesa-kgsl payloads from this repo's GitHub release, extracts them into `/data/local/tmp/hyperlinux/`, and runs the bundled takeover/return scripts as root. No user-facing step depends on any external terminal app or its binaries. See [app.md](app.md).

## What is retired from Hyper-iOS

- iKernel, iDroid fork, Metal2Vulkan/Reims GPU host, SwiftUI/RenderBox tuning, iOS IPSW preparation, app-side panel-link client for iOS frames.
- The Hyper-iOS Android app is not part of HyperLinux; the takeover/relay scripts and safety findings are the reusable assets.
