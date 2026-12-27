# wembley-firmware

Replacement firmware for the Sonos Connect:Amp gen 1 (model **ZP120**, board name
"Wembley"): mainline Linux 6.18 and a small Buildroot userspace that plays music from a
[Snapcast](https://github.com/badaix/snapcast) server, so the unit keeps working without
Sonos's software.

This is an independent hobby project. It is not affiliated with, endorsed by or supported
by Sonos, Inc. "Sonos" is a trademark of Sonos, Inc., used here only to say which hardware
this is for.

It runs on the ZP120 only. Sonos used the same stock firmware image for the Play:5 gen 1 and the Connect
gen 1, so those may be good candidates for a port: see [Related models](docs/hardware.md#related-models).

> **Mains voltage.** The unit has a mains power supply inside. Read the
> [safety notes](docs/install.md#safety) before you open it, and don't do this if you aren't used to working on
> mains equipment.
>
> **Desoldering is probably obsolete.** The primary install method unlocks the stock boot loader in RAM
> over TFTP and leaves the NOR chip untouched. You still need to open the unit and connect a serial console,
> and the install irreversibly replaces the firmware in NAND. The software unlock is offline-tested but not
> yet verified on hardware. There is no tested way back to stock and no warranty (see [LICENSE](LICENSE)).

## What works

Tested on real hardware, running from its own flash:

- Linux 6.18 on the MPC8247 (PowerQUICC II), booted by the unit's own U-Boot.
- Audio: the AK4626A codec and the amplifier on CPM2 TDM, both speaker pairs, about
  44.1 kHz. The amplifier powers up with a stream and down 2 minutes after it. It is
  made to shut down on a supply or over-temperature fault, with
  [limits you should know](docs/hardware.md#what-the-protection-doesnt-cover).
- Snapcast client, with the unit's audio clock steered to the server's instead of dropping
  samples.
- Wired Ethernet (both jacks, bridged) and Wi-Fi (the AR5416 card, 2.4 GHz, WPA2/WPA3),
  one at a time, with a check that recovers lost Wi-Fi.
- The front buttons (volume, mute) and the mute LED: green while up and not muted, red
  while the amplifier is in a fault.
- Updates over the network that rewrite only the flash blocks that changed, a software watchdog,
  and settings kept on a JFFS2 partition.

Not working, or not done: the subwoofer output and line-in, SonosNet, AirPlay on the unit
itself (the Snapcast server takes AirPlay in instead).

## How it fits together

```
NOR flash:  stock U-Boot 1.1.1, unmodified (two instructions patched only in RAM during install)
NAND flash: blocks 0-15     the unit's factory identity (kept) and the partition table (replaced)
            blocks 16-319   kernel (cuboot wrapper + Linux + device tree)
            blocks 320-991  root filesystem (squashfs)
            blocks 992-1023 spare, for bad blocks below /data
            blocks 1024-2046 /data: settings, SSH keys (JFFS2)
```

The boot loader skips bad blocks and moves everything above them along; the kernel and the
update tool place the partitions the same way, so a few bad blocks don't stop a unit.

The stock TFTP client accepts out-of-order block numbers. `tools/bench/serve-tftp.sh
--unlock-stock` uses that to patch U-Boot's command-level check and recovery certificate check in
RAM, without writing NOR or NAND. Its built-in recovery command can then install an update you
serve. From then on the unmodified loader boots this firmware from NAND, later updates go over the
network, and no unlock is needed. [The install guide](docs/install.md) is the primary procedure;
[the old desoldering method](docs/nor-flash.md) remains only as a fallback.

## Documentation

- [docs/install.md](docs/install.md): converting a unit, step by step.
- [docs/configure.md](docs/configure.md): the Snapcast server and the unit's settings.
- [docs/building.md](docs/building.md): building the kernel and the other pieces, and the
  host tests.
- [docs/hardware.md](docs/hardware.md): the board: chips, memory map, interrupts, every GPIO pin, audio and
  the amplifier.
- [docs/nor-flash.md](docs/nor-flash.md): the old TSOP-32 desoldering fallback; probably obsolete.
- [docs/flash-layout.md](docs/flash-layout.md): the NAND layout and the boot loader's formats.

## Help wanted

**Verify the no-desoldering install on hardware.** The stock-loader analysis and the offline TFTP
protocol test are complete, but the RAM unlock and subsequent NAND install still need an end-to-end
test on a unit. See [the install guide](docs/install.md#1-leave-the-nor-chip-alone) for the exact
caveats and procedure.

## State of the build

- **Kernel:** builds from this repository alone (`tools/kernel/build-kernel.sh`); the
  toolchain and kernel source are downloaded and checked against pinned hashes.
- **Root filesystem:** builds from this repository alone (`tools/rootfs/build-all.sh`), with Buildroot.
  An image built this way starts on a unit and plays music from a Snapcast server over the wired network. **Not tested
  on a unit yet:** Wi-Fi with this image (the same programs work with an older base), setting your own password,
  `SSH_PASSWORD=off`, and holding the mute button to get back in.

## Security

Every unit starts with the root password `wembley`, and SSH listens on every interface. Installing
an SSH key doesn't change that, so do one of these on each unit
([configure.md](docs/configure.md#passwords-and-ssh-keys)):

- set your own password with `wembley-passwd`, or
- install an SSH key and turn password login off with `SSH_PASSWORD=off`.

If `/data` can't be mounted, the unit starts with the default password again, so that it can be repaired.
Keep the units on a network you trust, also because:

- **Updates** are started over SSH, but the images themselves travel unencrypted, and nothing in them is signed.
  Someone who can change the traffic between your PC and the unit could change what is written.
- After the RAM unlock, `_recoverme` installs whatever a TFTP server at 169.254.2.2 on the same
  cable offers. The unlock requires the serial console; recovery also runs by itself when the images
  in NAND don't boot, so don't leave update files served on a bench cable.
- Music from the Snapcast server and log messages to a syslog server aren't encrypted either.
- The Wi-Fi passphrase is stored on the unit as plain text.
- Units get the time from `pool.ntp.org`, unless you set `NTP_SERVER`.

## License

Copyright 2026 Stefan Larsson.

GPL-3.0 (see [LICENSE](LICENSE)), except:

- **The kernel parts, GPL-2.0** ([LICENSES/GPL-2.0](LICENSES/GPL-2.0)): everything in
  `kernel-overlay/`, the kernel configuration `tools/kernel/wembley_defconfig`, the amplifier core in
  `tools/audio/amp_state.*` and `amp_exec.*`, which the kernel build compiles in, and the tests of kernel code
  (`tools/audio/test_amp_*.c`, `test_si2_builder.c` and `tools/flash/test_wembley_ptable.c`). Linux is GPL-2.0-only, so code that becomes
  part of it can't be GPL-3.0. Each of these files states its licence in an SPDX line, or in its original
  authors' notice, which files changed from the kernel keep. `ath9k-ar5416-nf-load.patch` changes a file
  under the ISC licence, and is under that licence too.
- `tools/snapcast/clock-steer.patch`, `clock_steer.hpp` and `mixer-event-lifetime.patch` are
  changes to Snapcast, which is GPL-3.0 too.

Outside `kernel-overlay/`, a file without an SPDX line is GPL-3.0.

This repository holds no stock firmware images, per-unit keys or certificates, and nothing here
gives access to Sonos's services. The RAM-unlock tool carries two small U-Boot instruction fragments
needed to patch the running loader; it has no per-unit data. It is for running your own software on
hardware you own. Rules on modifying devices differ between countries.
