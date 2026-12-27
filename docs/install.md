# Converting a ZP120

This replaces the firmware of one Sonos Connect:Amp gen 1 (ZP120). Read it all before you
start.

**What can't be undone:** the stock firmware lives in two chips, NOR (the boot loader) and
NAND (everything else). This procedure leaves NOR unchanged and rewrites most of NAND.

- **NOR:** stays stock. A temporary RAM patch unlocks it for the install, and later boots need no patch.
- **NAND:** the install overwrites the stock firmware, and there is no way here to save it first. That would
  need the NAND chip read off the board.
- **NAND blocks 0-15** hold the unit's own factory data (its certificate, serial and MAC address), which can't
  be recreated. The install replaces one thing there, the partition table in block 1, and leaves the rest
  alone. Nothing you do should write there.

## Safety

**The unit has a mains power supply inside.** With the lid off and the cord in, parts of it are at mains voltage.
Its capacitors can stay charged after you unplug it.

- Unplug the cord and wait several minutes before you open the unit or touch anything inside it. Keep away
  from the power supply also then.
- Solder and route the serial wires with the unit unplugged. Lead them away from the power supply, and
  long enough that the adapter and the PC are well outside the case.
- Before you plug it in, put the board back in place with its screws and make sure that nothing loose can touch
  it. **The lid can't be closed with serial wires connected**, so the unit is open whenever you use the console:
  put it where nobody, no pet and no tool can touch it or fall into it, and never leave it alone plugged in.
- While it is plugged in, don't touch anything inside, and don't connect, move or measure anything there.
- Leave the speakers disconnected until the unit is installed and you have set a low volume.
- When you are done, unplug the unit, remove the serial wires and close the lid before normal use.
- Don't leave a newly converted unit on unattended until you have seen it work for a while.

If you aren't used to working on mains equipment, don't do this.

## What you need

- A 3.3 V USB serial adapter (not RS-232, not 5 V), and a 4-pin header or wires for the console holes.
  No flash programmer or desoldering tools are needed for the primary method.
- A multimeter.
- A Linux PC with a free Ethernet port, `sudo`, `dnsmasq`, a serial terminal such as `picocom`, `g++` and the zlib
  headers, and optionally `tcpdump`.
- **The firmware, built before you open the unit.** Follow [building.md](building.md) in its order, and check
  that you have these:

  | File                              | What                                     |
  | --------------------------------- | ---------------------------------------- |
  | `out/cuimage-test.bin`            | the kernel                               |
  | `out/rootfs/rootfs.squashfs`      | the root filesystem                      |
  | `out/manager/wembley-manager-cli` | the maintenance tool, also for the install file |

## 1. Leave the NOR chip alone

**Desoldering is probably obsolete.** The primary method below uses the stock loader's own TFTP
client to change two instructions in its running RAM copy. This unlocks the serial commands and the
recovery certificate check without writing either flash chip. After the new system has been
installed to NAND, the unmodified stock NOR boots it normally.

The old method changed 9 bytes in a desoldered NOR chip. It is kept in
[nor-flash.md](nor-flash.md) as a fallback and for reference, but should no longer be necessary.

> **Verification status:** the TFTP exchange, addresses and payload have been checked against the
> stock binary and in an offline protocol test. The complete method has not yet been verified on a
> unit, which is why "probably" matters. Don't take the old chip out unless the software method has
> failed and you have decided to use the fallback.

Fit the pin header or wires for the [serial console](#2-the-serial-console) while the board is out.

## 2. The serial console

The console is a row of 4 holes next to the processor, 38400 baud 8N1. No connector is fitted: solder in a
pin header or wires. The holes go through the board, so you can use either side, but the order is mirrored
when you turn the board over.

**The hole with square copper around it is 3.3 V: never connect anything to it.** The other three have round
copper. With the unit **unplugged**, find GND among them with a multimeter: it has continuity to the shield. The
last two are TX and RX. Connect GND, TX and RX. If you see
nothing later, unplug the unit and swap TX and RX.

```
picocom -b 38400 /dev/ttyUSB0
```

Power the unit on. As soon as `Hit any key to stop autoboot` appears, press a key to get the `=>`
prompt. Stock U-Boot shows a countdown from 0, but the prompt is reachable; the old patched loader
waited 5 seconds instead. If you don't stop it, the unit boots whatever is in NAND (stock, the first time).

Don't leave the serial lead connected to an adapter that is off or unplugged: noise on RX
can stop autoboot, and the unit then waits at the prompt.

## 3. Unlock U-Boot; optionally test a RAM boot

Connect the PC's Ethernet port straight to the unit (U-Boot's network only works on one of the two
jacks; if TFTP times out, try the other one), then:

