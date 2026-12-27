# Building

Everything is cross-built on a Linux PC (x86-64) with the Bootlin `powerpc-e300c3` glibc
toolchain, which the scripts download and check against a pinned hash. Outputs go to
`out/`.

## What you need

| For                  | What                                                                                                                                |
| -------------------- | ----------------------------------------------------------------------------------------------------------------------------------- |
| the kernel           | `make`, `gcc`, `g++`, `flex`, `bison`, `bc`, `perl`, `xz`, `bzip2`, `curl`, `patch`, Python 3, and the OpenSSL and zlib headers     |
| the root filesystem  | also `cmake`, `ninja`, `pkg-config`, `cpio`, `rsync`, `unzip`, `wget`, `file`, `which`, `squashfs-tools` and the Perl modules below |
| the maintenance tool | also Qt **6.5 or later** (Core, Network and Test; Widgets for the window) and CMake 3.21 or later                                   |

On Fedora:

```
sudo dnf install make gcc gcc-c++ flex bison bc perl xz bzip2 curl patch python3 openssl-devel zlib-devel \
    cmake ninja-build pkgconf-pkg-config cpio rsync unzip wget file which squashfs-tools qt6-qtbase-devel \
    perl-Data-Dumper perl-English perl-ExtUtils-MakeMaker perl-Thread-Queue perl-FindBin perl-IPC-Cmd
```

It has only been built on Fedora. Other distributions name the packages differently, and some ship a Qt older
than 6.5. Allow about 6 GB of disk space.

**Build in this order.** The kernel build fetches the toolchain that steps 2 and 3 use, and the maintenance tool
contains the flash helper:

