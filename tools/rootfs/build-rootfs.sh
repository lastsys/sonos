#!/usr/bin/env bash
# Put the unit's own programs on the base root file system from build-base.sh: boot and network
# scripts, snapclient, WPA3, logging, NTP and the front panel. Deterministic: the same base
# image and programs give a byte-identical image. Writes only to the output directory; installing the result is a
# flash write and a separate decision.
#
# Usage: tools/rootfs/build-rootfs.sh [output-dir]    (default: out/rootfs)
#        tools/rootfs/build-all.sh builds everything this needs, then runs it.
case "${1-}" in
-h|--help) sed -n '2,/^[^#]/s/^# \{0,1\}//p' "$0"; exit 0 ;;
-*) echo "$0: unknown option $1 (see --help)" >&2; exit 2 ;;
esac
set -euo pipefail
export LC_ALL=C   # the messages of diff are compared below

REPO="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${1:-$REPO/out/rootfs}"
RELEASE=m22
BASE="$REPO/out/rootfs-base/rootfs.squashfs"
SLOT=$((672 * 16384))   # the layout v3 rootfs slot, blocks 320-991 (manager core/upd.cpp)
EPOCH=1762387200        # fixed timestamp for every file, so builds are identical
# tools/snapcast/build-snapclient.sh; deterministic, so this pins the sources too.
SNAPCLIENT="$REPO/out/snapclient/snapclient"
SNAPCLIENT_SHA256=ce3ccc2daf6fc927cf57cbd703e24610908d4562db98d1d980c85e4d5c75f3a2
# tools/wifi/build-wpa_supplicant.sh: the base's wpa_supplicant 2.12 has no SAE (WPA3).
WPA_SUPPLICANT="$REPO/out/wpa_supplicant/wpa_supplicant"
WPA_SUPPLICANT_SHA256=10f3b50b7f6cbb7689042ba86c89a52f33a3fd0c81dd26bc249807c68d377aae
# tools/syslog/build-sysklogd.sh: RFC 5424 forwarding, which busybox syslogd lacks.
SYSLOGD="$REPO/out/sysklogd/syslogd"
SYSLOGD_SHA256=c8e27cc6c020bc0e683f4d651faa871eed9b72ba35a182c4780944c3ce7f5659
UDPSEND="$REPO/out/sysklogd/wembley-udpsend"
UDPSEND_SHA256=3ccf3941808d6022787367c9fcab44193a76709563aefb8f594fe6a7a18bd7bc
# tools/ntp/build-ntpd.sh: the base's busybox has no ntpd.
NTPD="$REPO/out/ntpd/ntpd"
NTPD_SHA256=1c70e60b43238f0f44499df6840dc2d7d2be48d3601a0e18386e0ea0b960558f
CC="$REPO/toolchains/powerpc-e300c3--glibc--stable-2024.02-1/bin/powerpc-buildroot-linux-gnu-gcc"
READELF="$REPO/toolchains/powerpc-e300c3--glibc--stable-2024.02-1/bin/powerpc-buildroot-linux-gnu-readelf"
# The Wi-Fi regulatory database, signed with a key the kernel has built in (wens), so
# WIFI_COUNTRY can open the channels a country allows (13 in Europe).
REGDB_URL=https://mirrors.edge.kernel.org/pub/software/network/wireless-regdb/wireless-regdb-2026.09.03.tar.xz
REGDB_TAR="$REPO/out/dl/wireless-regdb-2026.09.03.tar.xz"
REGDB_SHA256=b22e0901227b820cd1c280abe681a15b773a5103a5e10dc442e94ebb34cbf58d

die() { echo "ERROR: $*" >&2; exit 1; }

[ -f "$BASE" ] || die "no base image: run tools/rootfs/build-base.sh"
echo "$SNAPCLIENT_SHA256  $SNAPCLIENT" | sha256sum --check --quiet \
    || die "unexpected snapclient: run tools/snapcast/build-snapclient.sh"
echo "$WPA_SUPPLICANT_SHA256  $WPA_SUPPLICANT" | sha256sum --check --quiet \
    || die "unexpected wpa_supplicant: run tools/wifi/build-wpa_supplicant.sh"
echo "$SYSLOGD_SHA256  $SYSLOGD" | sha256sum --check --quiet \
    || die "unexpected syslogd: run tools/syslog/build-sysklogd.sh"
echo "$UDPSEND_SHA256  $UDPSEND" | sha256sum --check --quiet \
    || die "unexpected wembley-udpsend: run tools/syslog/build-sysklogd.sh"
echo "$NTPD_SHA256  $NTPD" | sha256sum --check --quiet \
    || die "unexpected ntpd: run tools/ntp/build-ntpd.sh"
[ -x "$READELF" ] || die "toolchain missing: run tools/kernel/build-kernel.sh once"
if [ ! -f "$REGDB_TAR" ]; then
    mkdir -p "$(dirname "$REGDB_TAR")"
    curl -fsSL -o "$REGDB_TAR.part" "$REGDB_URL" && mv "$REGDB_TAR.part" "$REGDB_TAR"
