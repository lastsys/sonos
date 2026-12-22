#!/usr/bin/env bash
# Build the Wembley (Sonos ZP120 / MPC8272) kernel from scratch.
#
# Reproduces the full kernel build in a fresh checkout:
#   1. extracts the Bootlin toolchain if missing (from git-lfs, or downloaded)
#   2. fetches + extracts the linux-$KVER tarball if missing (both hash-checked)
#   3. applies kernel-overlay/ (wiring patch + platform/driver/dts files)
#   4. embeds tools/ramboot, copies the wembley defconfig and builds vmlinux
#   5. produces cuimage-test.bin: the flat binary of the cuboot-pq2 wrapper
#      (embedded dtb, r3=bd_t). Stock U-Boot raw-jumps to 0x00400000 and does
#      NOT grok uImage headers.
#   6. fails if the image lacks the safe initramfs or overflows the kernel slot
#
# Usage: tools/kernel/build-kernel.sh [kernel-dir]   (default: ./kernel)
#        WEMBLEY_EXTRA_CONFIG=<fragment> tools/kernel/build-kernel.sh <test-dir>
case "${1-}" in
-h|--help) sed -n '2,/^[^#]/s/^# \{0,1\}//p' "$0"; exit 0 ;;
-*) echo "$0: unknown option $1 (see --help)" >&2; exit 2 ;;
esac
set -euo pipefail

REPO="$(cd "$(dirname "$0")/../.." && pwd)"
KDIR="$(realpath -m "${1:-$REPO/kernel}")"   # absolute: the kernel's make runs inside it
KVER=6.18.68
TARURL="https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-$KVER.tar.xz"
TAR_SHA256=9d7f704852de64d324b3583de3c639762895dfb4a00ef788a7109ac6591e340b
TOOLCHAIN_DIR="$REPO/toolchains/powerpc-e300c3--glibc--stable-2024.02-1"
TOOLCHAIN_TAR="$REPO/toolchains/bootlin-e300c3-glibc.tar.bz2"
TOOLCHAIN_URL="https://toolchains.bootlin.com/downloads/releases/toolchains/powerpc-e300c3/tarballs/powerpc-e300c3--glibc--stable-2024.02-1.tar.bz2"
TOOLCHAIN_SHA256=f780144616fa6e04f9f237df5ae08b1871f087204e7cd41ad2df06ee4fc3ed2f
export ARCH=powerpc
# Not the builder's login and host name in the kernel's banner.
export KBUILD_BUILD_USER="${KBUILD_BUILD_USER:-wembley}" KBUILD_BUILD_HOST="${KBUILD_BUILD_HOST:-build}"
export CROSS_COMPILE="$TOOLCHAIN_DIR/bin/powerpc-buildroot-linux-gnu-"

# --- 0. what the build needs, before the long part ---
missing=""
for c in make gcc g++ flex bison bc perl xz bzip2 curl patch; do
    command -v "$c" >/dev/null || missing="$missing $c"
done
for h in openssl/bio.h zlib.h; do
    echo "#include <$h>" | gcc -E -x c - >/dev/null 2>&1 || missing="$missing <$h>"
done
[ -z "$missing" ] || { echo "ERROR: missing:$missing (see docs/building.md)" >&2; exit 1; }

# --- 1. toolchain ---
if [ ! -x "$CROSS_COMPILE"gcc ]; then
    mkdir -p "$REPO/toolchains"
    # A git-lfs pointer that was never fetched is a small text file: download over it.
    if [ ! -f "$TOOLCHAIN_TAR" ] || [ "$(stat -c %s "$TOOLCHAIN_TAR")" -lt 1000000 ]; then
        echo ">>> downloading the Bootlin toolchain"
        curl -fsSL -o "$TOOLCHAIN_TAR.part" "$TOOLCHAIN_URL"
        mv "$TOOLCHAIN_TAR.part" "$TOOLCHAIN_TAR"
    fi
    echo "$TOOLCHAIN_SHA256  $TOOLCHAIN_TAR" | sha256sum --check --quiet \
        || { echo "unexpected toolchain tarball: $TOOLCHAIN_TAR" >&2; exit 1; }
    echo ">>> extracting toolchain tarball"
    tar -xjf "$TOOLCHAIN_TAR" -C "$REPO/toolchains/"
