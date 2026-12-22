#!/usr/bin/env bash
# Cross-build sysklogd's syslogd for the unit, from pinned sources.
#
# Busybox syslogd forwards only the old BSD format; sysklogd 2.x forwards RFC 5424 over UDP,
# reads the kernel log from /dev/kmsg, rotates its own files, and retries a log server's name
# until it resolves. Built with short retry delays (10 s for DNS and after a failed send), so a
# unit that boots before its network is up loses little. Its logger is left out: busybox has
# one. Links only against the C library.
#
# Also builds wembley-udpsend (udpsend.c here), which wembley-logreplay sends the early boot
# log with: neither logger can send a message with its original timestamp.
#
# Usage: tools/syslog/build-sysklogd.sh [output-dir]    (default: out/sysklogd)
# Sources are fetched once into out/dl/ and checked against the hash below.
case "${1-}" in
-h|--help) sed -n '2,/^[^#]/s/^# \{0,1\}//p' "$0"; exit 0 ;;
-*) echo "$0: unknown option $1 (see --help)" >&2; exit 2 ;;
esac
set -euo pipefail

REPO="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${1:-$REPO/out/sysklogd}"
DL="$REPO/out/dl"
TC="$REPO/toolchains/powerpc-e300c3--glibc--stable-2024.02-1"
CROSS="$TC/bin/powerpc-buildroot-linux-gnu-"

SK_URL=https://github.com/troglobit/sysklogd/releases/download/v2.8.0/sysklogd-2.8.0.tar.gz
SK_TAR=sysklogd-2.8.0.tar.gz
SK_SHA256=67f49c6b2e9d75ce15202db815112719f4af0db8901032f0c3a0cec1b9f65551

die() { echo "ERROR: $*" >&2; exit 1; }

[ -x "${CROSS}gcc" ] || die "toolchain missing: run tools/kernel/build-kernel.sh once to extract it"
mkdir -p "$DL"
if [ ! -f "$DL/$SK_TAR" ]; then
	curl -fsSL -o "$DL/$SK_TAR.part" "$SK_URL" && mv "$DL/$SK_TAR.part" "$DL/$SK_TAR"
fi
echo "$SK_SHA256  $DL/$SK_TAR" | sha256sum --check --quiet || die "$SK_TAR: unexpected checksum"

WORK="$(mktemp -d)"
trap 'rm -rf -- "$WORK"' EXIT
tar -xzf "$DL/$SK_TAR" -C "$WORK"
SRC="$WORK/sysklogd-2.8.0"

# A fixed date for anything that embeds one, so builds are repeatable.
export SOURCE_DATE_EPOCH=1762387200
(cd "$SRC" &&
	./configure -q --host=powerpc-buildroot-linux-gnu CC="${CROSS}gcc" \
		CFLAGS="-Os -ffile-prefix-map=$WORK=/build" \
		--prefix=/usr --sysconfdir=/etc --localstatedir=/var --runstatedir=/run \
		--without-logger --disable-shared --enable-static \
		--with-dns-delay=10 --with-suspend-time=10 \
		>"$WORK/configure.log" 2>&1) || { tail -30 "$WORK/configure.log"; die "configure failed"; }
make -s -C "$SRC" >"$WORK/build.log" 2>&1 || { tail -30 "$WORK/build.log"; die "build failed"; }

mkdir -p "$OUT"
"${CROSS}strip" -o "$OUT/syslogd" "$SRC/src/syslogd"

# It must be a big-endian PowerPC binary that needs nothing beyond the C library.
"${CROSS}readelf" -h "$OUT/syslogd" | grep -q 'PowerPC' || die "not a PowerPC binary"
NEEDED="$("${CROSS}readelf" -d "$OUT/syslogd" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | sort | tr '\n' ' ')"
for lib in $NEEDED; do
	case "$lib" in
	libc.so.6) ;;
	*) die "syslogd needs $lib, which isn't checked against the rootfs" ;;
	esac
done

"${CROSS}gcc" -Os -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror \
	-o "$WORK/wembley-udpsend" "$REPO/tools/syslog/udpsend.c"
"${CROSS}strip" -o "$OUT/wembley-udpsend" "$WORK/wembley-udpsend"
for lib in $("${CROSS}readelf" -d "$OUT/wembley-udpsend" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p'); do
	[ "$lib" = libc.so.6 ] || die "wembley-udpsend needs $lib"
done

echo "udpsend: $OUT/wembley-udpsend, $(stat -c %s "$OUT/wembley-udpsend") bytes, sha256 $(sha256sum "$OUT/wembley-udpsend" | cut -d' ' -f1)"
echo "binary:  $OUT/syslogd"
echo "size:    $(stat -c %s "$OUT/syslogd") bytes"
echo "needs:   $NEEDED"
echo "sha256:  $(sha256sum "$OUT/syslogd" | cut -d' ' -f1)"
