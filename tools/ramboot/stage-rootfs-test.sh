#!/bin/sh
# Stage a newer rootfs's boot programs for a RAM-test kernel. build-kernel.sh run with
# WEMBLEY_RAMBOOT_TEST=OUTDIR embeds them, and the unit runs them over its NAND rootfs.
# Nothing is flashed: the next boot of the NAND kernel runs the NAND programs again.
#
# Usage: tools/ramboot/stage-rootfs-test.sh ROOTFS.squashfs OUTDIR
case "${1-}" in
-h|--help) sed -n '2,/^[^#]/s/^# \{0,1\}//p' "$0"; exit 0 ;;
-*) echo "$0: unknown option $1 (see --help)" >&2; exit 2 ;;
esac
set -eu
[ "$#" -eq 2 ] || { echo "usage: $0 ROOTFS.squashfs OUTDIR" >&2; exit 2; }
image=$1
out=$2
files="sbin/wembley-boot sbin/wembley-netcheck sbin/wembley-snapclient sbin/wembley-heartbeat
sbin/wembley-logreplay sbin/syslogd usr/sbin/ntpd usr/bin/wembley-udpsend"
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
# shellcheck disable=SC2086
unsquashfs -q -n -d "$work/root" "$image" $files etc/wembley-release >/dev/null
rm -rf -- "$out"
mkdir -p "$out"
for f in $files; do
	if [ ! -f "$work/root/$f" ] || [ -L "$work/root/$f" ]; then
		echo "$0: $f missing or a link in $image" >&2
		exit 1
	fi
	cp "$work/root/$f" "$out/"
done
echo "$(cat "$work/root/etc/wembley-release")-ramtest" >"$out/wembley-release"
echo "staged $(ls "$out" | wc -l) files in $out ($(cat "$out/wembley-release"))"
