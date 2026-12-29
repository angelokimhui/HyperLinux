#!/system/bin/sh
# HyperLinux read-only device probe.
# Collects capability info for the Linux/DENIAL bring-up. Changes nothing.
set -u

echo "== HyperLinux probe =="
echo "date: $(date 2>/dev/null)"
echo "kernel: $(uname -a 2>/dev/null)"
echo "device: $(getprop ro.product.device 2>/dev/null) / $(getprop ro.product.model 2>/dev/null)"
echo "build: $(getprop ro.build.display.id 2>/dev/null)"
echo "selinux: $(getenforce 2>/dev/null)"

echo
echo "== root =="
if [ "$(id -u)" = "0" ]; then echo "uid=0 (root)"; else echo "uid=$(id -u) (not root; some checks will be limited)"; fi

echo
echo "== kgsl / GPU =="
ls -l /dev/kgsl-3d0 2>&1
for f in gpu_model gpuclk devfreq/cur_freq devfreq/governor devfreq/available_frequencies; do
  p="/sys/class/kgsl/kgsl-3d0/$f"
  [ -r "$p" ] && echo "$f: $(cat "$p" 2>/dev/null)"
done
echo "kgsl version: $(cat /sys/class/kgsl/kgsl-3d0/version 2>/dev/null || echo unknown)"
echo "kgsl dmesg (tail):"
dmesg 2>/dev/null | grep -i kgsl | tail -n 5

echo
echo "== DRM / KMS =="
ls -l /dev/dri 2>&1
for c in /sys/class/drm/card*-*/status; do
  [ -r "$c" ] && echo "$(basename "$(dirname "$c")"): $(cat "$c" 2>/dev/null)"
done
for c in /sys/class/drm/card*-*/modes; do
  [ -r "$c" ] && echo "$(basename "$(dirname "$c")") modes: $(head -n 2 "$c" 2>/dev/null | tr '\n' ' ')"
done

echo
echo "== backlight =="
for b in /sys/class/backlight/*; do
  [ -d "$b" ] || continue
  echo "$(basename "$b"): max=$(cat "$b/max_brightness" 2>/dev/null) cur=$(cat "$b/actual_brightness" 2>/dev/null)"
done

echo
echo "== input devices =="
grep -H '' /proc/bus/input/devices 2>/dev/null | grep -E '^(Name|Handlers)' | head -n 40

echo
echo "== kexec =="
if [ -r /proc/config.gz ]; then
  (zcat /proc/config.gz 2>/dev/null || gzip -dc /proc/config.gz 2>/dev/null) | grep -E 'CONFIG_KEXEC|CONFIG_KGSL|CONFIG_DRM_MSM|CONFIG_CGROUPS|CONFIG_USER_NS|CONFIG_PID_NS|CONFIG_MOUNT_NS' || echo "no matching config symbols"
else
  echo "/proc/config.gz not readable"
fi
ls -l /proc/kexec* 2>/dev/null || true

echo
echo "== namespaces / chroot tools =="
for t in unshare nsenter chroot mount toybox busybox; do
  command -v "$t" >/dev/null 2>&1 && echo "$t: $(command -v "$t")" || echo "$t: missing"
done
[ -r /proc/self/status ] && grep -E '^(CapEff|Seccomp):' /proc/self/status

echo
echo "== storage =="
df -h /data /data/local/tmp 2>/dev/null

echo
echo "== Wi-Fi =="
ip -o link show 2>/dev/null | awk -F': ' '{print $2}' | tr '\n' ' '; echo
pidof wpa_supplicant 2>/dev/null && echo "wpa_supplicant running" || echo "wpa_supplicant: not seen"
echo "wlan0 addr: $(ip -4 -o addr show wlan0 2>/dev/null | awk '{print $4}' | tr '\n' ' ')"

echo
echo "== done (read-only) =="