```
sudo tools/bench/serve-tftp.sh --unlock-stock out/cuimage-test.bin -i <your-ethernet-interface>
```

The script gives the interface 169.254.2.2, so **only use it on a direct cable, never on your home
network.** If firewalld runs, it also moves the interface to the unfiltered `trusted` zone while it
runs, and back when you stop it. It checks the kernel's safe initramfs before serving anything.

At the `=>` prompt, check the exact loader build and start recovery:

```
version
_recoverme
```

`version` must include **`U-Boot 1.1.1(1-16-3-0.9)`**. The RAM addresses are specific to that build:
don't use this tool on another one. Note the 12 hexadecimal characters in `My cert filename is
000e58xxxxxx.cert`; that is the unit's MAC address, which section 4 needs.

The server answers with three TFTP DATA packets. Two out-of-order blocks change the command-level
branch and the certificate-comparison branch in RAM only. `_recoverme` should then print `bad cert
size`: that is expected, and happens before any flash write. The script confirms delivery, or warns
that the final ACK was not received, and starts the ordinary RAM-only TFTP server. In the latter
case, continue only if `_recoverme` reported the expected size error or `printenv` works. Until the
next reset, `tftpboot`, `go`, `printenv`, `setenv`, `bootp` and `reset` are enabled, and
`_recoverme` accepts the install server's placeholder certificate.

For a kernel test without writing anything, run:

```
tftpboot 400000 cuimage-test.bin; go 400000
```

The console shows `Wembley: decompressing kernel` and then goes quiet: the kernel prints only emergencies
there. On a unit that still holds stock NAND, the last line is like this:

```
safe-init: mount read-only root: ...; halted, no fallback to flash init
```

**That is the expected result:** the kernel runs, and finds no root filesystem of its own yet. The unit stays
there and doesn't restart by itself. Reset it, and it starts stock as before with both RAM patches gone.
Nothing was written.

If you are installing rather than only testing, **do not reset after the unlock**. Stop the server
with Ctrl-C and continue to section 4. If you do reset accidentally, repeat this section first.

## 4. Installing to NAND

The loader's recovery command, `_recoverme`, fetches an update file over TFTP and writes it
to NAND. The RAM patch from section 3 bypasses its per-unit certificate comparison without changing
the NOR. The update holds the new partition table, the kernel and the root filesystem.

Some parts of the root filesystem haven't been tested on a unit yet
([README](../README.md#state-of-the-build)). If it doesn't boot, `_recoverme` can install another image, but not the stock firmware.

1. Build the update with the maintenance tool ([building.md](building.md#maintenance-tool)),
   from the repository root. It writes the partition table into it, checks that each image
   fits its slot and that the root filesystem is whole, and warns if the kernel lacks the safe initramfs:

   ```
   out/manager/wembley-manager-cli make-upd --output out/wembley-single.upd \
       --kernel out/cuimage-test.bin --rootfs out/rootfs/rootfs.squashfs
   ```

2. Use the MAC address printed by `_recoverme` during the unlock: the 12 characters before `.cert`,
   already lowercase and without colons. It should match the MAC address on the unit's label, where
   it may be written in capitals or with separators. **Don't use `ethaddr` from `printenv`**: that is
   U-Boot's default, not this unit's address.

   If you didn't note it, stop every TFTP server and run `_recoverme` again. With nothing to download
   it gives up before writing anything, after printing the filename. The messages `No partition table`
   and `MDP2 is not blank` are normal.

3. Stop the unlock server with Ctrl-C. Serve the update, with that MAC address last on the line. The
   loader asks for a certificate file with that name; the script serves a placeholder, which the
   RAM-patched loader accepts:

   ```
   sudo tools/bench/serve-tftp.sh --flash -i <your-ethernet-interface> 000e58xxxxxx
   ```

4. **From here there is no way back to the stock firmware.** Without resetting (which would remove
   the RAM patches), at the `=>` prompt run recovery again, this time with the install server running:

   ```
   _recoverme
   ```

   The loader fetches the two files and erases and writes the partitions (the `E` and `P`
   progress characters), then boots. The boot is as quiet as in the RAM boot, and ends with a `login:` prompt on
   the console. **Don't power it off while it writes.** If it's
   interrupted, power on, stop autoboot, repeat the RAM unlock in section 3, and run `_recoverme` again.

5. Stop the server (Ctrl-C) once the unit boots Linux. It removes the update file, so a
   later power cycle can't install it again. If the unit goes back into the recovery
   instead of booting (it fetches the files again), stop the server: the written images
   didn't boot, and the loader is retrying.

## 5. First boot

The unit now boots this firmware by itself. It answers on both Ethernet jacks at
**169.254.1.1** (link-local) and asks your DHCP server for an address too. Stopping `serve-tftp.sh` took away the
PC's address on that cable, so give it one again:

```
sudo ip addr add 169.254.2.2/16 dev <your-ethernet-interface>
ssh root@169.254.1.1         # password: wembley
```

If you have converted another unit before, `ssh` refuses because the host key differs: see `HostKeyAlias` under
[Updates](#updates).

Then, first:

1. **Back up the factory area** (NAND blocks 0-15) to your PC:

   ```
   ssh root@169.254.1.1 cat /dev/mtd0 > my-unit-mtd0.bin
   ssh root@169.254.1.1 sha256sum /dev/mtd0
   sha256sum my-unit-mtd0.bin
   ```

   The two checksums must be the same, and the file at least 262144 bytes (more if the unit has bad blocks
   there). It holds your unit's certificate, so don't publish it. It has this firmware's partition table in
   place of stock's, and not the chip's spare bytes, so it isn't enough to program a new NAND chip.

2. **Check `/data`:** `mount | grep /data` should show a JFFS2 mount. On a newly converted
   unit it may hold stock's leftover files, which do no harm; the kernel log shows warnings
   about an older JFFS2 format in part of it. If `/data` isn't
   mounted, the unit still runs, with default settings that don't survive a reboot; please
   report it.

3. Set your own password and install your SSH key:
   [Passwords and SSH keys](configure.md#passwords-and-ssh-keys).

4. Configure the unit: [configure.md](configure.md).

## Updates

From now on, updates go over the network, started over SSH, which needs your key on the unit (the maintenance tool
doesn't use passwords). The unit keeps running while the new images are streamed in, and only
the flash blocks that differ are written:

```
out/manager/wembley-manager-cli compare --host root@<unit> --kernel out/cuimage-test.bin --rootfs out/rootfs/rootfs.squashfs
out/manager/wembley-manager-cli flash --yes --host root@<unit> --kernel out/cuimage-test.bin --rootfs out/rootfs/rootfs.squashfs
```

The images themselves travel unencrypted, so update over a direct cable or a network you trust.

`compare` writes nothing. It also shows the bad blocks in the slots and how many spare blocks
remain before `/data`. Both check the unit's SSH host key against `known_hosts` (saved on first
use), so an update can't go to another unit that took the same address. Every converted unit
answers on 169.254.1.1, so give each its own `~/.ssh/config` entry for the bench, e.g.
`Host unit2` with `HostName 169.254.1.1` and `HostKeyAlias unit2`, and use `--host root@unit2`.
`--ram-booted` skips the check, for a RAM-booted unit, which makes a new key at every boot. `flash` refuses a kernel without the safe initramfs (see
[building.md](building.md)), writes the root filesystem first and the kernel last, and
reboots the unit. A block that fails to write is marked bad, and the rest of the slots move
past it the way the boot loader will read them. With several units, try a new build on one you can reach by serial
before updating the rest.

If an update is interrupted and the unit doesn't come back, the serial console still
works: repeat the RAM unlock in section 3, then reinstall with `_recoverme` (section 4). A RAM boot
also needs the unlock after each reset and helps only if the root filesystem in NAND is whole, since
the kernel takes it from there. `/data` survives both.

## Going back to stock

The NOR was never changed, so its stock boot loader is already intact. There is no tested way to put
the stock firmware back into NAND: that needs a full NAND image of the unit from before the
conversion, which means reading the NAND chip off the board. The unit's factory data in NAND blocks
0-15 is still there, but the partition table in block 1 is this firmware's.