fi
echo "$REGDB_SHA256  $REGDB_TAR" | sha256sum --check --quiet || die "unexpected wireless-regdb"

WORK="$(mktemp -d)"
trap 'rm -rf -- "$WORK"' EXIT
unsquashfs -q -no-xattrs -d "$WORK/base" "$BASE" >/dev/null
cp -a "$WORK/base" "$WORK/new"
chmod 0755 "$WORK/new/bin/busybox"

# The inittab the kernel's safe initramfs also uses.
install -m 0644 "$REPO/tools/ramboot/safe-inittab" "$WORK/new/etc/inittab"
# /data stays out of a plain `mount -a`.
install -m 0644 "$REPO/tools/rootfs/fstab" "$WORK/new/etc/fstab"
# Boot-time /data mount, config and SSH. Keys live on /data, as /root is read-only.
install -m 0755 "$REPO/tools/rootfs/wembley-boot" "$WORK/new/sbin/wembley-boot"
# The config keys and their checks, shared by the boot and wembley-config, which edits the
# file for the maintenance tool.
install -d -m 0755 "$WORK/new/lib/wembley"
install -m 0644 "$REPO/tools/rootfs/wembley-conf.sh" "$WORK/new/lib/wembley/conf.sh"
install -m 0755 "$REPO/tools/rootfs/wembley-config" "$WORK/new/sbin/wembley-config"
# The unit's own root password, kept on /data.
install -m 0755 "$REPO/tools/rootfs/wembley-passwd" "$WORK/new/sbin/wembley-passwd"
ln -s /data/ssh "$WORK/new/root/.ssh"
# Both RJ45s as a bridge, or eth1 alone on a kernel without bridge support.
install -m 0755 "$REPO/tools/rootfs/S40network" "$WORK/new/etc/init.d/S40network"
# The unit's MAC from its factory identity, for S40network and Wi-Fi.
install -m 0755 "$REPO/tools/rootfs/wembley-mac" "$WORK/new/sbin/wembley-mac"
# The Snapcast client and its supervisor (started by wembley-boot when configured).
install -m 0755 "$SNAPCLIENT" "$WORK/new/usr/bin/snapclient"
install -m 0755 "$REPO/tools/rootfs/wembley-snapclient" "$WORK/new/sbin/wembley-snapclient"
# Restarts Wi-Fi, then the unit, when a Wi-Fi unit loses the network.
install -m 0755 "$REPO/tools/rootfs/wembley-netcheck" "$WORK/new/sbin/wembley-netcheck"
# The front panel: buttons and the green LED.
(cd "$REPO/tools/audio" && "$CC" -std=gnu11 -O2 -Wall -Wextra -s -o "$WORK/new/usr/bin/frontpanel-alsa" frontpanel-alsa.c)
chmod 0755 "$WORK/new/usr/bin/frontpanel-alsa"
install -m 0755 "$REPO/tools/rootfs/wembley-frontpanel" "$WORK/new/sbin/wembley-frontpanel"
# WPA3-capable wpa_supplicant.
install -m 0755 "$WPA_SUPPLICANT" "$WORK/new/usr/sbin/wpa_supplicant"
# DHCP beside the static addresses, and the regulatory database for Wi-Fi.
install -m 0755 "$REPO/tools/rootfs/udhcpc.script" "$WORK/new/usr/share/udhcpc/wembley.script"
tar -xJf "$REGDB_TAR" -C "$WORK" wireless-regdb-2026.09.03/regulatory.db \
    wireless-regdb-2026.09.03/regulatory.db.p7s
# Logging: sysklogd's syslogd in place of busybox's link, a status line every few minutes,
# and the clock. The release name, for the heartbeat and the log server.
rm -f "$WORK/new/sbin/syslogd"
install -m 0755 "$SYSLOGD" "$WORK/new/sbin/syslogd"
install -m 0755 "$NTPD" "$WORK/new/usr/sbin/ntpd"
install -m 0755 "$REPO/tools/rootfs/wembley-heartbeat" "$WORK/new/sbin/wembley-heartbeat"
install -m 0755 "$REPO/tools/rootfs/wembley-logreplay" "$WORK/new/sbin/wembley-logreplay"
install -m 0755 "$UDPSEND" "$WORK/new/usr/bin/wembley-udpsend"
echo "$RELEASE" >"$WORK/new/etc/wembley-release"
chmod 0644 "$WORK/new/etc/wembley-release"
install -d -m 0755 "$WORK/new/lib/firmware"
install -m 0644 "$WORK/wireless-regdb-2026.09.03/regulatory.db" \
    "$WORK/wireless-regdb-2026.09.03/regulatory.db.p7s" "$WORK/new/lib/firmware/"

