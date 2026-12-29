# HyperLinux

**Native aarch64 Linux on the Xiaomi 15 (`dada`) — HyperOS userspace stopped for the session, Denial WM as the interface.**

HyperLinux runs a real Linux userspace directly on the phone's Android GKI kernel (no guest kernel, no emulation) inside a Debian 13 arm64 rootfs, with the same userspace-takeover model proven in [Hyper-iOS](https://github.com/angelokimhui/Hyper-iOS):

- HyperOS `zygote` / SurfaceFlinger / composer are stopped for the session.
- The display is owned through DRM/KMS with the SM8750 panel calibration and demura/HFC blocks applied.
- Touch, power and volume keys come from evdev; the Wi-Fi association is preserved across the switch.
- **Volume Up + Volume Down held ~1 s** returns to HyperOS; the return path restarts init services cleanly and respects the RescueParty cooldown.
- **No system modifications:** no partition writes, no system/vendor edits, no persistent properties, no root persistence. The bootloader stays locked, root stays temporary, and everything session-related lives in `/data/local/tmp/hyperlinux/` or volatile runtime state — see [docs/safety.md](docs/safety.md).

The desktop/phone shell is **[Denial](https://github.com/denialwm/denial)** (Rust/Smithay Wayland compositor with a touch-first mobile shell).

**Shipped as a standalone Android app** (`com.angelokimhui.hyperlinux`) — not via Termux. The app manages the rootfs/runtime payloads, runs the bundled takeover/return scripts with temporary root, and shows the session logs. Termux is only a development scratch shell.

> Status: **early bring-up** — Debian 13 arm64 rootfs, Denial 0.7.12, custom Mesa 26.3.3 (Turnip + zink via kgsl) and the guarded takeover/return supervisor are working in the development stage; the first on-screen Denial takeover test and the standalone app packaging are next.

## Why this is simpler than Hyper-iOS

The Android kernel already *is* Linux. There is no iKernel, no XNU, no Metal2Vulkan/Reims translation layer. Linux syscalls are native, the CPU runs natively, and the stock Adreno `msm-adreno-tz` governor / thermal handling stays in place.

## Base choice

| Option | Verdict |
| --- | --- |
| **Debian 13 (trixie) arm64, minimal** | **Recommended.** Denial ships first-party signed ARM64 APT packages for Debian 13; glibc 2.41 satisfies Denial's 2.39 baseline; stable and aarch64-friendly. |
| Ubuntu 24.04 / 26.04 LTS arm64 | Supported by Denial; heavier, same package path. |
| Fedora 44 / 45 aarch64 | Supported by Denial; newer stack, more churn. |
| Arch Linux ARM | Denial supports it, but rolling release is a weaker "stable base". |
| Alpine 3.24 aarch64 | Not recommended: Denial's Alpine APKs are x86-64 only and the Flutter engine is glibc-based. |

See [docs/base-rootfs.md](docs/base-rootfs.md) for the exact rootfs plan and [docs/architecture.md](docs/architecture.md) for the takeover, display, GPU and networking design.

## Repository layout

| Path | Contents |
| --- | --- |
| [`docs/safety.md`](docs/safety.md) | Hard invariants: locked bootloader, temporary root, no system modification |
| [`docs/app.md`](docs/app.md) | Standalone Android app: payload management, bundled scripts, session flow, CI packaging |
| [`docs/architecture.md`](docs/architecture.md) | Takeover flow, session layout, display/KMS, GPU, networking, safety rules |
| [`docs/base-rootfs.md`](docs/base-rootfs.md) | Debian 13 arm64 rootfs + Denial WM package plan |
| [`scripts/probe-device.sh`](scripts/probe-device.sh) | Read-only device capability probe (kgsl, DRM, namespaces, root) |
| [`scripts/hyperlinux-ctl.sh`](scripts/hyperlinux-ctl.sh) | Root control script bundled into the app (`info`, `check`, `switch`, `return`) |
| [`scripts/hyperlinux-takeover.sh`](scripts/hyperlinux-takeover.sh) | Guarded HyperOS takeover/return supervisor (stops/restarts framework + display owners, runs Denial in the chroot, Volume Up+Down return chord) |
| [`custom/`](custom/) | Project-specific components: custom Mesa 26.3.3 patches/build/install (Turnip + zink via kgsl), patched Denial 0.7.12 compositor (msm_drm plane fix), and rootfs provisioning scripts |
| [`dev/`](dev/) | Development helpers: chroot entry, Mesa build wrapper |
| [`docs/backend-status.md`](docs/backend-status.md) | Pre-takeover backend bring-up results on the Xiaomi 15 |
| [`docs/hardware-handover.md`](docs/hardware-handover.md) | Network, camera, display and input handover/restore status and validation notes |
| [`app/`](app) | Standalone Android app project (no external UI libraries) |

## Roadmap

1. **Probe** — read-only checks on device (`scripts/probe-device.sh`).
2. **Rootfs** — build/cache a minimal Debian 13 arm64 rootfs, chroot, backend tests without screen takeover.
3. **Takeover** — port the Hyper-iOS takeover/return scripts, cooldown and RescueParty reset.
4. **Denial** — start `denial-session` (software rendering first) on the taken-over display.
5. **GPU** — Mesa Turnip via `kgsl` for Adreno 830 (Mesa built with `-Dfreedreno-kmds=kgsl`); evaluate direct KMS scanout vs relay.
6. **App** — standalone HyperLinux Android app ships rootfs/Mesa payloads + bundled scripts (no Termux).
7. **Polish** — networking bridge, audio, power/blanking, releases.

## Related

- [Hyper-iOS](https://github.com/angelokimhui/Hyper-iOS) — predecessor; takeover, KMS relay, demura/HFC and RescueParty findings carry over.
- [Denial WM](https://github.com/denialwm/denial) — GPL-3.0-or-later Wayland compositor used as the interface.
- [xiaomi-dada](https://github.com/xiaomi-dada) — LineageOS 24 port for the Xiaomi 15 (`dada`, SM8750): device trees, kernel, display/HAL fixes and vendor blobs; hardware reference for panel density (480 dpi for 1200 px width), touch driver, demura service/properties and display bring-up.
