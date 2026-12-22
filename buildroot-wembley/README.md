# Buildroot configuration

The base root file system, as a Buildroot external tree. `tools/rootfs/build-base.sh` downloads
Buildroot 2026.08 (hash-checked) and builds it; you don't need to run Buildroot by hand.

- `configs/wembley_defconfig`: glibc from the Bootlin `powerpc-e300c3` toolchain, busybox, dropbear
  (SSH), ALSA's library and tools, iproute2, iw, OpenSSL, libnl, nano and strace, as a squashfs.
- `post-build.sh`: the `/data` mount point, SSH host keys on `/data`, and no Buildroot start scripts.

What makes it this unit's firmware (boot and network scripts, snapclient, WPA3, logging, NTP, front
panel) is added by `tools/rootfs/build-rootfs.sh`; see `tools/rootfs/README.md`.

To change the configuration:

```
make -C out/buildroot/buildroot-2026.08 O=$PWD/out/buildroot/output menuconfig
make -C out/buildroot/buildroot-2026.08 O=$PWD/out/buildroot/output savedefconfig \
    BR2_DEFCONFIG=/tmp/wembley_defconfig
```

Copy the lines you want into `configs/wembley_defconfig`. The image has to fit the 10.5 MB slot.
