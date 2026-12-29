#!/bin/bash
# Install Denial WM from its signed first-party APT repository into a Debian 13
# (trixie) arm64 rootfs, then add HyperLinux's device output config. Run inside
# the rootfs chroot as root.
set -euo pipefail

SCRIPT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
KEY_URL="https://packages.denialwm.org/denial-repo-key.asc"
EXPECTED_FP="AE4108FA5E91E26BE0EE331E0F5B3AD16E023091"

tmpkey=$(mktemp)
trap 'rm -f "$tmpkey"' EXIT
curl -fsSL "$KEY_URL" -o "$tmpkey"
fp=$(gpg --batch --show-keys --with-colons --fingerprint "$tmpkey" |
     awk -F: '$1=="fpr"{print toupper($10); exit}')
echo "denial repo key fingerprint=$fp"
[ "$fp" = "$EXPECTED_FP" ] || {
  echo "setup-denial.sh: unexpected key fingerprint (expected $EXPECTED_FP)" >&2
  exit 1
}

install -d -m 0755 /etc/apt/keyrings /etc/apt/sources.list.d
install -m 0644 "$tmpkey" /etc/apt/keyrings/denial.asc
cat > /etc/apt/sources.list.d/denial.sources <<'SRC'
Types: deb
URIs: https://packages.denialwm.org/apt
Suites: trixie
Components: main
Architectures: arm64
Signed-By: /etc/apt/keyrings/denial.asc
SRC

apt-get update
DEBIAN_FRONTEND=noninteractive apt-get install -y denial

# HyperLinux output config: disable the msm_drm Virtual connectors, make DSI-1
# primary and use the 200% phone scale. Install both the system drop-in
# (for a normal non-root session) and the root user's config: HyperLinux runs
# the session as root, and denial-session treats a writable
# /root/.config/denial/outputs.conf as direct user state (the drop-in is
# ignored in that case). The packaged /etc/denial/outputs.conf stays untouched.
install -d -m 0755 /etc/denial/outputs.conf.d /root/.config/denial
install -m 0644 "$SCRIPT_DIR/90-hyperlinux.conf" \
  /etc/denial/outputs.conf.d/90-hyperlinux.conf
install -m 0644 "$SCRIPT_DIR/90-hyperlinux.conf" \
  /root/.config/denial/outputs.conf

# HyperLinux network Wi-Fi/SIM status CLI (reads /run/hyperlinux/network).
install -d -m 0755 /usr/local/bin
install -m 0755 "$SCRIPT_DIR/hyperlinux-network-status" /usr/local/bin/hyperlinux-network-status

# Seed Denial shell settings for the phone: keep the panel awake during bring-up
# instead of the mobile default 30 s DPMS/lock (Denial has no working lock
# screen authentication in the chroot anyway). Existing user settings are kept.
if [ ! -e /root/.config/denial/settings.json ]; then
  install -m 0600 "$SCRIPT_DIR/denial-settings-mobile.json" \
    /root/.config/denial/settings.json
fi

# Configure the Denial Mobile shell by default (the supervisor also exports
# DENIAL_SHELL_PROFILE=mobile).
if ! grep -q '^DENIAL_SHELL_PROFILE=' /etc/denial/session.conf; then
  printf '\n# HyperLinux: Xiaomi 15 phone uses the Denial mobile shell\nDENIAL_SHELL_PROFILE=mobile\n' \
    >> /etc/denial/session.conf
fi

denial-session --check || true
