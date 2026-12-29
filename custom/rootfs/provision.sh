#!/bin/bash
# Provision the HyperLinux Debian 13 (trixie) arm64 rootfs runtime packages
# and Denial WM. Run inside the rootfs chroot as root, before building Mesa:
#   sh /mnt/host/custom/rootfs/provision.sh
# Then build + install custom Mesa:
#   sh /mnt/host/custom/mesa/build.sh
#   sh /mnt/host/custom/mesa/install.sh
set -euo pipefail

SCRIPT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)

apt-get update
DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
  ca-certificates curl gnupg \
  vulkan-tools mesa-utils strace weston \
  libegl1 libgles2 libgbm1 libvulkan1

bash "$SCRIPT_DIR/setup-denial.sh"
