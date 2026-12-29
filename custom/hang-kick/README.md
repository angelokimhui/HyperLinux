# hang_detect kick helper

Xiaomi's kernel `hangdetect` module (`drivers/xiaomi/hangdetect/hang_detect.c`)
watches the heartbeat that HyperOS `system_server` sends through
`/dev/Monitor_Hang` (`ioctl(fd, 0x8004700a, 120)` via `libscout.so`
`ScoutSystemMonitor.WDTMonitor`). When the takeover stops `zygote`/
`system_server`, the heartbeat stops and the kernel reboots the phone after
about two minutes (the 22:43 and 00:38 reboots).

`hyperlinux-hang-kick` repeats the same ioctl every 20 seconds from the
supervisor, starting before HyperOS stops and stopping after it returns. It is
a userspace-only, volatile heartbeat; it does not unload kernel modules and
writes nothing persistent.