mkdir -p "$OUT"
IMAGE="$OUT/rootfs.squashfs"
mksquashfs "$WORK/new" "$IMAGE" -noappend -quiet -comp xz -b 131072 \
    -all-root -no-xattrs -all-time "$EPOCH" -mkfs-time "$EPOCH" >/dev/null

# --- verify the image itself, not the tree it was built from ---
unsquashfs -q -no-xattrs -d "$WORK/check" "$IMAGE" >/dev/null

# Exactly the intended differences from the base, and nothing else.
CHANGED="etc/fstab etc/inittab"
ADDED="etc/init.d/S40network etc/wembley-release lib/firmware lib/wembley root/.ssh
	sbin/wembley-boot sbin/wembley-config sbin/wembley-frontpanel sbin/wembley-heartbeat
	sbin/wembley-logreplay sbin/wembley-mac sbin/wembley-netcheck sbin/wembley-passwd
	sbin/wembley-snapclient
	usr/bin/frontpanel-alsa usr/bin/snapclient usr/bin/wembley-udpsend usr/sbin/ntpd
	usr/sbin/wpa_supplicant usr/share/udhcpc/wembley.script"
EXPECTED="$( (
    for p in $CHANGED; do echo "Files $WORK/base/$p and $WORK/check/$p differ"; done
    for p in $ADDED; do echo "Only in $WORK/check/$(dirname "$p"): $(basename "$p")"; done
    echo "File $WORK/base/sbin/syslogd is a symbolic link while file $WORK/check/sbin/syslogd is a regular file"
) | LC_ALL=C sort)"
ACTUAL="$(diff -rq --no-dereference "$WORK/base" "$WORK/check" | LC_ALL=C sort || true)"
[ "$ACTUAL" = "$EXPECTED" ] || die "image differs from base unexpectedly:
$(diff <(echo "$EXPECTED") <(echo "$ACTUAL"))"

# Same file modes, apart from the changed and added files. Unpacking as a normal user drops
# busybox's setuid bit, which a unit with only a root user doesn't need. Everything is root's.
listing() {
    # The path, also for a link ("path -> target"); where links point is checked by the diff.
    unsquashfs -lls "$1" | awk 'NR > 3 { n = NF; if ($(NF - 1) == "->") n = NF - 2; print $1, $n }' \
        | grep -vE "/($(echo $CHANGED $ADDED sbin/syslogd | sed 's/\./\\./g; s/ /|/g'))(/|\$)" || true
}
BASE_MODES="$(listing "$BASE" | sed 's|^-rws\(.*/bin/busybox\)$|-rwx\1|')"
[ "$BASE_MODES" = "$(listing "$IMAGE")" ] || die "file modes changed:
$(diff <(echo "$BASE_MODES") <(listing "$IMAGE"))"
[ -z "$(unsquashfs -lls "$IMAGE" | awk 'NR > 3 && $2 != "root/root"')" ] || die "a file isn't owned by root"

# Every command the unit's scripts and tools were tested with.
for p in bin/sh bin/mount bin/hostname bin/ln bin/mkdir sbin/ip sbin/getty sbin/udhcpc sbin/watchdog \
        usr/bin/mkpasswd bin/stty bin/umount usr/bin/amixer usr/bin/aplay usr/bin/dropbearkey usr/sbin/dropbear usr/sbin/iw; do
    [ -e "$WORK/check/$p" ] || [ -L "$WORK/check/$p" ] || die "the base lacks /$p"
done
[ -d "$WORK/check/data" ] || die "no /data mount point"
[ "$(readlink "$WORK/check/etc/dropbear")" = /data/etc/dropbear ] || die "/etc/dropbear is not on /data"

if grep -vE '^[[:space:]]*(#|$)' "$WORK/check/etc/inittab" \
        | grep -E 'jffs2-prep|mount -a|remount|rcS'; then
    die "inittab still has an unsafe line"
fi
grep -qE '^/dev/mtdblock3[[:space:]].*noauto' "$WORK/check/etc/fstab" \
    || die "/data is not noauto in fstab"

# Every ELF file in the image finds each library it needs inside the image.
missing=""
while IFS= read -r -d '' f; do
    head -c 4 "$f" | grep -q 'ELF' || continue
    for lib in $("$READELF" -d "$f" 2>/dev/null | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p'); do
        [ -e "$WORK/check/lib/$lib" ] || [ -e "$WORK/check/usr/lib/$lib" ] \
            || missing="$missing ${f#"$WORK/check"}:$lib"
    done
done < <(find "$WORK/check" -type f -print0)
[ -z "$missing" ] || die "libraries missing from the image:$missing"

SIZE="$(stat -c %s "$IMAGE")"
[ "$SIZE" -le "$SLOT" ] || die "$SIZE bytes does not fit the $SLOT-byte rootfs partition"

echo "image:  $IMAGE"
echo "size:   $SIZE / $SLOT bytes ($((SLOT - SIZE)) spare)"
echo "sha256: $(sha256sum "$IMAGE" | cut -d' ' -f1)"
