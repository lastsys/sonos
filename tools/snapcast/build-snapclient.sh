#!/usr/bin/env bash
# Cross-build snapclient for the unit, from pinned sources.
#
# The binary links dynamically against the rootfs's own libasound, libstdc++, libgcc_s and
# libatomic, so the rootfs carries one copy of each and snapclient uses the same ALSA as aplay.
# Only the ALSA player and the PCM codec are built: no FLAC/Ogg/Opus, resampler, mDNS or TLS.
# clock-steer.patch and clock_steer.hpp make it steer the unit's audio clock instead of dropping
# samples, where the kernel has the "Audio Clock Trim" control (tests: test-clock-steer.sh).
# mixer-event-lifetime.patch fixes a crash upstream has when a reconnect meets a mixer event
# (test-mixer-events.sh).
# The server is given in /data/wembley.conf (tools/rootfs/wembley-boot), not discovered.
#
# Usage: tools/snapcast/build-snapclient.sh [output-dir]    (default: out/snapclient)
# Sources are fetched once into out/dl/ and checked against the hashes below.
case "${1-}" in
-h|--help) sed -n '2,/^[^#]/s/^# \{0,1\}//p' "$0"; exit 0 ;;
-*) echo "$0: unknown option $1 (see --help)" >&2; exit 2 ;;
esac
set -euo pipefail

REPO="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${1:-$REPO/out/snapclient}"
DL="$REPO/out/dl"
TC="$REPO/toolchains/powerpc-e300c3--glibc--stable-2024.02-1"
CROSS="$TC/bin/powerpc-buildroot-linux-gnu-"
# The rootfs whose libraries snapclient links against.
ROOTFS="${WEMBLEY_BASE:-$REPO/out/rootfs-base/rootfs.squashfs}"

SNAPCAST_URL=https://github.com/badaix/snapcast/archive/refs/tags/v0.35.0.tar.gz
SNAPCAST_TAR=snapcast-0.35.0.tar.gz
SNAPCAST_SHA256=cb75a71479bf52910bf5f47ae8120ec41c89459b0d77d7cd560e674e437ef050
# Headers only; the library itself comes from the rootfs.
ALSA_URL=https://www.alsa-project.org/files/pub/lib/alsa-lib-1.2.15.tar.bz2
ALSA_TAR=alsa-lib-1.2.15.tar.bz2
ALSA_SHA256=83770841585e766a60c99fd23f8c574c22643ae0cb1f2d20b793c3d84eb95a8d
# Header-only use (asio).
BOOST_URL=https://archives.boost.io/release/1.85.0/source/boost_1_85_0.tar.gz
BOOST_TAR=boost_1_85_0.tar.gz
BOOST_SHA256=be0d91732d5b0cc6fbb275c7939974457e79b54d6f07ce2e3dfdd68bef883b0b

die() { echo "ERROR: $*" >&2; exit 1; }

fetch() { # url file sha256
	[ -f "$DL/$2" ] || curl -fsSL -o "$DL/$2.part" "$1" && { [ -f "$DL/$2" ] || mv "$DL/$2.part" "$DL/$2"; }
	echo "$3  $DL/$2" | sha256sum --check --quiet || die "$2: unexpected checksum"
}

[ -x "${CROSS}g++" ] || die "toolchain missing: run tools/kernel/build-kernel.sh once to extract it"
[ -f "$ROOTFS" ] || die "no base image: run tools/rootfs/build-base.sh"
mkdir -p "$DL"
fetch "$SNAPCAST_URL" "$SNAPCAST_TAR" "$SNAPCAST_SHA256"
fetch "$ALSA_URL" "$ALSA_TAR" "$ALSA_SHA256"
fetch "$BOOST_URL" "$BOOST_TAR" "$BOOST_SHA256"

WORK="$(mktemp -d)"
trap 'rm -rf -- "$WORK"' EXIT

# Target libraries, as the unit has them.
unsquashfs -q -no-xattrs -d "$WORK/rootfs" "$ROOTFS" \
	usr/lib/libasound.so usr/lib/libasound.so.2 usr/lib/libasound.so.2.0.0 \
	usr/lib/libstdc++.so.6 usr/lib/libstdc++.so.6.0.33 \
	lib/libgcc_s.so.1 lib/libatomic.so.1 lib/libatomic.so.1.2.0 >/dev/null

# ALSA headers: configure generates version.h and asoundlib.h; nothing is compiled.
tar -xjf "$DL/$ALSA_TAR" -C "$WORK"
(cd "$WORK/alsa-lib-1.2.15" &&
	./configure -q --host=powerpc-buildroot-linux-gnu CC="${CROSS}gcc" \
		--prefix="$WORK/alsa" --disable-python --disable-ucm --disable-topology >/dev/null &&
	make -s -C include install >/dev/null)
