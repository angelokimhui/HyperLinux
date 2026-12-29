# Safety invariants — locked bootloader, temporary root

HyperLinux **must not modify the system**. The bootloader stays locked, root is temporary, and every change made for a session is volatile runtime state that a reboot erases. These are hard requirements for every script, CI job and manual step in this repo.

## Never (no exceptions)

- **No partition writes or flashing:** `/boot`, `/dtbo`, `/vbmeta`, `/super`, `/system`, `/vendor`, `/odm`, `/product`, `/metadata`, `/dev/block/*`, `fastboot`, `heimdall`, `dd` to block devices.
- **No system file edits:** nothing under `/system`, `/vendor`, `/odm`, `/product`, `/system_ext`, `/apex`, `/init.rc`, `/vendor/etc`, `/data/adb` (no Magisk modules, no systemless overlays, no post-fs scripts).
- **No persistent properties:** never write `persist.*` (including `persist.crashrecovery.*`) or `ro.*` properties. Only volatile `setprop` values that disappear on reboot.
- **No root persistence:** no `su` daemon installs, no `magisk`/`ksu` module changes, no init service additions. Root comes from the temporary-root mechanism only and is expected to vanish on reboot.
- **No recovery/wipe attempts:** never trigger RescueParty, recovery, factory reset or metadata changes.

## Allowed (runtime-only, reversible)

- **Stage on userdata:** `/data/local/tmp/hyperlinux/` (rootfs, config, logs, markers). This is ordinary user data, not a system partition; `rm -rf` removes all traces.
- **Session takeover:** `setprop ctl.stop/start zygote`, `zygote_secondary`, `surfaceflinger`, `composer`, and optional heavy services; stopping/killing HyperOS userspace processes.
- **Volatile crashrecovery counters:** reset only volatile `crashrecovery.*` properties before HyperOS restarts so Xiaomi's watchdog does not escalate to a factory-reset prompt. Persistent `persist.*` state is never touched.
- **Display/input ownership:** DRM/KMS master for the session, evdev access, backlight sysfs writes (restore the previous value on return).
- **Temporary performance knobs:** CPU/GPU frequency floors if ever used, restored before returning to HyperOS. Stock `msm-adreno-tz` remains the default.
- **SELinux permissive:** only if a step actually fails while enforcing; `setenforce 0` for the session and `setenforce 1` on return. Never write SELinux policy or labels.
- **Wi-Fi:** keep the existing `wpa_supplicant` process alive; do not rewrite `/data/misc/wifi` configs.

## Return-path checklist

Before **starting** a takeover, clear the volatile Xiaomi RescueParty window with `crashrecovery.*` resets (see `reset_crashrecovery_window` in `scripts/hyperlinux-takeover.sh`): `crashrecovery.boot_mitigation_start=-3600001`, `crashrecovery.rescue_boot_count=0`, `crashrecovery.rescue_boot_start=0`, `crashrecovery.attempting_reboot=false`, `crashrecovery.attempting_factory_reset=false`. Only these volatile properties may be written; `persist.*` RescueParty/boot history is never touched.

Every takeover must, before reporting success:

1. Terminate the Linux session and release DRM master / evdev grabs.
2. Restore backlight, input state, and any temporary frequency floors.
3. Restore SELinux to enforcing if it was toggled.
4. Restart init services from zygote's `onrestart` path (`netd`, `wificond`, media, ...) and wait for `sys.boot_completed=1`.
5. Confirm no new `system_server_crash` Dropbox entries and no `SYSTEM_RECOVERY_LOG` entries.
6. Record the return time and enforce the **3-minute minimum cooldown** before the next takeover (15 minutes for unattended runs) — rapid repeated `system_server` restarts are what triggered RescueParty in Hyper-iOS.
7. Leave no stale stage markers; the next takeover must start from a clean stage.

## Reboot is always the escape hatch

A reboot always brings back stock HyperOS with the bootloader still locked and no system changes. Nothing in HyperLinux may make that untrue.
