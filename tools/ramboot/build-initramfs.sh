#!/bin/sh
# Build safe-init and the gen_init_cpio list for CONFIG_INITRAMFS_SOURCE.
# Never stages boot files or creates an update. build-kernel.sh calls this.
#
# WEMBLEY_RAMBOOT_TEST=DIR, for bench kernels only (DIR from tools/ramboot/stage-rootfs-test.sh):
# run a newer rootfs's boot programs over the NAND rootfs, from RAM, without a flash. safe-init
# then mounts the initramfs's copy of DIR read-only on /mnt, and the inittab starts
# /mnt/wembley-boot with its programs pointed there.
#
# Usage: tools/ramboot/build-initramfs.sh OUTPUT-DIRECTORY
case "${1-}" in
-h|--help) sed -n '2,/^[^#]/s/^# \{0,1\}//p' "$0"; exit 0 ;;
-*) echo "$0: unknown option $1 (see --help)" >&2; exit 2 ;;
esac
set -eu
if [ "$#" -ne 1 ]; then
	echo "usage: $0 OUTPUT-DIRECTORY" >&2
	exit 2
fi
repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
out=$1
mkdir -p "$out"
out=$(CDPATH= cd -- "$out" && pwd)
cc=${CROSS_COMPILE:-"$repo/toolchains/powerpc-e300c3--glibc--stable-2024.02-1/bin/powerpc-buildroot-linux-gnu-"}gcc

TEST_FILES="ntpd syslogd wembley-boot wembley-heartbeat wembley-logreplay wembley-netcheck wembley-release wembley-snapclient wembley-udpsend"
test_dir=${WEMBLEY_RAMBOOT_TEST:-}
inittab=$repo/tools/ramboot/safe-inittab
cflags=
if [ -n "$test_dir" ]; then
	test_dir=$(CDPATH= cd -- "$test_dir" && pwd)
	if [ "$(ls -A "$test_dir" | sort | tr '\n' ' ')" != "$TEST_FILES " ]; then
		echo "$0: $test_dir must hold exactly: $TEST_FILES" >&2
		exit 1
	fi
	cflags=-DWEMBLEY_RAMBOOT_TEST
	inittab=$out/safe-inittab
	env="WEMBLEY_NETCHECK=/mnt/wembley-netcheck WEMBLEY_SNAPCLIENT_RUNNER=/mnt/wembley-snapclient"
	env="$env WEMBLEY_HEARTBEAT=/mnt/wembley-heartbeat WEMBLEY_SYSLOGD=/mnt/syslogd"
	env="$env WEMBLEY_NTPD=/mnt/ntpd WEMBLEY_RELEASE=/mnt/wembley-release"
	env="$env WEMBLEY_LOGREPLAY=/mnt/wembley-logreplay WEMBLEY_UDPSEND=/mnt/wembley-udpsend"
	sed "s|if \[ -x /sbin/wembley-boot \]; then exec /sbin/wembley-boot; fi;|export $env; if [ -x /mnt/wembley-boot ]; then exec /mnt/wembley-boot; fi;|" \
		"$repo/tools/ramboot/safe-inittab" >"$inittab"
	if [ "$(diff "$repo/tools/ramboot/safe-inittab" "$inittab" | grep -c '^>')" != 1 ]; then
		echo "$0: could not point the inittab at /mnt" >&2
		exit 1
	fi
	echo "RAM test: boot programs from $test_dir ($(cat "$test_dir/wembley-release"))"
fi

"$cc" -static -Os -Wall -Wextra $cflags -o "$out/safe-init" "$repo/tools/ramboot/safe-init.c"
cat > "$out/initramfs.list" <<EOF
dir /dev 0755 0 0
nod /dev/console 0600 0 0 c 5 1
dir /newroot 0755 0 0
file /init $out/safe-init 0755 0 0
file /safe-inittab $inittab 0644 0 0
EOF
if [ -n "$test_dir" ]; then
	echo "dir /test 0755 0 0" >>"$out/initramfs.list"
	for f in $TEST_FILES; do
		mode=0755
		[ "$f" = wembley-release ] && mode=0644
		echo "file /test/$f $test_dir/$f $mode 0 0" >>"$out/initramfs.list"
	done
fi
echo "Built $out/initramfs.list"
