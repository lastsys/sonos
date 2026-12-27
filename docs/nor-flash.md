# Reading and programming the NOR chip (legacy fallback)

> **This is the old conversion method and is probably obsolete.** Use the primary
> [TFTP RAM-unlock procedure](install.md) instead. It leaves the NOR untouched and needs no
> programmer or desoldering. The instructions below remain for recovery, research, and units where
> the software method fails.

U-Boot sits in a small parallel NOR flash in a **TSOP-32** package on the **back of the
main board**. The NAND flash is on the back too: it is the larger TSOP-48 chip, and is not the one to take
off. The old conversion changed 9 bytes in the NOR chip, once, which meant taking the chip off the
board. An in-circuit test clip was investigated as another possibility; see [Wanted: a clip](#wanted-a-clip).

## The chip

| Marking             | Size   |
| ------------------- | ------ |
| EON EN29LV010-70SCP | 128 KB |
| EON EN29LV512-70SCP | 64 KB  |

Units have one or the other. The contents are the same: U-Boot fills the first 64 KB, and the rest of
the larger chip is empty (`FF`).

> **Note: this is the smaller form factor.** The chip measures 8 x 14 mm including the pins. TSOP-32 also
> comes in 8 x 20 mm, and the more common TSOP-48 is 12 x 20 mm. "TSOP-32" alone therefore doesn't say
> whether an adapter or clip fits: check that it is made for 8 x 14 mm.

Both are **3.3 V** parts, 8 bits wide. Never select a 5 V type such as EN29F512 in the
programmer.

## What you need

- A programmer for 3.3 V parallel NOR. An XGecu T48 was used here.
- A TSOP-32 socket adapter for it, for the smaller 8 x 14 mm size. Adapters for 8 x 20 mm or for TSOP-48 don't
  fit.
- Tools and experience to desolder a TSOP-32 chip and solder it back.
- Optional: a spare EN29LV010, so that you can keep the original chip untouched as a backup. The chip is
  **no longer manufactured**, so you depend on leftover stock or used chips. Take care of the original.

## 1. Take the chip off

1. Read the [safety notes](install.md#safety). Unplug the unit, wait several minutes, and take the main board out. **Two of its screws are easy to miss**: they are hidden between
   the RCA connectors on the back of the unit. If the board doesn't come loose, look there before you use force.
2. Turn the board over. Find the smaller of the two flash chips, note where its pin 1 is, and desolder it.

## 2. Read it

1. Put the chip in the socket with pin 1 at the mark, level and centred, and close the clamp without
   pressing on the chip.
2. Select the chip in XgPro:

   | Chip      | Entry                              |
   | --------- | ---------------------------------- |
   | EN29LV010 | `EN29LV010 @TSOP32(ADP:Pin9 to 1)` |
   | EN29LV512 | `AT29LV512 @TSOP32(ADP:Pin9 to 1)` |

   XgPro has no entry for the EN29LV512; the Atmel one works. `ADP:Pin9 to 1` matches the
   socket adapter used here. Other adapters may need the plain `@TSOP32` entry, so try that if the pin check
   fails on several pins. If XgPro stops at the chip's ID, turn on "Ignore Device ID".
3. Run the pin check, then read the chip **twice** and compare the files:

   ```
   cmp read1.bin read2.bin
   ```

4. Check the dump with the maintenance tool ([building.md](building.md#maintenance-tool)):

   ```
   out/manager/wembley-manager-cli check-nor read1.bin
   ```

   It must say `stock (the tested build, unpatched)`. If it says `unknown`, clean the pins and read again. If two
   reads agree and it still says so, your unit has another build of the boot loader: **stop here**, solder the
   chip back unchanged, and please report what `strings read1.bin | grep U-Boot` prints.
5. Keep the dump under a name you will recognise, and copy it to a second place outside this PC. **It is the
   only way back to the stock boot loader.**

   ```
   cp read1.bin my-unit-nor.bin
   ```

If the read is wrong:

| What you see                                           | Likely cause                                                               |
| ------------------------------------------------------ | -------------------------------------------------------------------------- |
| Only `FF`, `FE`, `FB` and `FA`, in a repeating pattern | the chip isn't selected: a control pin has no contact                      |
| ID reads `FE FF`                                       | the same                                                                   |
| All `FF`                                               | the chip is one position off, or has no contact                            |
| The pin check names other pins each time               | dirty or bent pins: clean and reseat                                       |
| The pin check names the same pins for different chips  | the socket adapter itself: clean its contacts at those pins, or replace it |
| The two reads differ                                   | poor contact on an address or data pin                                     |

Every pin matters, so don't ignore the pin check. Pins folded under the body look seated but touch nothing.

## 3. Patch the dump

With the maintenance tool ([building.md](building.md#maintenance-tool)):

```
out/manager/wembley-manager-cli patch-nor my-unit-nor.bin patched.bin
```

It changes these 9 bytes, and refuses any other U-Boot build or a dump that is already patched:

| Offset   | From | To   | Effect                                                 |
| -------- | ---- | ---- | ------------------------------------------------------ |
| `0xae4c` | `41` | `4b` | `_recoverme` no longer compares the unit's certificate |
| `0xae4d` | `be` | `ff` | second byte of the same instruction                    |
| `0xf2ff` | `30` | `35` | `bootdelay` 0 becomes 5: five seconds to press a key   |
| `0xfb3f` | `00` | `01` | allows `reset` at the prompt                           |
| `0xfb57` | `00` | `01` | allows `go`                                            |
| `0xfb6f` | `00` | `01` | allows `tftpboot`                                      |
| `0xfb87` | `00` | `01` | allows `bootp`                                         |
| `0xfb9f` | `00` | `01` | allows `setenv`                                        |
| `0xfbb7` | `00` | `01` | allows `printenv`                                      |

Otherwise the unit boots as before, only 5 seconds later, and any key on the console stops it. There is no checksum over these bytes to update.

## 4. Program it

1. Erase the whole chip and program `patched.bin`, with the same device selected.
2. Run the programmer's verify, then read the chip back and check it:

   ```
   out/manager/wembley-manager-cli check-nor readback.bin --against patched.bin
   ```

   It should say `patched` and `identical` (or, for a 64 KB read of a 128 KB chip, that the first
   64 KB match).

A spare chip is programmed the same way. If your dump is 64 KB and the spare is a 128 KB EN29LV010, the check
says that it matches and that the rest of the larger chip is empty.

## 5. Put it back

Solder the chip back with pin 1 where it was, and check every pin for contact and for bridges before
power-on. Fit the serial console's header or wires while the board is out, and connect it before you plug the
unit in ([install.md](install.md#2-the-serial-console)): `U-Boot 1.1.1` and a countdown from 5
mean that it worked.

## Wanted: a clip

Desoldering was the hardest and riskiest step of the old conversion. A clip that grips the chip on
the board could replace it for this fallback: unplug the unit, clip on, read, program, verify. **No
suitable clip has been found or tried yet, and programming the chip on the board is untested.** It
is no longer needed for the primary software method, but if you try one for the fallback, please
report whether it works.

**What to look for**
- A test clip for **TSOP-32, 8 x 14 mm, 0.5 mm pitch**. Clips for the longer 8 x 20 mm
  TSOP-32, for TSOP-48 and for SOIC don't fit.
- Clips like this exist for other sizes: early Xbox modifications use them on that console's flash chip. They show
  that the method can work, and are a good place to start searching, but check the size.
- It has to grip pins on the two short, 8 mm ends of the body, where TSOP pins are.
- Room around the chip, on the back of the board: measure the distance to the nearest tall parts first.
- A cable or adapter that ends in the programmer's socket. Its wiring decides which XgPro entry it
  needs: the plain `@TSOP32` one or `@TSOP32(ADP:Pin9 to 1)`.

**What could go wrong**
- **Power:** the programmer's 3.3 V reaches the rest of the board through the chip's supply pin. It may not
  be able to supply it, and then the reads are wrong. Watch for an overcurrent warning, and stop if the
  voltage drops.
- **The processor:** it shares the address and data pins. Partly powered, it may drive them or
  start running. If so, it may have to be held in reset; where to reach its reset signal on the board is
  unknown.
- **Contact:** as with the socket, one bad pin gives a wrong dump that can look right.

**How to try it safely**
1. Work with the unit **unplugged from the mains**, and nothing else connected to it.
2. Check the contact from each clip wire to its pin with a multimeter, and that VCC and GND aren't
   shorted.
3. **Only read at first.** Read at least three times, reattaching the clip in between. All files must
   be identical, and `wembley-manager-cli check-nor` must call the dump `stock`.
4. Try programming only when reading is reliable, and preferably first on a board you can afford to lose.
   Have the tools for the soldering route at hand: if a write fails halfway, the unit won't start until the chip
   is programmed again.
5. Read back and check as in step 4 above before powering the unit.

**What to report:** the clip's make and model and, if it works, **where to get one**; the adapter and the programmer, the device entry
selected, whether the processor had to be held in reset, and the result of the repeated reads.
