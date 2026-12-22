#!/bin/sh
# Host test for the DAI's SI2 transmit table builder (temperature PWMs): cuts the builder out
# of the DAI driver and runs test_si2_builder.c against it (see that file for the checks).
#
# Usage: tools/audio/si2-builder-test.sh
case "${1-}" in
-h|--help) sed -n '2,/^[^#]/s/^# \{0,1\}//p' "$0"; exit 0 ;;
-*) echo "$0: unknown option $1 (see --help)" >&2; exit 2 ;;
esac
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
src="$here/../../kernel-overlay/sound/soc/fsl/snd-soc-cpm2-audio-dai.c"
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
# From the field definitions up to si2_fill_duty(), which needs the driver's private data.
awk '/^\/\* SI2 RAM entry fields/ { on = 1 } /^static void si2_fill_duty\(/ { exit } on' "$src" >"$tmp/si2_builder.inc"
[ -s "$tmp/si2_builder.inc" ] || { echo "$0: the builder was not found in $src" >&2; exit 1; }
${CC:-cc} -std=gnu11 -Wall -Werror -Wno-unused-function -I"$tmp" -o "$tmp/t" "$here/test_si2_builder.c"
"$tmp/t"
