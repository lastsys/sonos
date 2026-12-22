#!/bin/sh
# Build the safe-initramfs check (tools/manager/cli/check_image.cpp) with the host's c++ and
# zlib, no Qt or Python. Rebuilds only when a source is newer than OUTPUT.
#
# Usage: tools/ramboot/build-check.sh OUTPUT
set -eu
usage() {
	echo "Usage: $0 OUTPUT"
	echo
	echo "Builds the safe-initramfs check (check-safe-image) at OUTPUT with the host's c++"
	echo "(or \$CXX) and zlib, if a source is newer than OUTPUT."
}
case "${1-}" in
-h|--help) usage; exit 0 ;;
-*) usage >&2; exit 2 ;;
esac
[ "$#" -eq 1 ] || { usage >&2; exit 2; }
repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
out=$1
src="$repo/tools/manager/cli/check_image.cpp $repo/tools/manager/core/safeimage.cpp $repo/tools/manager/core/safeimage.h"
if [ -x "$out" ]; then
	stale=
	for f in $src; do
		[ "$f" -nt "$out" ] && stale=1
	done
	[ -z "$stale" ] && exit 0
fi
mkdir -p "$(dirname -- "$out")"
${CXX:-c++} -std=c++17 -O2 -Wall -Wextra -I"$repo/tools/manager/core" -o "$out.tmp" \
	"$repo/tools/manager/cli/check_image.cpp" "$repo/tools/manager/core/safeimage.cpp" -lz
mv "$out.tmp" "$out"
