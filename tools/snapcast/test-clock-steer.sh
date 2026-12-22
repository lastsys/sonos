#!/usr/bin/env bash
# Host test of the clock steering: the patched snapclient Stream in virtual time.
# Needs out/dl/snapcast-0.35.0.tar.gz (build-snapclient.sh fetches it) and a host g++.
#
# Usage: tools/snapcast/test-clock-steer.sh
case "${1-}" in
-h|--help) sed -n '2,/^[^#]/s/^# \{0,1\}//p' "$0"; exit 0 ;;
-*) echo "$0: unknown option $1 (see --help)" >&2; exit 2 ;;
esac
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
TAR="$HERE/../../out/dl/snapcast-0.35.0.tar.gz"
[ -f "$TAR" ] || { echo "ERROR: $TAR missing: run build-snapclient.sh once" >&2; exit 1; }
WORK="$(mktemp -d)"
trap 'rm -rf -- "$WORK"' EXIT
tar -xzf "$TAR" -C "$WORK"
S="$WORK/snapcast-0.35.0"
patch -s -p1 -d "$S" <"$HERE/clock-steer.patch"
cp "$HERE/clock_steer.hpp" "$S/client/"
g++ -std=c++17 -O2 -Wall -Wextra -Wno-unused-function \
	-I"$S" -I"$S/client" -o "$WORK/test" "$HERE/test_clock_steer.cpp" \
	"$S/client/stream.cpp" "$S/client/time_provider.cpp" "$S/common/resampler.cpp" "$S/common/sample_format.cpp" \
	"$S"/common/utils/string_utils.cpp -lpthread
"$WORK/test"
