#!/usr/bin/env bash
# Cross-build an NTP client for the unit: busybox 1.38.0 (the rootfs's own version) with only
# its ntpd applet, from pinned sources.
#
# The rootfs's busybox has no ntpd, and the unit has no battery-backed clock, so it starts in
# 1970 at every boot. Log timestamps need the real time. Client only: no NTP server, no
# config file. Links only against the C library.
#
# Usage: tools/ntp/build-ntpd.sh [output-dir]    (default: out/ntpd)
# Sources are fetched once into out/dl/ and checked against the hash below.
case "${1-}" in
-h|--help) sed -n '2,/^[^#]/s/^# \{0,1\}//p' "$0"; exit 0 ;;
-*) echo "$0: unknown option $1 (see --help)" >&2; exit 2 ;;
esac
set -euo pipefail

REPO="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${1:-$REPO/out/ntpd}"
DL="$REPO/out/dl"
TC="$REPO/toolchains/powerpc-e300c3--glibc--stable-2024.02-1"
CROSS="$TC/bin/powerpc-buildroot-linux-gnu-"

BB_URL=https://busybox.net/downloads/busybox-1.38.0.tar.bz2
BB_TAR=busybox-1.38.0.tar.bz2
BB_SHA256=34f9ea6ff8636f2c9241153b9114eefa9e65674a45318ae1ef95bb5f31c53bb2

die() { echo "ERROR: $*" >&2; exit 1; }

[ -x "${CROSS}gcc" ] || die "toolchain missing: run tools/kernel/build-kernel.sh once to extract it"
mkdir -p "$DL"
if [ ! -f "$DL/$BB_TAR" ]; then
	curl -fsSL -o "$DL/$BB_TAR.part" "$BB_URL" && mv "$DL/$BB_TAR.part" "$DL/$BB_TAR"
fi
echo "$BB_SHA256  $DL/$BB_TAR" | sha256sum --check --quiet || die "$BB_TAR: unexpected checksum"

WORK="$(mktemp -d)"
trap 'rm -rf -- "$WORK"' EXIT
tar -xjf "$DL/$BB_TAR" -C "$WORK"
SRC="$WORK/busybox-1.38.0"

# No timestamp or host details in the binary, so builds are repeatable.
export KCONFIG_NOTIMESTAMP=1 KBUILD_BUILD_USER=build KBUILD_BUILD_HOST=build
MAKEARGS=(-s -C "$SRC" ARCH=powerpc CROSS_COMPILE="$CROSS")
make "${MAKEARGS[@]}" allnoconfig >/dev/null
setcfg() { # symbol value
	sed -i -e "/^CONFIG_$1=/d" -e "/^# CONFIG_$1 is not set/d" "$SRC/.config"
	echo "CONFIG_$1=$2" >>"$SRC/.config"
}
setcfg NTPD y
setcfg FEATURE_SYSLOG y
setcfg FEATURE_NTPD_SERVER n
setcfg FEATURE_NTPD_CONF n
# No shell: ntpd alone.
setcfg SH_IS_ASH n
setcfg SH_IS_NONE y
setcfg SHELL_ASH n
setcfg EXTRA_CFLAGS "\"-ffile-prefix-map=$WORK=/build\""
# New questions get their defaults (yes may die of SIGPIPE when make is done).
(set +o pipefail; yes "" | make "${MAKEARGS[@]}" oldconfig >/dev/null)
grep -qx 'CONFIG_NTPD=y' "$SRC/.config" || die "ntpd not enabled"
grep -qE '^CONFIG_FEATURE_NTPD_(SERVER|CONF)=y' "$SRC/.config" && die "ntpd server or config file enabled"
cp "$SRC/.config" "$WORK/final.config"
make "${MAKEARGS[@]}" >"$WORK/build.log" 2>&1 || { tail -30 "$WORK/build.log"; die "build failed"; }

mkdir -p "$OUT"
"${CROSS}strip" -o "$OUT/ntpd" "$SRC/busybox_unstripped"

# A PowerPC binary with the ntpd applet, needing nothing beyond the C library.
"${CROSS}readelf" -h "$OUT/ntpd" | grep 'PowerPC' >/dev/null || die "not a PowerPC binary"
strings "$OUT/ntpd" | grep '^ntpd$' >/dev/null || die "no ntpd applet in the binary"
NEEDED="$("${CROSS}readelf" -d "$OUT/ntpd" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | sort | tr '\n' ' ')"
for lib in $NEEDED; do
	case "$lib" in
	libc.so.6 | libm.so.6 | libresolv.so.2) ;;
	*) die "ntpd needs $lib, which isn't checked against the rootfs" ;;
	esac
done

echo "applets: $(grep -E '^CONFIG_[A-Z0-9_]+=y' "$WORK/final.config" | grep -vE '^CONFIG_(FEATURE_|PLATFORM_|LFS|SHOW_|BUSYBOX|STATIC|PIE|USE_|DESKTOP|EXTRA|DEBUG|NO_|WERROR|INSTALL|LONG_OPTS|SUBST|NOMMU|INCLUDE|CROSS|SYSROOT)' | tr '\n' ' ')"
echo "binary:  $OUT/ntpd"
echo "size:    $(stat -c %s "$OUT/ntpd") bytes"
echo "needs:   $NEEDED"
echo "sha256:  $(sha256sum "$OUT/ntpd" | cut -d' ' -f1)"
