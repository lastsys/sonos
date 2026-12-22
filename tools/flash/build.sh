#!/bin/sh
# Build flash-agent for the unit into out/flash/, which is gitignored.
#
# Usage: tools/flash/build.sh
case "${1-}" in
-h|--help) sed -n '2,/^[^#]/s/^# \{0,1\}//p' "$0"; exit 0 ;;
-*) echo "$0: unknown option $1 (see --help)" >&2; exit 2 ;;
esac
set -eu
repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
cc="$repo/toolchains/powerpc-e300c3--glibc--stable-2024.02-1/bin/powerpc-buildroot-linux-gnu-"
[ -x "${cc}gcc" ] || { echo "$0: no toolchain: run tools/kernel/build-kernel.sh once first" >&2; exit 1; }
mkdir -p "$repo/out/flash"
"${cc}gcc" -static -Os -Wall -Wextra -o "$repo/out/flash/flash-agent" "$repo/tools/flash/flash-agent.c"
"${cc}strip" "$repo/out/flash/flash-agent"
"${cc}gcc" -static -Os -Wall -Wextra -o "$repo/out/flash/stamp-test" "$repo/tools/flash/stamp-test.c"
"${cc}strip" "$repo/out/flash/stamp-test"
ls -l "$repo/out/flash/"