1. `tools/kernel/build-kernel.sh`: the kernel. It also fetches the toolchain.
2. `tools/rootfs/build-all.sh`: the root filesystem.
3. `tools/flash/build.sh`: the flash helper.
4. The [maintenance tool](#maintenance-tool).

## Kernel

```
tools/kernel/build-kernel.sh
```

This downloads the toolchain and Linux 6.18.68 (both hash-checked), applies the patches in
`kernel-overlay/` (after checking that the upstream files it replaces whole are the ones it
was made from), copies the board's drivers and device tree over the tree, embeds a small
safe initramfs (`tools/ramboot/`), configures from `tools/kernel/wembley_defconfig`, and
builds. The result is `out/cuimage-test.bin`, the image for the unit's kernel slot
(4.75 MiB; the build checks the older layout's 4.5 MiB). The last `mkimage` step fails without `uboot-tools`; that's expected, and the
image is still produced.

The script stops if a patch doesn't apply to the tree or if the image would overflow the
partition. To build in another directory: `tools/kernel/build-kernel.sh /path/to/tree`. The image is then
`arch/powerpc/boot/cuimage-test.bin` in that tree, and isn't copied to `out/`.

The embedded initramfs mounts the root filesystem from NAND and starts init with a known
inittab. `check-safe-image <image>` checks an image for it (build it with
`tools/ramboot/build-check.sh out/check-safe-image`); the kernel build, `serve-tftp.sh` and the
maintenance tool refuse images without it.

## Root filesystem

Build the kernel first, since that fetches the toolchain. Then:

```
tools/rootfs/build-all.sh
```

The result is `out/rootfs/rootfs.squashfs`, the image for the unit's root filesystem slot (about 8.8 MiB; the slot holds 10.5 MiB). It
runs these steps, which can also be run one at a time:

| Step                                 | What it makes                                                                                           |
| ------------------------------------ | ------------------------------------------------------------------------------------------------------- |
| `tools/rootfs/build-base.sh`         | the base, with Buildroot 2026.08 and `buildroot-wembley/`: C library, busybox, SSH, ALSA, network tools |
| `tools/snapcast/build-snapclient.sh` | snapclient 0.35.0, with patches that steer the unit's audio clock and fix a crash on reconnect          |
| `tools/wifi/build-wpa_supplicant.sh` | wpa_supplicant 2.12 with WPA3 (SAE)                                                                     |
| `tools/syslog/build-sysklogd.sh`     | sysklogd 2.8.0, for logging to a server                                                                 |
| `tools/ntp/build-ntpd.sh`            | busybox's NTP client                                                                                    |
| `tools/rootfs/build-rootfs.sh`       | the image: the base, the programs above, and the unit's scripts from `tools/rootfs/`                    |

Every download is checked against a pinned hash. The last step checks that nothing else in the base
changed, that every program finds its libraries, and that the image fits the slot.
`tools/rootfs/README.md` lists what is added to the base and why.

The first build downloads several hundred MB and takes a while; later runs reuse `out/dl` and
`out/buildroot`. `build-wpa_supplicant.sh` prints many `DEBUG:` and "uninitialized value" lines from OpenSSL's
build; they are harmless.

## The on-device flash helper

```
tools/flash/build.sh
```

Builds `out/flash/flash-agent`, which the maintenance tool copies to the unit to read and
write its flash.

## Maintenance tool

`tools/manager/` is the host-side tool, in C++20 with Qt 6.5 or later (Core, Network and Test) and zlib:

```
cmake -S tools/manager -B out/manager -G Ninja && cmake --build out/manager
ctest --test-dir out/manager
```

It needs `out/flash/flash-agent` (above), which it carries inside the program. With Qt
Widgets installed it also builds the window, `out/manager/wembley-manager`: a list of units
(added by hand, or found with Find… through the Snapcast server they play from) with their
status, firmware compare and flash (enabled only after a compare of the same
images on the same unit, and confirmed by typing the unit's MAC suffix), and the install
tools below. `out/manager/wembley-manager-cli` does the same from the command line, for
scripts; `wembley-manager-cli --help` lists its commands and `COMMAND --help` explains one:

- `discover SERVER [--json] [--all]`: the units a Snapcast server knows, with their
  addresses (asks the server only; a unit on Wi-Fi shows its factory MAC plus one, and the
  server keeps entries for addresses a unit used before);
- `status [--json]`: a unit's release, kernel, MAC, temperatures, amplifier and stream
  state (read-only);
- `config`: shows or changes a unit's settings ([configure.md](configure.md)); a network change that isn't
  confirmed undoes itself;
- `make-upd`: packs the partition table, a kernel and a root filesystem into the update
  file the unit's loader installs (see [install.md](install.md)); `make-ptable` writes the
  table alone;
- `patch-nor` and `check-nor`: patch a dump of the unit's NOR and check a dump or readback for
  the [legacy fallback](nor-flash.md);
- `check-image`: the safe-initramfs check;
- `compare` and `flash --yes`: a unit's kernel and rootfs slots over SSH. `flash` writes
  only the blocks that differ; `--all-blocks` rewrites every block of the images. A block that
  fails is marked bad, and what follows moves one block on
  ([flash-layout.md](flash-layout.md#bad-blocks)).

## Tests

These run on the PC, without hardware. They check designs and logic, not the electrical
behaviour of a unit. All of them build and run from the maintenance tool's CMake project
(Qt 6.5, and the flash agent from `tools/flash/build.sh`):

```
cmake -S tools/manager -B out/manager -G Ninja && cmake --build out/manager
ctest --test-dir out/manager
```

They cover the amplifier's state machine and executor, the SI2 table builder, the flash
agent's block writer, the rootfs boot and network scripts (against stubbed commands), and
the maintenance tool's core: install files, NOR patching, flash plans, image checks and
Snapcast discovery.
Some checks need a real boot loader dump or older images, which aren't published. They are skipped without
failing: the NOR patch is then tested on a made-up dump with the same patch sites.

The amplifier's state machine and its executor (`tools/audio/amp_state.c`, `amp_exec.c`)
are plain C shared by the kernel driver and these tests; [hardware.md](hardware.md#amplifier-sequence)
describes the sequence.

The stock-loader RAM unlock has its own offline protocol and payload test. It checks every payload
byte, uses bounded servers on ephemeral ports, and exercises duplicate requests, lost DATA and ACKs,
including a lost final ACK:

```
c++ -std=c++17 -O2 tools/bench/uboot-ram-unlock.cpp -o out/uboot-ram-unlock
out/uboot-ram-unlock --self-test
```

Two more tests run on their own:

```
tools/snapcast/test-clock-steer.sh      # both need the sources fetched by build-snapclient.sh
tools/snapcast/test-mixer-events.sh     # and this one libasan and the ALSA headers
```

## Where things are

| Path                             | What                                                                                              |
| -------------------------------- | ------------------------------------------------------------------------------------------------- |
| `kernel-overlay/`                | the kernel changes: board support, NAND, audio (codec, TDM, amplifier), boot wrapper, device tree |
| `tools/kernel/`                  | the kernel build and config                                                                       |
| `tools/ramboot/`                 | the safe initramfs                                                                                |
| `tools/audio/`                   | the amplifier state machine, the front panel, test scripts                                        |
| `tools/rootfs/`                  | the root filesystem build and the unit's boot and network scripts                                 |
| `tools/snapcast/`, `tools/wifi/` | snapclient and wpa_supplicant builds                                                              |
| `tools/manager/`                 | the maintenance tool: install files, the NOR patch, image checks, updates over SSH                |
| `tools/flash/`                   | the flash agent the maintenance tool runs on the unit                                             |
| `tools/bench/`                   | the TFTP/DHCP server, stock-loader RAM unlock, RAM boot and installation                          |
| `buildroot-wembley/`             | the Buildroot configuration of the base root filesystem                                           |
