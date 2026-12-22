#!/usr/bin/env bash
# Cross-build wpa_supplicant for the unit, with WPA3 (SAE), from pinned sources.
#
# Buildroot's own wpa_supplicant build has no SAE, so it can't join a WPA3 network. This builds
# 2.12 for personal networks only: WPA2-PSK and WPA3-SAE with management frame protection, nl80211, fast transition, and
# a log file (-f). No EAP/enterprise, WPS, P2P or D-Bus. It links dynamically against the
# rootfs's own OpenSSL 3.6.4 and libnl 3.12; their sources only provide headers.
#
# Usage: tools/wifi/build-wpa_supplicant.sh [output-dir]    (default: out/wpa_supplicant)
# Sources are fetched once into out/dl/ and checked against the hashes below.
case "${1-}" in
-h|--help) sed -n '2,/^[^#]/s/^# \{0,1\}//p' "$0"; exit 0 ;;
-*) echo "$0: unknown option $1 (see --help)" >&2; exit 2 ;;
esac
set -euo pipefail

REPO="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${1:-$REPO/out/wpa_supplicant}"
DL="$REPO/out/dl"
TC="$REPO/toolchains/powerpc-e300c3--glibc--stable-2024.02-1"
CROSS="$TC/bin/powerpc-buildroot-linux-gnu-"
# The rootfs whose libraries it links against.
ROOTFS="${WEMBLEY_BASE:-$REPO/out/rootfs-base/rootfs.squashfs}"

WPA_URL=https://w1.fi/releases/wpa_supplicant-2.12.tar.gz
WPA_TAR=wpa_supplicant-2.12.tar.gz
WPA_SHA256=08e23937e16d0155e55cab2b51f51fbe10d80a1aa91c4e15442645059b737ef6
SSL_URL=https://github.com/openssl/openssl/releases/download/openssl-3.6.4/openssl-3.6.4.tar.gz
SSL_TAR=openssl-3.6.4.tar.gz
SSL_SHA256=9bffaa1ad1e07b354c21bd3324ec02fa15579f45a7d0494b3e74bc449b7333ef
NL_URL=https://github.com/thom311/libnl/releases/download/libnl3_12_0/libnl-3.12.0.tar.gz
NL_TAR=libnl-3.12.0.tar.gz
NL_SHA256=fc51ca7196f1a3f5fdf6ffd3864b50f4f9c02333be28be4eeca057e103c0dd18

die() { echo "ERROR: $*" >&2; exit 1; }

fetch() { # url file sha256
	if [ ! -f "$DL/$2" ]; then
		curl -fsSL -o "$DL/$2.part" "$1" && mv "$DL/$2.part" "$DL/$2"
	fi
	echo "$3  $DL/$2" | sha256sum --check --quiet || die "$2: unexpected checksum"
}

[ -x "${CROSS}gcc" ] || die "toolchain missing: run tools/kernel/build-kernel.sh once to extract it"
[ -f "$ROOTFS" ] || die "no base image: run tools/rootfs/build-base.sh"
mkdir -p "$DL"
fetch "$WPA_URL" "$WPA_TAR" "$WPA_SHA256"
fetch "$SSL_URL" "$SSL_TAR" "$SSL_SHA256"
fetch "$NL_URL" "$NL_TAR" "$NL_SHA256"

WORK="$(mktemp -d)"
trap 'rm -rf -- "$WORK"' EXIT

# Target libraries, as the unit has them.
unsquashfs -q -no-xattrs -d "$WORK/rootfs" "$ROOTFS" \
	usr/lib/libssl.so usr/lib/libssl.so.3 usr/lib/libcrypto.so usr/lib/libcrypto.so.3 \
	usr/lib/libnl-3.so usr/lib/libnl-3.so.200 usr/lib/libnl-3.so.200.26.0 \
	usr/lib/libnl-genl-3.so usr/lib/libnl-genl-3.so.200 usr/lib/libnl-genl-3.so.200.26.0 \
	>/dev/null
for lib in libssl.so libcrypto.so libnl-3.so libnl-genl-3.so; do
	[ -e "$WORK/rootfs/usr/lib/$lib" ] || die "base rootfs lacks $lib"
done

# OpenSSL headers: Configure plus the generated headers; nothing is compiled.
tar -xzf "$DL/$SSL_TAR" -C "$WORK"
(cd "$WORK/openssl-3.6.4" &&
	./Configure linux-ppc no-asm --cross-compile-prefix="$CROSS" >/dev/null &&
	make -s build_generated >/dev/null)
[ -f "$WORK/openssl-3.6.4/include/openssl/configuration.h" ] || die "OpenSSL headers not generated"

# libnl headers: configure generates netlink/version.h.
tar -xzf "$DL/$NL_TAR" -C "$WORK"
(cd "$WORK/libnl-3.12.0" &&
	./configure -q --host=powerpc-buildroot-linux-gnu CC="${CROSS}gcc" >/dev/null)
[ -f "$WORK/libnl-3.12.0/include/netlink/version.h" ] || die "libnl headers not generated"

tar -xzf "$DL/$WPA_TAR" -C "$WORK"
SRC="$WORK/wpa_supplicant-2.12/wpa_supplicant"
cat >"$SRC/.config" <<'EOF'
CONFIG_DRIVER_NL80211=y
CONFIG_LIBNL32=y
CONFIG_TLS=openssl
CONFIG_SAE=y
CONFIG_IEEE80211R=y
CONFIG_CTRL_IFACE=y
CONFIG_BACKEND=file
CONFIG_DEBUG_FILE=y
EOF

make -s -C "$SRC" wpa_supplicant \
	CC="${CROSS}gcc" \
	LIBNL_INC="$WORK/libnl-3.12.0/include" \
	EXTRA_CFLAGS="-Os -I$WORK/openssl-3.6.4/include -ffile-prefix-map=$WORK=/build" \
	LDFLAGS="-L$WORK/rootfs/usr/lib -Wl,--allow-shlib-undefined" \
	>"$WORK/build.log" 2>&1 || { tail -30 "$WORK/build.log"; die "build failed"; }

mkdir -p "$OUT"
"${CROSS}strip" -o "$OUT/wpa_supplicant" "$SRC/wpa_supplicant"

# SAE must be in, and every library it needs must be on the rootfs.
# (Counted, not grep -q: under pipefail an early exit would kill strings with SIGPIPE.)
SAE_STRINGS="$(strings "$OUT/wpa_supplicant" | grep -c '^SAE: ' || true)"
[ "$SAE_STRINGS" -gt 50 ] || die "SAE missing from the build ($SAE_STRINGS SAE strings)"
NEEDED="$("${CROSS}readelf" -d "$OUT/wpa_supplicant" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | sort | tr '\n' ' ')"
for lib in $NEEDED; do
	case "$lib" in
	libssl.so.3 | libcrypto.so.3 | libnl-3.so.200 | libnl-genl-3.so.200 | libc.so.6 | libm.so.6) ;;
	*) die "wpa_supplicant needs $lib, which isn't checked against the rootfs" ;;
	esac
done

echo "binary:  $OUT/wpa_supplicant"
echo "size:    $(stat -c %s "$OUT/wpa_supplicant") bytes"
echo "needs:   $NEEDED"
echo "sha256:  $(sha256sum "$OUT/wpa_supplicant" | cut -d' ' -f1)"
