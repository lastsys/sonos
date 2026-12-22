# Kernel build

    tools/kernel/build-kernel.sh [kernel-dir]

Extracts the toolchain, fetches linux-6.18.68, applies `kernel-overlay/`, embeds the safe initramfs from
`tools/ramboot/`, configures from `wembley_defconfig`, and builds.

The payload is `arch/powerpc/boot/cuimage-test.bin`, an objcopy of the wrapper
`cuImage.mpc8272wembley.elf`: U-Boot jumps to it at 0x00400000, without a uImage header. Building in
`./kernel` also copies it to `out/cuimage-test.bin`. To boot it from RAM:
`tftpboot 400000 cuimage-test.bin; go 400000`.

The build fails if the image lacks the safe initramfs (`check-safe-image`, built by
`tools/ramboot/build-check.sh`) or is larger than 4.5 MiB, the kernel slot of the older flash layout. The
current slot is 4.75 MiB.

- `wembley_defconfig`: the kernel configuration, made from `ep8248e_defconfig`.
- `overlay-base.sha256`: the upstream files the overlay replaces whole, so that a kernel update can't
  silently undo an upstream fix.
