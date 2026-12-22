#!/usr/bin/env bash
# Host test of mixer-event-lifetime.patch: snapclient's real AlsaPlayer on a fake mixer, destroyed
# with a mixer handler still queued, under AddressSanitizer. Also runs it without the patch, where
# it must fail, so the test is known to reach the bug.
# Needs the snapcast and boost tarballs in out/dl (build-snapclient.sh fetches them), a host g++
# with libasan, and the ALSA headers and library.
#
# Usage: tools/snapcast/test-mixer-events.sh
case "${1-}" in
-h|--help) sed -n '2,/^[^#]/s/^# \{0,1\}//p' "$0"; exit 0 ;;
-*) echo "$0: unknown option $1 (see --help)" >&2; exit 2 ;;
esac
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
DL="$HERE/../../out/dl"
for t in snapcast-0.35.0.tar.gz boost_1_85_0.tar.gz; do
	[ -f "$DL/$t" ] || { echo "ERROR: $DL/$t missing: run build-snapclient.sh once" >&2; exit 1; }
done
WORK="$(mktemp -d)"
trap 'rm -rf -- "$WORK"' EXIT
tar -xzf "$DL/boost_1_85_0.tar.gz" -C "$WORK" boost_1_85_0/boost &
untar=$!
for v in fixed unfixed; do
	mkdir "$WORK/$v"
	tar -xzf "$DL/snapcast-0.35.0.tar.gz" -C "$WORK/$v" --strip-components=1
	patch -s -p1 -d "$WORK/$v" <"$HERE/clock-steer.patch"
	cp "$HERE/clock_steer.hpp" "$WORK/$v/client/"
done
patch -s -p1 -d "$WORK/fixed" <"$HERE/mixer-event-lifetime.patch"
wait "$untar"

# -fno-access-control: the test calls AlsaPlayer::initMixer().
build() { # tree
	g++ -std=c++17 -O1 -g -fsanitize=address -fno-access-control -DHAS_ALSA -DBOOST_ERROR_CODE_HEADER_ONLY \
		-DVERSION='"test"' -I"$1" -I"$1/client" -isystem "$WORK/boost_1_85_0" -o "$1/mixer-test" \
		"$HERE/test_mixer_events.cpp" "$1/client/player/alsa_player.cpp" "$1/client/player/player.cpp" \
		"$1/client/stream.cpp" "$1/client/time_provider.cpp" "$1/common/resampler.cpp" \
		"$1/common/sample_format.cpp" "$1/common/utils/string_utils.cpp" -lasound -lpthread
}
build "$WORK/fixed" & a=$!
build "$WORK/unfixed" & b=$!
wait "$a"; wait "$b"

export ASAN_OPTIONS=detect_leaks=0
run() { # tree mode; snapclient's own log only when it fails
	"$WORK/$1/mixer-test" "$2" >"$WORK/log" 2>&1
}
for mode in live event timer; do
	run fixed "$mode" || { cat "$WORK/log"; echo "FAIL: $mode" >&2; exit 1; }
	echo "ok    $mode"
done
run unfixed live || { cat "$WORK/log"; echo "FAIL: live, without the patch" >&2; exit 1; }
if run unfixed timer || ! grep -q "heap-use-after-free" "$WORK/log" || ! grep -q "waitForEvent" "$WORK/log"; then
	cat "$WORK/log"; echo "FAIL: without the patch, timer should be a use-after-free in waitForEvent" >&2; exit 1
fi
echo "ok    timer without the patch: use-after-free in waitForEvent, as on the unit"
