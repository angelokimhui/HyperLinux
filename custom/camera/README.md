# Camera handover backend (Android Camera2 NDK helper)

HyperLinux's Linux userspace cannot capture from the Qualcomm camera nodes
directly: `/dev/video0` (`cam-req-mgr`), `/dev/video1` (`cam_sync`),
`/dev/video32`/`/dev/video33`, and `/dev/media0..2` are not standard V4L2
capture devices. Like Hyper-iOS, the handover path is a native **Android-side
Camera2 NDK helper** running beside the root supervisor while `cameraserver`
and `vendor.camera-provider` are alive.

- **Source:** `hyperlinux-camera.c` (CLI + hostlink utilities) and
  `hostlinks-camera.c` (Camera2 NDK preview/still bridge, adapted from
  Hyper-iOS `relay/hostlinks-camera.c`, MIT, same author). `hostlinks.h` is
  the shared protocol header.
- **Build (`build.sh`, run with clang/Android NDK):**
  `clang --target=aarch64-linux-android29` against the device's
  `/system/lib64` NDK libraries (`libcamera2ndk`, `libmediandk`, `libandroid`,
  `libbinder_ndk`). The `bin/hyperlinux-camera` wrapper sets
  `LD_LIBRARY_PATH=/system/lib64` because the build clang adds its own RUNPATH.

```sh
bash custom/camera/build.sh
# enumerate logical back/ultra-wide/front cameras (safe while HyperOS is up):
su -c 'custom/camera/bin/hyperlinux-camera --capabilities /data/local/tmp/hyperlinux/logs/camera-capabilities.json'
# bridge for a Linux-side consumer (starts listening on the stage socket):
su -c 'custom/camera/bin/hyperlinux-camera --bridge /data/local/tmp/hyperlinux/logs/camera.sock'
```

Verified pre-takeover on the Xiaomi 15: `--capabilities` returned the front
(3264×2448) and back/back-ultra-wide (4096×3072) lenses via Camera2 NDK while
HyperOS was running.

## What still needs wiring

- **Linux-side consumer:** a helper/PipeWire source inside the chroot that
  connects to `logs/camera.sock`, receives the NV12 preview/still stream, and
  exposes camera frames to Linux apps. The socket protocol is documented in
  `hostlinks-camera.c` (modes 5/6/7 preview+stills, mode 10 zoom negotiation).
- **Supervisor lifecycle:** start the bridge before stopping display services
  when camera handover is enabled, and stop it on return. `cameraserver` and
  `vendor.camera-provider` are restarted/checked on return in
  `scripts/hyperlinux-takeover.sh`.
- **Validation:** depends on the display/input bring-up being stable.

See [`docs/hardware-handover.md`](../../docs/hardware-handover.md) for the
network and camera handover checklist.
