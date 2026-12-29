# Demura / panel calibration helper

The SM8750 SDE demura block needs the panel's factory calibration properties
(`SDE_DEMURA_*`, `SDE_DSPP_*`, `SDE_SPR_*`) **and** the demura HFC
skip-blending planes (a 256×2670 ARGB framebuffer on two `blend_op=skip_blending`
planes) in the same atomic commit; otherwise Denial's clean modeset shows
uncalibrated OLED mura/burn-in. This helper adapts the proven Hyper-iOS panel
relay code (MIT, same author) for HyperLinux:

- `hyperlinux-demura --save-calib CALIB.bin --save-hfc HFC.bin`
  read-only snapshot of the live HyperOS composer CRTC calibration properties
  and active HFC framebuffer/plane descriptors. Run before stopping HyperOS.
- `hyperlinux-demura --apply CALIB.bin HFC.bin DEMURA.env`
  run after HyperOS display services are stopped and before Denial starts.
  It mirrors the Hyper-iOS SDE handshake: reset the connector/CRTC and detach
  planes left by HyperOS, commit the mode alone, then attach a full-panel
  primary plane + the HFC skip planes + the calibration CRTC properties in
  one `TEST_ONLY`-checked atomic commit. SDE only validates the demura
  skip-blend geometry when a primary plane is in that attach commit, so the
  helper tries plane 129 first (the plane Denial uses) and then other usable
  primary planes. A holder child keeps the DRM fd/framebuffers alive while
  releasing DRM master to Denial. It writes `HYPERLINUX_DEMURA_PLANES=<ids>`,
  `HYPERLINUX_DEMURA_PRIMARY_PLANE`, and framebuffer ids to `DEMURA.env`.
- The supervisor passes `HYPERLINUX_DEMURA_PLANES` into the chroot; the
  patched Denial `drm` crate hides those plane IDs from its plane pool so
  `release_inherited_planes`, overlays and plane-color never reset or reuse
  the HFC planes. Denial's primary-plane commits then leave the HFC planes and
  CRTC calibration properties attached.
- `--apply` also writes `DEMURA.env.meta` with the HFC plane properties/fb
  and CRTC calibration property IDs/values. The supervisor exposes it to
  Denial as `HYPERLINUX_DEMURA_META`; Denial's patch `0007-demura-safe-dpms`
  detaches the HFC planes before a DPMS CRTC clear (preventing the SDE kernel
  panic seen with skip-blend planes left attached) and reattaches them with
  the calibration properties after the wake frame. Missing metadata aborts
  the demura attach and cleans up rather than running unsafe.
- `hyperlinux-demura --cleanup DEMURA.env` runs after Denial stops and before
  HyperOS display services restart: it detaches the HFC skip planes and the
  held primary plane and removes the HFC/black framebuffers so nothing stale
  remains for SurfaceFlinger. The session holder normally does this on
  SIGTERM; `--cleanup` is the fallback if the holder died.

Snapshots are taken fresh on every takeover (never hardcoded). Set
`HYPERLINUX_DEMURA=0` to disable the helper for a session.

## Files

- `hyperlinux-demura.c` — adapted from Hyper-iOS `relay/hyperios-panel.c`
  (MIT); adds the `--apply` mode for Denial.
- `build.sh` — builds `bin/hyperlinux-demura` with Termux clang or Android NDK.
- `.github/workflows/android-helpers.yml` builds all Android-side helpers
  (`hyperlinux-demura`, `hyperlinux-return-chord`, `hyperlinux-camera`) on
  GitHub runners.

Snapshot format (HCAL/HHFC) and validation details are documented in the
source and [docs/hardware-handover.md](../../docs/hardware-handover.md).
