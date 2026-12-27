#!/usr/bin/env bash
# Bench TFTP/DHCP server for the Wembley.
#
# Self-contained: brings the bench NIC up, stages a fresh TFTP root, runs
# dnsmasq, and tears the network and the root down on exit (Ctrl-C).
#
# A mode is required, and flashing is never the default:
#   sudo tools/bench/serve-tftp.sh --ram-only <RAM-image> [-i <iface>]
#     Serves only the image, as cuimage-test.bin. The image must embed the safe
#     initramfs (tools/manager/cli/check_image.cpp). No updates or certs.
#     At the U-Boot prompt: tftpboot 400000 cuimage-test.bin; go 400000
#   sudo tools/bench/serve-tftp.sh --flash [-i <iface>] [device-mac]
#     Serves out/wembley-single.upd, which the stock loader WRITES TO NAND on
#     a power cycle. Its kernel must embed the safe initramfs. device-mac
#     (e.g. 000e58abcdef) also stages <mac>.cert.
#   sudo tools/bench/serve-tftp.sh --unlock-stock <RAM-image> [-i <iface>]
#     Stock U-Boot only: run _recoverme first. A three-packet TFTP exchange enables
#     the locked console commands and the recovery cert bypass in RAM, with no
#     NOR/NAND write. Then the normal RAM-only server starts:
#     tftpboot 400000 cuimage-test.bin; go 400000.
#
#     -i <iface>   the Ethernet port the unit is on. Only a USB adapter with the asix driver
#                  is found without it. A port with a default route is refused: the script
#                  runs a DHCP server, which doesn't belong on a home network.
#     --dry-run    say what would happen; stages nothing, starts no server
#
# GOTCHAS this script exists to prevent:
#  - dnsmasq silently skips link-local (169.254.*) addresses unless
#    --listen-address is given -> TFTP binds loopback only -> the loader's
#    'T T T T' timeouts. The address must
#    EXIST before dnsmasq starts — hence the bring-up here.
#  - the recovery fetch name is the LITERAL sonos-1-16-3-0.9.upd (the env
#    bootfile=sonos-0.9.upd is a decoy) — both names get staged.
#  - DHCP is served on the same link so the stock /etc/Configure doesn't
#    stall the boot for a minute+ waiting for a lease.
#  - the bench link must NEVER take a default route (it would kill the
#    PC's internet); this script never adds one.
#  - firewalld silently drops incoming UDP 69/67 on non-trusted zones:
#    the loader's TFTP RRQs arrive at the interface but dnsmasq never
#    answers. The script moves the bench NIC
#    to the 'trusted' zone while it runs, and back when it stops.
set -u
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
BENCHADDR=169.254.2.2
BENCHCIDR=16
IFACE="" ; MAC="" ; DRY=0 ; NOTCPDUMP=0 ; MODE="" ; RAM_IMAGE="" ; TFTPDIR=""

usage() { sed -n '2,20p' "$0" ; }

set_mode() {
    if [ -n "$MODE" ]; then
        echo "ERROR: choose one of --ram-only, --unlock-stock and --flash" >&2 ; exit 2
    fi
    MODE="$1"
}

while [ $# -gt 0 ]; do
    case "$1" in
        -i)
            [ "$#" -ge 2 ] || { echo "-i requires an interface" >&2; exit 2; }
            IFACE="$2" ; shift 2 ;;
        --dry-run) DRY=1 ; shift ;;
        --no-tcpdump) NOTCPDUMP=1 ; shift ;;
        --ram-only)
            [ "$#" -ge 2 ] || { echo "--ram-only requires an image path" >&2; exit 2; }
            set_mode ram ; RAM_IMAGE="$2" ; shift 2 ;;
        --unlock-stock)
            [ "$#" -ge 2 ] || { echo "--unlock-stock requires an image path" >&2; exit 2; }
            set_mode unlock ; RAM_IMAGE="$2" ; shift 2 ;;
        --flash) set_mode flash ; shift ;;
        -h|--help) usage ; exit 0 ;;
        -*) echo "unknown option: $1" >&2 ; exit 2 ;;
        *)
            # A mistyped image path must not be taken for a MAC.
            if ! [[ "$1" =~ ^[0-9a-f]{12}$ ]]; then
                echo "ERROR: '$1' is not a 12-digit lowercase hex MAC" >&2 ; exit 2
            fi
            MAC="$1" ; shift ;;
    esac
