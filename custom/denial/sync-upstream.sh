#!/bin/bash
# Check denialwm/denial for a newer upstream release and verify whether
# custom/denial/patches/*.patch still apply cleanly.
#
# Usage:
#   sync-upstream.sh --check     report status; exit 0=current, 10=newer+clean,
#                                20=newer+patch conflict, 1=error
#   sync-upstream.sh --update    additionally update custom/denial/upstream.env
#                                when a newer release applies cleanly
#
# Can run on the phone development shell or in CI. Requires curl, tar, sha256sum, patch.
set -euo pipefail

SCRIPT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
ENV_FILE="$SCRIPT_DIR/upstream.env"
PATCH_DIR="$SCRIPT_DIR/patches"
REPO="denialwm/denial"
MODE="--check"
case "${1:-}" in
  --check) MODE="--check" ;;
  --update) MODE="--update" ;;
  *) echo "usage: $0 [--check|--update]" >&2; exit 2 ;;
esac

[ -f "$ENV_FILE" ] || { echo "sync-upstream: missing $ENV_FILE" >&2; exit 1; }
# shellcheck disable=SC1090
. "$ENV_FILE"
PINNED="${DENIAL_VERSION:?missing DENIAL_VERSION in $ENV_FILE}"

latest_tag=""
# Prefer the GitHub releases API (stable releases); fall back to git ls-remote.
if command -v curl >/dev/null 2>&1; then
  _json=$(curl -fsSL -H 'User-Agent: hyperlinux-sync' \
    "https://api.github.com/repos/$REPO/releases/latest" 2>/dev/null || true)
  if [ -n "$_json" ]; then
    latest_tag=$(printf '%s\n' "$_json" | tr ',' '\n' |
      grep -m1 '"tag_name"' | sed 's/.*"tag_name"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/')
  fi
fi
if [ -z "$latest_tag" ] && command -v git >/dev/null 2>&1; then
  latest_tag=$(git ls-remote --tags --refs "https://github.com/$REPO.git" 2>/dev/null |
    awk '{print $2}' | sed 's#refs/tags/##' | sort -V | tail -1)
fi
[ -n "$latest_tag" ] || { echo "sync-upstream: could not determine latest upstream release" >&2; exit 1; }
latest="${latest_tag#v}"

if [ "$latest" = "$PINNED" ]; then
  echo "upstream=$latest pinned=$PINNED status=up-to-date"
  exit 0
fi

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
url="https://github.com/$REPO/archive/refs/tags/$latest_tag.tar.gz"
tarball="$tmp/denial-$latest.tar.gz"
echo "upstream=$latest pinned=$PINNED status=newer"
echo "sync-upstream: fetching $url"
curl -fL --retry 3 -o "$tarball" "$url"
sha=$(sha256sum "$tarball" | awk '{print $1}')
echo "sync-upstream: sha256=$sha"

mkdir -p "$tmp/src"
tar -xzf "$tarball" -C "$tmp/src" --strip-components=1

patches_ok=1
for p in "$PATCH_DIR"/*.patch; do
  [ -e "$p" ] || continue
  if patch -p1 -d "$tmp/src" --dry-run < "$p" >/dev/null 2>&1; then
    echo "sync-upstream: patch ok $(basename "$p")"
    patch -p1 -d "$tmp/src" < "$p" >/dev/null
  else
    echo "sync-upstream: PATCH CONFLICT $(basename "$p")" >&2
    patch -p1 -d "$tmp/src" --dry-run < "$p" 2>&1 | head -20 >&2 || true
    patches_ok=0
  fi
done

if [ "$patches_ok" = 0 ]; then
  echo "upstream=$latest pinned=$PINNED patches=conflict (rebase custom/denial/patches/ and update upstream.env manually)"
  exit 20
fi

echo "upstream=$latest pinned=$PINNED patches=clean"
if [ "$MODE" = "--update" ]; then
  cat > "$ENV_FILE" <<EOF
# Pinned upstream Denial source for custom/denial.
# Keep this compatible with Debian 13 trixie (not rolling): verify a Debian 13
# build before updating with custom/denial/sync-upstream.sh --update.
DENIAL_VERSION=$latest
DENIAL_UPSTREAM_REPO=$REPO
DENIAL_TARBALL_URL=$url
DENIAL_SHA256=$sha
EOF
  echo "sync-upstream: updated $ENV_FILE as $latest"
  echo "next: verify a Debian 13 trixie build via custom-build, test deniald, then deploy"
fi
exit 10
