#!/usr/bin/env bash
# Build the whole root file system from source: the base (Buildroot), the programs built here,
# and the image. Run tools/kernel/build-kernel.sh first: it fetches the toolchain. Writes only
# under out/; the first run downloads about 500 MB.
#
# Usage: tools/rootfs/build-all.sh
case "${1-}" in
-h|--help) sed -n '2,/^[^#]/s/^# \{0,1\}//p' "$0"; exit 0 ;;
?*) echo "$0: unknown argument $1 (see --help)" >&2; exit 2 ;;
esac
set -euo pipefail
cd "$(dirname "$0")/../.."
for step in rootfs/build-base snapcast/build-snapclient wifi/build-wpa_supplicant \
		syslog/build-sysklogd ntp/build-ntpd rootfs/build-rootfs; do
	echo "== tools/$step.sh"
	"tools/$step.sh"
done
