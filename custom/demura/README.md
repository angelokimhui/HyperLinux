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
  run after HyperOS display services are stopped and before Denial starts:
  creates an HFC framebuffer from the snapshot, then attaches the HFC skip
  planes + calibration CRTC properties in one `TEST_ONLY`-checked atomic
  commit. It writes `HYPERLINUX_DEMURA_PLANES=<ids>` to `DEMURA.env` and exits
  (the kernel keeps the framebuffer/planes; closing the fd drops DRM master).
- The supervisor passes `HYPERLINUX_DEMURA_PLANES` into the chroot; the
  patched Denial `drm` crate hides those plane IDs from its plane pool so
  `release_inherited_planes`, overlays and plane-color never reset or reuse
  the HFC planes. Denial's primary-plane commits then leave the HFC planes and
  CRTC calibration properties attached.
- `hyperlinux-demura --cleanup DEMURA.env` runs after Denial stops and before
  HyperOS display services restart: it detaches the HFC skip planes and
  removes the HFC framebuffer so nothing stale remains for SurfaceFlinger.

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