done

if [ -z "$MODE" ]; then
    echo "ERROR: a mode is required; flashing is never the default" >&2
    usage >&2
    exit 2
fi

# The safe-initramfs check, built fresh for this run (we run as root: nothing is left in out/).
check_image() {
    local dir rc
    dir=$(mktemp -d)
    if sh "$REPO/tools/ramboot/build-check.sh" "$dir/check-safe-image"; then
        "$dir/check-safe-image" "$1"
        rc=$?
    else
        echo "ERROR: could not build the safe-initramfs check (needs c++ and zlib)" >&2
        rc=1
    fi
    rm -rf -- "$dir"
    return "$rc"
}

if [ "$MODE" = ram ] || [ "$MODE" = unlock ]; then
    [ -z "$MAC" ] || { echo "ERROR: no certificate/MAC in RAM-only mode" >&2; exit 2; }
    [ -f "$RAM_IMAGE" ] && [ -r "$RAM_IMAGE" ] || {
        echo "ERROR: RAM image not readable: $RAM_IMAGE" >&2; exit 1;
    }
    check_image "$RAM_IMAGE" || {
        echo "ERROR: refusing to serve an image without the safe initramfs" >&2; exit 1;
    }
else
    # No fallback to older images: those carry layouts that overlap /data.
    UPD="$REPO/out/wembley-single.upd"
    [ -f "$UPD" ] || { echo "ERROR: $UPD missing; build it first" >&2; exit 1; }
    check_image "$UPD" || {
        echo "ERROR: refusing to flash a kernel without the safe initramfs" >&2; exit 1;
    }
    echo "FLASH MODE: the stock loader will write $UPD to NAND on a power cycle"
fi

run() { if [ "$DRY" = 1 ]; then echo "  [dry-run] $*"; else "$@"; fi; }

# --- 0. root (the ip/dnsmasq/teardown all need it) --------------------
if [ "$DRY" = 0 ] && [ "$(id -u)" != 0 ]; then
    echo "ERROR: run as root (sudo $0 ...)" >&2 ; exit 1
fi

