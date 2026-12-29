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
      │  Volume Up + Volume Down held ~1.5 s  (evdev)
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

- Android exposes Adreno 830 through **kgsl** (`/dev/kgsl-3d0`), not a DRM render node.
- **Mesa Turnip** has a kgsl backend; **Zink** provides OpenGL/GLES on top of it. Denial's Stagecraft renderer prefers Vulkan and falls back to GLES.
- Kernel kgsl loads Adreno firmware from `/vendor`; GPU clock/thermal stay on stock `msm-adreno-tz`.
- **Open risk:** Denial's Smithay/GBM output path expects a DRM render device. With kgsl there is no render node, so GPU acceleration needs either:
  1. a patched Denial/GBM path that renders through Turnip kgsl and presents via shared buffers, or
  2. a nested Wayland setup (Turnip kgsl renders in the session, frames reach KMS through the relay or a headless host).
- **Fallback:** Mesa llvmpipe software rendering (`DENIAL_NO_VULKAN=1` / `--software-rendering`); fine for terminal/light desktop on 8 cores.
- Mesa must be built with the kgsl KMD enabled (`-Dfreedreno-kmds=kgsl,drm`) and the phone's `msm_kgsl.h` UAPI headers, since distro packages are usually DRM-only.

## Userspace / chroot

- Debian 13 arm64 minimal rootfs unpacked under `/data/local/tmp/hyperlinux/rootfs`.
- Enter with mount + PID namespaces (`unshare`), bind-mounting `/dev`, `/proc`, `/sys`, `/dev/pts`; `/vendor` and `/system` stay available read-only if firmware/tools need them.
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

## Shipping (app, not Termux)

The user-facing product is a standalone Android app (`com.angelokimhui.hyperlinux`): it downloads/imports and verifies the rootfs + Mesa-kgsl payloads into the shared Download cache, extracts them into `/data/local/tmp/hyperlinux/`, and runs the bundled takeover/return scripts as root. Termux is only a development shell; no user-facing step may depend on Termux binaries or its prefix. See [app.md](app.md).

## What is retired from Hyper-iOS

- iKernel, iDroid fork, Metal2Vulkan/Reims GPU host, SwiftUI/RenderBox tuning, iOS IPSW preparation, app-side panel-link client for iOS frames.
- The Hyper-iOS Android app is not part of HyperLinux; the takeover/relay scripts and safety findings are the reusable assets.