fi

# --- 2. kernel source ---
# Test for the Makefile, not the directory: kernel/.config is tracked, so
# kernel/ exists in every checkout before any source has been extracted.
if [ ! -f "$KDIR/Makefile" ]; then
    TARBALL="$REPO/kernel/linux-$KVER.tar.xz"
    mkdir -p "$KDIR" "$(dirname "$TARBALL")"
    if [ ! -f "$TARBALL" ]; then
        echo ">>> downloading linux-$KVER"
        curl -fsSL -o "$TARBALL.part" "$TARURL"
        mv "$TARBALL.part" "$TARBALL"
    fi
    echo "$TAR_SHA256  $TARBALL" | sha256sum --check --quiet \
        || { echo "unexpected kernel tarball: $TARBALL" >&2; exit 1; }
    echo ">>> extracting linux-$KVER -> $KDIR"
    tar -xJf "$TARBALL" -C "$KDIR" --strip-components=1
fi

TREE_VER=$(make -s -C "$KDIR" kernelversion)
if [ "$TREE_VER" != "$KVER" ]; then
    echo "ERROR: $KDIR holds linux-$TREE_VER, not $KVER. Build in a fresh directory, or" >&2
    echo "       remove the old tree (keep the .tar.xz) and rerun." >&2
    exit 1
fi

# --- 3. overlay ---
apply_patch() {
    if patch --dry-run --forward -s -p1 -d "$KDIR" < "$1" >/dev/null 2>&1; then
        patch --forward -s -p1 -d "$KDIR" < "$1"
    elif patch --dry-run --reverse -s -p1 -d "$KDIR" < "$1" >/dev/null 2>&1; then
        echo "NOTE: $(basename "$1") already applied"
    else
        echo "ERROR: $(basename "$1") does not match $KDIR (partly applied or" >&2
        echo "       hand-edited). Build in a fresh directory instead." >&2
        exit 1
    fi
}
# kernel-overlay/ replaces some upstream files whole. If upstream has changed one since
# the overlay copy was made, copying would silently undo that change: stop instead.
# A tree that already holds the overlay copy (a rebuild) passes.
echo ">>> checking the upstream files kernel-overlay/ replaces"
while read -r sum path; do
    case "$sum" in ''|'#'*) continue ;; esac
    [ "$(sha256sum < "$KDIR/$path" | cut -d' ' -f1)" = "$sum" ] && continue
    cmp -s "$KDIR/$path" "$REPO/kernel-overlay/$path" && continue
    echo "ERROR: upstream $path differs from the version kernel-overlay/ was made from." >&2
    echo "       Merge the upstream change into kernel-overlay/$path, then update" >&2
    echo "       tools/kernel/overlay-base.sha256." >&2
    exit 1
done < "$REPO/tools/kernel/overlay-base.sha256"

echo ">>> applying kernel-overlay/"
apply_patch "$REPO/kernel-overlay/i2c-cpm-diagnostics.patch"
apply_patch "$REPO/kernel-overlay/wembley-wiring.patch"
apply_patch "$REPO/kernel-overlay/sched-no-fair-server.patch"
apply_patch "$REPO/kernel-overlay/wembley-amp.patch"
apply_patch "$REPO/kernel-overlay/ath9k-ar5416-nf-load.patch"
apply_patch "$REPO/kernel-overlay/safe-initramfs-panic.patch"
cp -a "$REPO"/kernel-overlay/arch "$REPO"/kernel-overlay/drivers "$REPO"/kernel-overlay/sound \
      "$KDIR"/
# The amp decision core and executor have one copy, in tools/audio, where the
# host tests run them; the dry-run shim in sound/soc/fsl builds them in.
cp "$REPO"/tools/audio/amp_state.[ch] "$REPO"/tools/audio/amp_exec.[ch] "$KDIR"/sound/soc/fsl/