if [ -z "$IFACE" ]; then
    for d in /sys/class/net/*; do
        [ -e "$d/device/driver" ] || continue
        drv="$(basename "$(readlink -f "$d/device/driver")")"
        if [ "$drv" = "asix" ]; then IFACE="$(basename "$d")" ; break ; fi
    done
    [ -n "$IFACE" ] || {
        echo "ERROR: say which Ethernet port the unit is on: -i <iface> (ip -br link lists them)" >&2
        exit 2
    }
fi
[ -e "/sys/class/net/$IFACE" ] || { echo "ERROR: no interface $IFACE" >&2 ; exit 1 ; }
if [ -n "$(ip route show default dev "$IFACE" 2>/dev/null; ip -6 route show default dev "$IFACE" 2>/dev/null)" ]; then
    echo "ERROR: $IFACE has a default route, so it is a normal network connection. This script runs a" >&2
    echo "       DHCP server: use a port with only the unit on it." >&2
    exit 1
fi
echo "bench NIC: $IFACE (carrier $(cat /sys/class/net/$IFACE/carrier 2>/dev/null || echo '?'), speed $(cat /sys/class/net/$IFACE/speed 2>/dev/null || echo '?'))"

# --- 1. teardown on exit -----------------------------------------------
DNSPID="" ; TCPPID="" ; NETLOG="" ; WE_ADDED=0 ; ZONE_MOVED=0 ; CUR_ZONE="" ; WORKDIR=""
cleanup() {
    if [ -n "$TCPPID" ]; then kill "$TCPPID" 2>/dev/null ; wait "$TCPPID" 2>/dev/null ; fi
    if [ -n "$DNSPID" ]; then kill "$DNSPID" 2>/dev/null ; wait "$DNSPID" 2>/dev/null ; fi
    # The root only ever holds what this run staged. Removing it means an
    # update image can't stay reachable after the session.
    if [ "$ZONE_MOVED" = 1 ]; then
        if [ -n "$CUR_ZONE" ]; then
            firewall-cmd --zone="$CUR_ZONE" --change-interface="$IFACE" >/dev/null 2>&1
        else
            firewall-cmd --zone=trusted --remove-interface="$IFACE" >/dev/null 2>&1
        fi && echo "firewalld: $IFACE back in '${CUR_ZONE:-no zone}'" ||
            echo "WARNING: firewalld: $IFACE is still in 'trusted'; 'sudo firewall-cmd --reload' undoes it" >&2
    fi
    if [ "$WE_ADDED" = 1 ]; then
        ip addr del "$BENCHADDR/$BENCHCIDR" dev "$IFACE" 2>/dev/null
        echo "torn down: $BENCHADDR removed from $IFACE (internet untouched)"
    fi
    if [ -n "$NETLOG" ] && [ -f "$NETLOG" ]; then
        sleep 0.3
        echo "--- net session summary (last 20 packets):"
        tail -20 "$NETLOG"
    fi
    if [ -n "$WORKDIR" ]; then
        rm -rf -- "$WORKDIR"
        echo "removed the TFTP root"
    fi
}
if [ "$DRY" = 0 ]; then
    trap cleanup EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM
fi

# --- 2. bring the address up (remember whether WE added it) -----------
if ip -4 addr show dev "$IFACE" 2>/dev/null | grep -q "$BENCHADDR"; then
    echo "address $BENCHADDR already on $IFACE (leaving it on teardown)"
else
    echo "adding $BENCHADDR/$BENCHCIDR to $IFACE"
    [ "$DRY" = 1 ] || WE_ADDED=1   # before, so a stop in between is cleaned up too
    run ip addr add "$BENCHADDR/$BENCHCIDR" dev "$IFACE"
fi
run ip link set "$IFACE" up

# --- 2b. firewall: the bench link must be unfiltered -----------------
# firewalld silently drops incoming UDP on 69/67: the loader's requests reach the
# interface and tcpdump shows them, but dnsmasq never answers.
# Fix: move the bench NIC to the trusted zone (no filtering). This is
# the correct zone for a dedicated bench link to a single device.
if command -v firewall-cmd >/dev/null 2>&1 && systemctl is-active firewalld >/dev/null 2>&1; then
    CUR_ZONE=$(firewall-cmd --get-zone-of-interface "$IFACE" 2>/dev/null) || CUR_ZONE=""
    if [ "$CUR_ZONE" != "trusted" ]; then
        echo "firewalld: moving $IFACE from '${CUR_ZONE:-no zone}' to 'trusted' until this script stops"
        if [ "$DRY" = 1 ]; then
            run firewall-cmd --zone=trusted --change-interface="$IFACE"
        else
            ZONE_MOVED=1
            firewall-cmd --zone=trusted --change-interface="$IFACE" >/dev/null || ZONE_MOVED=0
        fi
    else
        echo "firewalld: $IFACE already in 'trusted' zone"
    fi
elif [ "$DRY" = 0 ]; then
    echo "firewalld: not active (no firewall fix needed)"
fi

# --- 3. stage a fresh TFTP root ----------------------------------------
if compgen -G "/srv/tftp/*.upd" >/dev/null; then
    echo "WARNING: /srv/tftp holds .upd files. This script doesn't serve that"
    echo "         directory, but they would flash a unit if anything else does."
fi

stage() {
    install -m 0644 "$1" "$TFTPDIR/$2" || exit 1
    echo "staged: $TFTPDIR/$2  ($(sha256sum < "$TFTPDIR/$2" | cut -c1-16)…)"
}

if [ "$DRY" = 1 ]; then
    if [ "$MODE" = ram ] || [ "$MODE" = unlock ]; then
        echo "  [dry-run] would serve $RAM_IMAGE as cuimage-test.bin"
        [ "$MODE" != unlock ] || echo "  [dry-run] would first unlock the stock dispatcher in RAM"
    else
        echo "  [dry-run] would serve $UPD as sonos-1-16-3-0.9.upd and sonos-0.9.upd"
        if [ -n "$MAC" ]; then echo "  [dry-run] would stage $MAC.cert"; fi
    fi
    echo "dry run complete; nothing staged, no server started"
    exit 0
fi

# Everything this run writes is in one new directory. dnsmasq drops root, so it must be able to
# reach the TFTP root and to write its leases.
WORKDIR=$(mktemp -d "${TMPDIR:-/tmp}/wembley-tftp.XXXXXXXX") || {
    WORKDIR="" ; echo "ERROR: cannot create a TFTP root" >&2 ; exit 1;
}
chmod 755 "$WORKDIR"
TFTPDIR="$WORKDIR/root"
mkdir -m 755 "$TFTPDIR" || exit 1
echo "TFTP root: $TFTPDIR"

if [ "$MODE" = ram ] || [ "$MODE" = unlock ]; then
    stage "$RAM_IMAGE" cuimage-test.bin
else
    stage "$UPD" sonos-1-16-3-0.9.upd
    stage "$UPD" sonos-0.9.upd
    # a dummy cert for the requested MAC (content irrelevant, size = 964 B)
    if [ -n "$MAC" ]; then
        head -c 964 /dev/zero | tr '\0' A > "$TFTPDIR/$MAC.cert"
        chmod 644 "$TFTPDIR/$MAC.cert"
        echo "staged: $TFTPDIR/$MAC.cert (964 B dummy)"
    fi
fi
ls -la "$TFTPDIR" | tail -n +2

# --- 4. live packet log (tcpdump; --no-tcpdump disables) ---------------
if [ "$NOTCPDUMP" = 0 ]; then
    NETLOG="$WORKDIR/net.log"
    tcpdump -i "$IFACE" -l -n -e 'arp or port 67 or port 68 or port 69' \
        > "$NETLOG" 2>/dev/null &
    TCPPID=$!
    echo "net debug log: $NETLOG"
    echo "  tail -f $NETLOG    (in another terminal — ARP/DHCP/TFTP as they happen)"
fi

# --- 5. dnsmasq (foreground child; the trap stops it on Ctrl-C) --------
echo
echo "dnsmasq starting (TFTP + DHCP on $IFACE) — Ctrl-C tears everything down"
if [ "$MODE" = ram ] || [ "$MODE" = unlock ]; then
    echo "RAM-only: serving cuimage-test.bin; no update files or certificates"
else
    echo "WARNING: update images are being served; a power cycle will flash the unit"
    echo "watch for: RRQ <mac>.cert / RRQ sonos-1-16-3-0.9.upd"
fi
if [ "$MODE" = unlock ]; then
    echo
    echo "STOCK UNLOCK: at the U-Boot prompt, run _recoverme (version must be 1-16-3-0.9)"
    c++ -std=c++17 -O2 -Wall -Wextra -pedantic \
        "$REPO/tools/bench/uboot-ram-unlock.cpp" -o "$WORKDIR/uboot-ram-unlock" || exit 1
    "$WORKDIR/uboot-ram-unlock" || exit 1
    echo
    echo "Unlock exchange finished. If _recoverme reported bad cert size, now run:"
    echo "  tftpboot 400000 cuimage-test.bin; go 400000"
    echo "If it did not, stop and retry the unlock instead of booting or flashing."
    echo "Starting the normal RAM-only TFTP server; do not reset before 'go'."
    echo "For a permanent install instead: stop with Ctrl-C, use --flash <mac>, and"
    echo "run _recoverme without resetting; the cert bypass should now be enabled in RAM."
fi
# --conf-file=/dev/null: a tftp-root line in /etc/dnsmasq.conf must not apply.
dnsmasq --conf-file=/dev/null --no-daemon --port=0 --enable-tftp --tftp-root="$TFTPDIR" \
    --log-dhcp --log-queries --bind-interfaces --listen-address="$BENCHADDR" \
    --dhcp-range=169.254.1.10,169.254.1.50,255.255.0.0,12h \
    --dhcp-option=3 --dhcp-option=6 \
    --dhcp-leasefile="$WORKDIR/dhcp.leases" &
DNSPID=$!
wait "$DNSPID"
