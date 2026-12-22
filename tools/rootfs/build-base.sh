#!/usr/bin/env bash
# Build the base root file system from source with Buildroot: C library, busybox, SSH, ALSA and
# network tools, as configured in buildroot-wembley/. build-rootfs.sh puts the unit's own
# programs on top. Needs network access and about 2.5 GB; Buildroot checks every download's hash.
#
# Usage: tools/rootfs/build-base.sh [output-dir]    (default: out/rootfs-base)
# The work directory, out/buildroot, is reused: delete it to start over.
case "${1-}" in
-h|--help) sed -n '2,/^[^#]/s/^# \{0,1\}//p' "$0"; exit 0 ;;
-*) echo "$0: unknown option $1 (see --help)" >&2; exit 2 ;;
esac
set -euo pipefail

REPO="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${1:-$REPO/out/rootfs-base}"
DL="$REPO/out/dl"
WORK="$REPO/out/buildroot"
BR=buildroot-2026.08
BR_URL=https://buildroot.org/downloads/$BR.tar.xz
BR_SHA256=87aaca4164ea9d5c8085854953018263f7963f07c22e73a2a2185cc98c581c34

die() { echo "ERROR: $*" >&2; exit 1; }

mkdir -p "$DL" "$WORK" "$OUT"
if [ ! -f "$DL/$BR.tar.xz" ]; then
	curl -fsSL -o "$DL/$BR.tar.xz.part" "$BR_URL" && mv "$DL/$BR.tar.xz.part" "$DL/$BR.tar.xz"
fi
echo "$BR_SHA256  $DL/$BR.tar.xz" | sha256sum --check --quiet || die "$BR.tar.xz: unexpected checksum"
[ -f "$WORK/$BR/Makefile" ] || tar -xJf "$DL/$BR.tar.xz" -C "$WORK"

# Without the ceiling, Buildroot puts this repository's commit in /etc/os-release.
br() { GIT_CEILING_DIRECTORIES="$WORK" make -C "$WORK/$BR" O="$WORK/output" BR2_EXTERNAL="$REPO/buildroot-wembley" BR2_DL_DIR="$DL/buildroot" "$@"; }

echo "building, log: $WORK/build.log"
br wembley_defconfig >"$WORK/build.log" 2>&1 || { tail -20 "$WORK/build.log"; die "configuration failed"; }
# Buildroot silently drops options it doesn't know or can't enable.
while IFS= read -r line; do
	grep -qxF -- "$line" "$WORK/output/.config" || die "Buildroot didn't accept: $line"
done < <(grep -E '^BR2_' "$REPO/buildroot-wembley/configs/wembley_defconfig")
br -j"$(nproc)" >>"$WORK/build.log" 2>&1 || { tail -40 "$WORK/build.log"; die "build failed"; }

cp "$WORK/output/images/rootfs.squashfs" "$OUT/rootfs.squashfs"
echo "base:   $OUT/rootfs.squashfs"
echo "sha256: $(sha256sum "$OUT/rootfs.squashfs" | cut -d' ' -f1)"
