# RAM-only early init

`safe-init.c` is the initramfs PID 1 embedded in every kernel from `tools/kernel/build-kernel.sh`. It mounts
the root file system read-only and bind-mounts `safe-inittab` over its inittab before starting BusyBox
init. So the kernel, not the flash, decides what runs at boot: the network script and
`/sbin/wembley-boot`, and never a stock or older image's scripts, which can erase flash.

## Failing closed

- `safe-init` halts on any setup error and never falls back to NAND init.
- The patched `init/main.c` panics if `/init` is missing or won't execute, so
  the kernel can't fall through to `root=`.
- A panic reboots into the kernel in NAND after 10 s.
- `check-safe-image` runs at the end of the kernel build and in
  `serve-tftp.sh`, and refuses an image without this initramfs. It is C++ with zlib
  (`tools/manager/cli/check_image.cpp`, the same code as `wembley-manager-cli check-image`);
  `build-check.sh OUTPUT` builds it with the host's `c++`.

A power cycle still autoboots whatever kernel is in NAND. If that kernel has no
safe initramfs, the on-flash init runs, so interrupt the U-Boot countdown.

## Building

`build-initramfs.sh OUTPUT-DIRECTORY` builds `safe-init` and the
`gen_init_cpio` list that `CONFIG_INITRAMFS_SOURCE` points at. It stages nothing.
Do not serve `.upd` files or write NAND/NOR as part of testing.

## Testing a new rootfs without a flash

The rootfs always comes from NAND, so a new one would normally need a flash to try. For the
boot programs, a bench kernel can carry them instead:

```
tools/ramboot/stage-rootfs-test.sh out/rootfs/rootfs.squashfs /tmp/stage
WEMBLEY_RAMBOOT_TEST=/tmp/stage tools/kernel/build-kernel.sh /path/to/kernel-tree
```

`build-initramfs.sh` then puts the staged programs in the initramfs and builds `safe-init` with
`WEMBLEY_RAMBOOT_TEST`, which mounts them read-only on `/mnt` (empty in the rootfs). The
initramfs's `safe-inittab` starts `/mnt/wembley-boot` with environment overrides pointing it at
the other staged programs, and `check-safe-image` checks that inittab like any other. The
release reads `<release>-ramtest`. A normal build's `safe-init` is byte-identical to one without
this. Only these programs are tested this way: a change elsewhere in the rootfs still needs a
flash.
