# Flash layout and formats

How the boot loader finds the firmware, and what this firmware writes where. The formats are the
stock loader's, worked out from its code.

## NAND

ST NAND256W3A: 2048 blocks of 16 KB, each 32 pages of 512 bytes plus 16 spare (OOB) bytes. One-bit
Hamming error correction in software. The bytes are where stock has them, but stock computed the parity
differently, so most pages it wrote fail Linux's check.

| Blocks    | Partition            | Contents                                                                                                      |
| --------- | -------------------- | ------------------------------------------------------------------------------------------------------------- |
| 0-15      | mtd0 `loader-diags`  | the unit's identity, certificate and MAC address, and the partition table. **Only the table is ever written** |
| 16-319    | mtd1 `kernel`        | 4.75 MiB: boot wrapper, Linux and device tree                                                                 |
| 320-991   | mtd2 `rootfs`        | 10.5 MiB, squashfs                                                                                            |
| 992-1023  | mtd2, after the slot | spare, shared by the kernel and root filesystem: replaces bad blocks in either                                |
| 1024-2046 | mtd3 `data`          | `/data`, JFFS2: settings and SSH keys                                                                         |
| 2047      | none                 | unused                                                                                                        |

mtd4 `rootfs-slot` is the root file system's 672 blocks without the bad ones. Linux mounts its root
from it.

Blocks 0-15 are different on every unit and can't be recreated. The exception is the partition table in
block 1, which the recovery command rewrites.

## Bad blocks

The loader numbers only the good blocks, from the start of the chip. A bad block therefore moves
everything after it up by one. It treats a block as bad when OOB byte 5 isn't `FF` in the first or second page.

The kernel reads the partition table and places its partitions the same way. The 32 spare blocks absorb the
shift, so up to 32 bad blocks below `/data` are survivable. `/data` stays in place.
The loader accepts at most 40 separate runs of good blocks.

## Partition table

512 bytes in good block 1, big-endian: the magic `65 35 03 e4`, then 12-byte entries. Each entry
holds the *previous* entry's length, its own type, and its first block. An entry of type 0 ends the table. The first entry has no previous one: its
length field must be 1, or the loader doesn't skip bad blocks.

| Type   | Meaning                             |
| ------ | ----------------------------------- |
| `0x01` | loader                              |
| `0x10` | kernel                              |
| `0x11` | root file system                    |
| `0x12` | data                                |
| `0x40` | JFFS2; erased by every stock update |

`/data` is deliberately not in the table.

## Slots

The loader marks each page it writes in the OOB area:

| OOB bytes | Contents                                                                |
| --------- | ----------------------------------------------------------------------- |
| 8-9       | `19 74`; swapped, `74 19`, on the slot's last page                      |
| 10-11     | a generation number, little-endian, not zero                            |
| 12-15     | the page's position in the slot, little-endian, counted over good pages |

A slot whose marks aren't complete doesn't boot, and the kernel's and root filesystem's generation must be the
same.

The loader copies the kernel slot to `0x00400000` and jumps there. It checks no signature on it.

## Update files

`_recoverme` fetches `sonos-1-16-3-0.9.upd` over TFTP from 169.254.2.2. The file is a chain of records:

| Offset | Size | Contents                                   |
| ------ | ---- | ------------------------------------------ |
| 0      | 4    | magic `49 7f 16 35`                        |
| 4      | 2    | type, little-endian                        |
| 6      | 2    | unused                                     |
| 8      | 4    | distance to the next record, little-endian |
| 12     | 4    | zero                                       |
| 16     |      | the contents                               |

| Type | Contents                                                 |
| ---- | -------------------------------------------------------- |
| 1    | version                                                  |
| 10   | partition table, as little-endian words                  |
| 6    | kernel, written to every kernel slot                     |
| 4    | root file system, written to every root file system slot |

`wembley-manager-cli make-upd` builds one, and `tools/manager/core/upd.cpp` holds the details.
