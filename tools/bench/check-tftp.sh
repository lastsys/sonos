#!/usr/bin/env bash
# TFTP reachability check for the Wembley bench — run this WHILE the
# loader is retrying _recoverme (or right before re-running it).
#
# Checks, in order:
#   1. the bench NIC has 169.254.2.2/16
#   2. a TFTP listener exists (dnsmasq/atftpd/in.tftpd)
#   3. the firewall allows UDP 69
#   4. packets actually arrive from the unit (20 s tcpdump watch)
#
# Usage: sudo tools/bench/check-tftp.sh [-i <iface>]    (the port the unit is on)
IFACE=""
case "${1-}" in
-i) IFACE="${2-}"; [ -n "$IFACE" ] || { echo "-i requires an interface" >&2; exit 2; } ;;
-h|--help) sed -n '2,/^[^#]/s/^# \{0,1\}//p' "$0"; exit 0 ;;
-*) echo "$0: unknown option $1 (see --help)" >&2; exit 2 ;;
esac
set -uo pipefail
[ "$(id -u)" = 0 ] || { echo "run as root (sudo $0): it watches packets" >&2; exit 1; }

EXPECT_IP=169.254.2.2

echo "== 1. our addresses:"
ip -4 addr show | grep -E "inet " | grep -v 127.0.0.1 || echo "  !! NO IPv4 addresses up"

if ! ip -4 addr show | grep -q "$EXPECT_IP"; then
    echo "  !! $EXPECT_IP NOT assigned — sudo ip addr add $EXPECT_IP/16 dev <nic>"
fi

echo "== 2. TFTP listener (UDP 69) — must be bound to 169.254.2.2, NOT loopback:"
if ss -ulnp 2>/dev/null | grep -qE ':69\b'; then
    ss -ulnp | grep -E ':69\b'
    if ss -ulnp 2>/dev/null | grep -E ':69\b' | grep -q "127.0.0.1"; then
        echo "  !! LISTENER BOUND TO LOOPBACK ONLY (dnsmasq skips link-local"
        echo "     interfaces by default!) — restart with --listen-address:"
        echo "     stop that server, then:"
        echo "     sudo tools/bench/serve-tftp.sh --ram-only <image>"
    else
        echo "  listener bind looks right"
    fi
else
    echo "  !! NOTHING is listening on UDP 69 — start the server:"
    echo "     sudo tools/bench/serve-tftp.sh --ram-only <image>"
fi

echo "== 3. firewall (firewalld blocks UDP 69 by default):"
if systemctl is-active firewalld >/dev/null 2>&1; then
    [ -n "$IFACE" ] || IFACE=$(ip -o -4 addr show | awk -v a="$EXPECT_IP/" 'index($4, a) == 1 { print $2; exit }')
    ZONE=$(firewall-cmd --get-zone-of-interface "${IFACE:-none}" 2>/dev/null) || ZONE=$(firewall-cmd --get-default-zone)
    if [ "$ZONE" = trusted ] || firewall-cmd --zone="$ZONE" --query-service=tftp >/dev/null 2>&1; then
        echo "  allowed (zone $ZONE)"
    else
        echo "  !! firewalld active and tftp NOT allowed in zone $ZONE. serve-tftp.sh allows it while it runs; for now:"
        echo "     sudo firewall-cmd --zone=$ZONE --add-service=tftp  (until firewalld restarts)"
    fi
else
    echo "  firewalld not running (ok)"
fi

echo "== 4. packet watch (20 s) — rerun '_recoverme' at the loader NOW:"
echo "   (watching for UDP/69 packets from 169.254.1.1)"
if ! command -v tcpdump >/dev/null; then
    echo "  tcpdump isn't installed, so this can't be checked"
else
    SEEN=$(timeout 20 tcpdump -i any -n -l udp port 69 2>/dev/null | head -40)
    if [ -n "$SEEN" ]; then
        echo "$SEEN"
        echo "  packets arrive: if the transfer still fails, it's the server or the firewall"
    else
        echo "  no packets seen: it's the cable, the jack or the network port"
    fi
fi
echo "== done — apply point 2/3 fixes and retry _recoverme"
echo "== 5. L2 sanity: arping the unit's loader IP (loader must answer ARP):"
echo "     sudo arping -I ${IFACE:-<iface>} -c 3 169.254.1.1"
echo "   (reply = L2 fine, only the listener was broken; no reply = try the"
echo "    unit's other RJ45 jack / check the NIC's link lights while the loader"
echo "    attempts the transfer)"