# --- 4. config + build ---
echo ">>> building the safe initramfs"
INITRAMFS_LIST="$KDIR/wembley-initramfs/initramfs.list"
sh "$REPO/tools/ramboot/build-initramfs.sh" "$(dirname "$INITRAMFS_LIST")"

echo ">>> configuring"
cp "$REPO/tools/kernel/wembley_defconfig" "$KDIR/.config"
# WEMBLEY_EXTRA_CONFIG=<fragment>: test builds only (e.g. the amp bench kernel).
# Refused for ./kernel, so the tracked .config, out/cuimage-test.bin and the
# flash path never carry a test option.
if [ -n "${WEMBLEY_EXTRA_CONFIG:-}" ]; then
    if [ "$KDIR" -ef "$REPO/kernel" ]; then
        echo "ERROR: WEMBLEY_EXTRA_CONFIG is for test trees, not ./kernel" >&2
        exit 1
    fi
    cat "$WEMBLEY_EXTRA_CONFIG" >> "$KDIR/.config"
fi
echo "CONFIG_INITRAMFS_SOURCE=\"$INITRAMFS_LIST\"" >> "$KDIR/.config"
make -C "$KDIR" olddefconfig
grep -qxF "CONFIG_INITRAMFS_SOURCE=\"$INITRAMFS_LIST\"" "$KDIR/.config" || {
    echo "ERROR: olddefconfig dropped CONFIG_INITRAMFS_SOURCE" >&2
    exit 1
}

echo ">>> building vmlinux ($(nproc) jobs)"
make -C "$KDIR" -j"$(nproc)" vmlinux

echo ">>> building cuImage.mpc8272wembley (cuboot-pq2 wrapper + dtb)"
# mkimage missing = the uImage header step fails, but the .elf we need is
# produced before that step.
# A previous build's files must not pass for this one's if a step before that fails.
rm -f "$KDIR"/arch/powerpc/boot/{cuImage.mpc8272wembley{,.elf},cuimage-test.bin}
make -C "$KDIR" cuImage.mpc8272wembley || \
    echo "NOTE: mkimage step may fail (uboot-tools not installed); the .gz/.elf are still built"

# --- 5. boot payload ---
# Stock U-Boot raw-jumps to 0x00400000, so the payload is the wrapper ELF's flat
# binary. The same file goes to RAM (TFTP) and to the kernel slot.
BOOT="$KDIR/arch/powerpc/boot"
PAYLOAD="$BOOT/cuimage-test.bin"
[ -f "$BOOT/cuImage.mpc8272wembley.elf" ] || {
    echo "ERROR: $BOOT/cuImage.mpc8272wembley.elf was not built: see the error above" >&2
    exit 1
}
"$CROSS_COMPILE"objcopy -O binary "$BOOT/cuImage.mpc8272wembley.elf" "$PAYLOAD"

# The safe-initramfs check, in C++ with zlib (tools/manager/cli/check_image.cpp).
CHECK="$KDIR/wembley-initramfs/check-safe-image"
sh "$REPO/tools/ramboot/build-check.sh" "$CHECK"
"$CHECK" "$PAYLOAD"

# The smallest kernel slot in use: the older layout's 288 blocks; the current one has 304. Slots count
# good blocks, so bad blocks don't shrink them (tools/manager/core/upd.cpp).
SLOT=$((288 * 16384))
SZ=$(stat -c %s "$PAYLOAD")
if [ "$SZ" -gt "$SLOT" ]; then
    echo "ERROR: $SZ bytes does not fit the $SLOT-byte kernel slot" >&2
    exit 1
fi
echo
echo "boot payload: $PAYLOAD"
echo "kernel slot:  $SZ / $SLOT bytes ($((SLOT - SZ)) spare in the older, smaller slot)"
if [ "$KDIR" -ef "$REPO/kernel" ]; then
    mkdir -p "$REPO/out"
    cp "$PAYLOAD" "$REPO/out/cuimage-test.bin"
    echo "staged:       $REPO/out/cuimage-test.bin"
fi
