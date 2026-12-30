# Android AAudio audio bridge

The downstream SM8750 ALSA card on Xiaomi 15 (`dada`) is **control-only**:
reference trees show every PCM linked to `snd-soc-dummy-dai` and
`snd-soc-dummy`, with no DMA buffer. Android opens `hw:0,31` only to configure
the cs35l43 amplifiers and TDM clocks; real samples go through AudioReach/GSL
(`/dev/aud_pasthru_adsp`, `/dev/msm_audio_ion`). Direct ALSA playback therefore
fails with `EINVAL`/`EPIPE`.

`hyperlinux-audio-bridge` closes the gap:

- PipeWire's `libpipewire-module-pipe-tunnel` sink
  (`hyperlinux_android_out`, config `custom/rootfs/99-hyperlinux-audio-bridge.conf`)
  writes S16_LE stereo 48 kHz PCM to `/run/hyperlinux/audio.pcm`.
- The helper opens that FIFO and writes to an AAudio output stream (`USAGE_MEDIA`,
  `LOW_LATENCY`, shared). Android's AudioFlinger + HAL + AudioReach then drive
  the real cs35l43 speaker path.
- The supervisor starts the helper **before freezing `system_server`** (AudioTrack
  creation blocks on frozen framework services), starts PipeWire, selects
  `hyperlinux_android_out` as the default sink, raises Android media volume to a
  usable level if it is lower (default 90/150, override `HYPERLINUX_MEDIA_VOLUME`),
  and restores the original media volume after HyperOS returns.
- `HYPERLINUX_AUDIO_BRIDGE=0` disables the bridge and removes the PipeWire drop-in
  for that session.

Verified by the user in a Denial session: a 440 Hz tone played with `pw-play`
was audible; `dmesg` showed both cs35l43 amps starting with `PLL Lock INT`.

Build (Android NDK clang targeting Android bionic):

```sh
sh custom/audio/build.sh
```

This produces `bin/hyperlinux-audio-bridge.bin` and a wrapper
`bin/hyperlinux-audio-bridge` that sets `LD_LIBRARY_PATH=/system/lib64` so the
phone's `libaaudio.so` is used rather than host libraries.
