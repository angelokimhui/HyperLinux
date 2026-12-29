#!/bin/bash
# Install Denial WM from its signed first-party APT repository into a Debian 13
# (trixie) arm64 rootfs. Run inside the rootfs chroot as root.
set -euo pipefail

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
denial-session --check || true