[ -f "$WORK/alsa/include/alsa/asoundlib.h" ] || die "ALSA headers not installed"
# snapcast finds ALSA through pkg-config: the headers above, the rootfs's library.
mkdir -p "$WORK/pkgconfig"
printf '%s\n' "Name: alsa" "Description: ALSA headers 1.2.15, the rootfs's libasound" \
	"Version: 1.2.15" "Cflags: -I$WORK/alsa/include" \
	"Libs: -L$WORK/rootfs/usr/lib -lasound" >"$WORK/pkgconfig/alsa.pc"

tar -xzf "$DL/$BOOST_TAR" -C "$WORK" boost_1_85_0/boost
tar -xzf "$DL/$SNAPCAST_TAR" -C "$WORK"
patch -s -p1 -d "$WORK/snapcast-0.35.0" <"$REPO/tools/snapcast/clock-steer.patch" || die "clock-steer.patch failed"
patch -s -p1 -d "$WORK/snapcast-0.35.0" <"$REPO/tools/snapcast/mixer-event-lifetime.patch" || die "mixer-event-lifetime.patch failed"
cp "$REPO/tools/snapcast/clock_steer.hpp" "$WORK/snapcast-0.35.0/client/"

cat >"$WORK/toolchain.cmake" <<EOF
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR ppc)
set(CMAKE_C_COMPILER ${CROSS}gcc)
set(CMAKE_CXX_COMPILER ${CROSS}g++)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
EOF

# --allow-shlib-undefined: the rootfs libraries need glibc 2.41 symbols, newer than the
# toolchain's 2.39; the unit has 2.41, so they resolve at run time.
PKG_CONFIG_LIBDIR="$WORK/pkgconfig" PKG_CONFIG_PATH='' \
cmake -S "$WORK/snapcast-0.35.0" -B "$WORK/build" -G Ninja -Wno-dev \
	-DCMAKE_TOOLCHAIN_FILE="$WORK/toolchain.cmake" -DCMAKE_BUILD_TYPE=MinSizeRel \
	-DBUILD_CLIENT=ON -DBUILD_SERVER=OFF -DBUILD_TESTS=OFF -DBUILD_SHARED_LIBS=OFF \
	-DBUILD_WITH_ALSA=ON -DBUILD_WITH_AVAHI=OFF -DBUILD_WITH_EXPAT=OFF -DBUILD_WITH_FLAC=OFF \
	-DBUILD_WITH_JACK=OFF -DBUILD_WITH_OPUS=OFF -DBUILD_WITH_PIPEWIRE=OFF -DBUILD_WITH_PULSE=OFF \
	-DBUILD_WITH_SDL2=OFF -DBUILD_WITH_SOXR=OFF -DBUILD_WITH_SSL=OFF -DBUILD_WITH_TREMOR=OFF \
	-DBUILD_WITH_VORBIS=OFF \
	-DBoost_INCLUDE_DIR="$WORK/boost_1_85_0" \
	-DCMAKE_CXX_FLAGS="-ffile-prefix-map=$WORK=/build" \
	-DCMAKE_C_FLAGS="-ffile-prefix-map=$WORK=/build" \
	-DCMAKE_EXE_LINKER_FLAGS="-L$WORK/rootfs/usr/lib -L$WORK/rootfs/lib -Wl,--allow-shlib-undefined" \
	>"$WORK/cmake.log" 2>&1 || { tail -30 "$WORK/cmake.log"; die "cmake failed"; }
ninja -C "$WORK/build" snapclient >"$WORK/build.log" 2>&1 || { tail -30 "$WORK/build.log"; die "build failed"; }

BIN="$(find "$WORK/snapcast-0.35.0/bin" "$WORK/build" -name snapclient -type f -perm -u+x | head -1)"
[ -n "$BIN" ] || die "snapclient binary not found"
mkdir -p "$OUT"
"${CROSS}strip" -o "$OUT/snapclient" "$BIN"

# Every library it needs must be on the rootfs.
NEEDED="$("${CROSS}readelf" -d "$OUT/snapclient" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | sort | tr '\n' ' ')"
for lib in $NEEDED; do
	case "$lib" in
	libasound.so.2 | libstdc++.so.6 | libgcc_s.so.1 | libatomic.so.1 | libm.so.6 | libc.so.6) ;;
	*) die "snapclient needs $lib, which isn't checked against the rootfs" ;;
	esac
done

echo "binary:  $OUT/snapclient"
echo "size:    $(stat -c %s "$OUT/snapclient") bytes"
echo "needs:   $NEEDED"
echo "sha256:  $(sha256sum "$OUT/snapclient" | cut -d' ' -f1)"
