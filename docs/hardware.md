# Hardware

What is known about the Sonos Connect:Amp gen 1 (model ZP120, board name "Wembley"), as used
by this firmware. The facts come from the boards themselves, from measurements on running
units, and from how the stock firmware uses each pin. There is no schematic. Where a fact is
inferred or unknown, it says so.

## Related models

The stock firmware image on this unit is shared by three products. Every unit has two internal Sonos numbers in
its factory data, a model and a submodel. The ZP120 is model 16, submodel 3. The stock audio driver runs only on
models 16 and 17, and the submodel tells it which product it is on. It isn't known what model 17 is.

| Submodel | Name in the stock driver | Product                   |
| -------- | ------------------------ | ------------------------- |
| 3        | WEMBLEY                  | Connect:Amp gen 1 (ZP120) |
| 4        | ZPS5                     | Play:5 gen 1              |
| 5        | EDEN                     | Connect gen 1             |

This comes from the stock audio driver and Wi-Fi setup program, not from testing those products. The older
ZP100 is not among them: the driver refuses any other model.

**This firmware is for the ZP120 only.** The three share a firmware image, but not the same hardware: the
driver uses other pins and another codec (a CS44800 at I2C address `0x4c`) for the Play:5, for example. Nobody has tried this firmware on a Play:5 or a Connect, and the tools don't check which product a dump or an image
is for. The shared image does suggest that a port could reuse much of the work, starting with the processor, boot
loader and flash formats, but that is untested.

## Main parts

| Part          | What it is                       | Notes                                                               |
| ------------- | -------------------------------- | ------------------------------------------------------------------- |
| Processor     | Freescale MPC8247VRPIEA          | PowerQUICC II, G2_LE core, big-endian PowerPC, 516-ball BGA         |
| RAM           | 2 x ISSI IS42S16800D-7TL         | 32 MB SDRAM on the 60x bus                                          |
| NOR flash     | EON EN29LV010 or EN29LV512       | TSOP-32, 128 or 64 KB, holds U-Boot ([nor-flash.md](nor-flash.md))  |
| NAND flash    | ST NAND256W3A2BN6                | TSOP-48, 32 MB, holds the rest ([flash-layout.md](flash-layout.md)) |
| Audio codec   | AKM AK4626A                      | 2-channel ADC, 6-channel DAC, LQFP-44                               |
| Amplifier     | Tripath TC2001                   | class-T controller with an external output stage, on its own board  |
| Power supply  | MC34067P                         | switching controller, on its own board                              |
| Fault sensing | LM339A                           | comparators on the power supply board                               |
| Wi-Fi         | Atheros AR5416 with AR2133 radio | mini-PCI card, 2.4 GHz 802.11n                                      |

The reference manual for the processor is NXP's *MPC8272 PowerQUICC II Family Reference
Manual* (MPC8272RM). The MPC8247 has no encryption engine, USB or ATM.

Both flash chips are on the back of the main board.

## Clocks

| Clock                       | Frequency                                     |
| --------------------------- | --------------------------------------------- |
| Core                        | 300 MHz                                       |
| CPM (communications engine) | 200 MHz                                       |
| 60x bus                     | 100 MHz                                       |
| Timebase                    | 25 MHz                                        |
| Baud-rate generators        | 25 MHz                                        |
| PCI                         | 33.3 MHz                                      |
| Audio, on CLK5              | 11.2896 MHz, adjustable (see [Audio](#audio)) |

## Memory map

| Address      | What                                                        |
| ------------ | ----------------------------------------------------------- |
| `0x00000000` | RAM, 32 MB; U-Boot loads the kernel at `0x00400000`         |
| `0x80000000` | PCI memory, prefetchable, 512 MB                            |
| `0xA0000000` | PCI memory, 512 MB                                          |
| `0xF0000000` | internal registers (IMMR)                                   |
| `0xF6000000` | PCI I/O, 32 MB                                              |
| `0xF8000000` | NAND data latch, 8 bits wide (chip select 2)                |
| `0xFF800000` | boot window (chip select 0); the NOR starts at `0xFFF00000` |

## Interrupts

Numbers are the CPM2 interrupt controller's vectors, as a device tree uses them. This firmware doesn't use 23
and 55.

| Vector | Source                                               |
| ------ | ---------------------------------------------------- |
| 1      | I2C                                                  |
| 5      | SMC2, the serial console                             |
| 19     | IRQ1 pin: INTA# of the mini-PCI slot, active low     |
| 23     | IRQ5 pin: `uv14`, low amplifier supply, falling edge |
| 32     | FCC1, Ethernet                                       |
| 33     | FCC2, Ethernet                                       |
| 43     | SCC4, audio                                          |
| 55     | PC10, amplifier temperature warning                  |

## GPIO and peripheral pins

The processor has four ports, A to D. Pins are numbered as in the manual, where pin *n* is bit
*31 - n* of the port's registers. Directions are seen from the processor, on this firmware. "Low" or
"high" in the notes is the level on the pin.

### Port A

| Pin  | Signal     | Direction | Notes                                                                        |
| ---- | ---------- | --------- | ---------------------------------------------------------------------------- |
| PA8  | SMC2 RXD   | in        | serial console                                                               |
| PA9  | SMC2 TXD   | out       | serial console                                                               |
| PA10 | Green LED  | out       | in the mute button; low = lit                                                |
| PA11 | Codec PDN  | out       | low = codec in reset                                                         |
| PA12 | Red LED    | out       | status light; low = lit                                                      |
| PA13 | Amber LED  | out       | status light; low = lit                                                      |
| PA14 | FCC1 RXD3  | in        | Ethernet, eth0                                                               |
| PA15 | FCC1 RXD2  | in        | Ethernet, eth0                                                               |
| PA16 | FCC1 RXD1  | in        | Ethernet, eth0                                                               |
| PA17 | FCC1 RXD0  | in        | Ethernet, eth0                                                               |
| PA18 | FCC1 TXD0  | out       | Ethernet, eth0                                                               |
| PA19 | FCC1 TXD1  | out       | Ethernet, eth0                                                               |
| PA20 | FCC1 TXD2  | out       | Ethernet, eth0                                                               |
| PA21 | FCC1 TXD3  | out       | Ethernet, eth0                                                               |
| PA22 | NAND CLE   | out       | command latch, active high                                                   |
| PA23 | NAND ALE   | out       | address latch, active high                                                   |
| PA24 | unknown    | out       | U-Boot leaves it low; nothing uses it                                        |
| PA25 | `uv36`     | in        | 36 V rail too low; low = fault. U-Boot leaves it an output: make it an input |
| PA26 | FCC1 RX_ER | in        | Ethernet, eth0                                                               |
| PA27 | FCC1 RX_DV | in        | Ethernet, eth0                                                               |
| PA28 | FCC1 TX_EN | out       | Ethernet, eth0                                                               |
| PA29 | FCC1 TX_ER | out       | Ethernet, eth0                                                               |
| PA30 | FCC1 CRS   | in        | Ethernet, eth0                                                               |
| PA31 | FCC1 COL   | in        | Ethernet, eth0                                                               |

### Port B

| Pin  | Signal     | Direction | Notes          |
| ---- | ---------- | --------- | -------------- |
| PB18 | FCC2 RXD3  | in        | Ethernet, eth1 |
| PB19 | FCC2 RXD2  | in        | Ethernet, eth1 |
| PB20 | FCC2 RXD1  | in        | Ethernet, eth1 |
| PB21 | FCC2 RXD0  | in        | Ethernet, eth1 |
| PB22 | FCC2 TXD0  | out       | Ethernet, eth1 |
| PB23 | FCC2 TXD1  | out       | Ethernet, eth1 |
| PB24 | FCC2 TXD2  | out       | Ethernet, eth1 |
| PB25 | FCC2 TXD3  | out       | Ethernet, eth1 |
| PB26 | FCC2 CRS   | in        | Ethernet, eth1 |
| PB27 | FCC2 COL   | in        | Ethernet, eth1 |
| PB28 | FCC2 RX_ER | in        | Ethernet, eth1 |
| PB29 | FCC2 TX_EN | out       | Ethernet, eth1 |
| PB30 | FCC2 RX_DV | in        | Ethernet, eth1 |
| PB31 | FCC2 TX_ER | out       | Ethernet, eth1 |

### Port C

| Pin  | Signal               | Direction | Notes                                                                  |
| ---- | -------------------- | --------- | ---------------------------------------------------------------------- |
| PC4  | SSEL4                | out       | PWM reference for the CPU2 temperature sensor                          |
| PC5  | SSEL3                | out       | PWM reference for the CPU temperature sensor                           |
| PC6  | SSEL2                | out       | PWM reference for the audio temperature sensor                         |
| PC7  | Volume down          | in        | button; low = pressed                                                  |
| PC8  | SSEL1                | out       | PWM that adjusts the audio clock. The manual calls SSEL1-4 L1ST1-L1ST4 |
| PC9  | `amp fault`          | in        | high = fault. This firmware only logs it                               |
| PC10 | `amp thermal warn`   | in        | high = warning. This firmware only logs it                             |
| PC11 | `psfault`            | in        | power supply fault; low = fault                                        |
| PC12 | Volume up            | in        | button; low = pressed                                                  |
| PC13 | `swdet`              | in        | subwoofer cable detect; high = present, going by stock's code          |
| PC14 | `linedet`            | in        | line-in detect; high = present, going by stock's code                  |
| PC15 | Mute                 | in        | button; low = pressed                                                  |
| PC16 | DC offset comparator | in        | stock drives it low, and reads it only during factory calibration      |
| PC17 | DC offset comparator | in        | as PC16, for the other channel                                         |
| PC18 | CLK14                | in        | FCC2 transmit clock                                                    |
| PC19 | CLK13                | in        | FCC2 receive clock                                                     |
| PC20 | `en36v`              | out       | 36 V amplifier rail; **high = on**                                     |
| PC21 | `psreset`            | out       | power supply fault reset; a 500 µs high pulse, otherwise low           |
| PC22 | CLK10                | in        | FCC1 transmit clock                                                    |
| PC23 | CLK9                 | in        | FCC1 receive clock                                                     |
| PC24 | BRG1 output          | out       | audio frame clock, 44.1 kHz                                            |
| PC25 | `amp mute`           | out       | **low = muted**, high = playing                                        |
| PC26 | `amp power`          | out       | amplifier output stage; **low = on**, high = off                       |
| PC27 | CLK5                 | in        | audio bit clock, 11.2896 MHz                                           |
| PC28 | NAND nCE             | out       | chip enable; low = selected                                            |
| PC29 | NAND R/nB            | in        | high = ready                                                           |

### Port D

| Pin  | Signal            | Direction | Notes                                                                      |
| ---- | ----------------- | --------- | -------------------------------------------------------------------------- |
| PD7  | unknown           | out       | U-Boot leaves it low; nothing uses it                                      |
| PD14 | I2C SCL           | out       | codec control bus, push-pull                                               |
| PD15 | I2C SDA           | in/out    | codec control bus, open drain                                              |
| PD16 | unknown           | out       | U-Boot leaves it low; nothing uses it                                      |
| PD17 | Audio temperature | in        | comparator, against PC6                                                    |
| PD18 | CPU2 temperature  | in        | comparator, against PC4                                                    |
| PD19 | CPU temperature   | in        | comparator, against PC5                                                    |
| PD20 | TDM frame sync    | in        | PC24, looped back on the board                                             |
| PD21 | TDM receive data  | in        | from the codec                                                             |
| PD22 | TDM transmit data | out       | to the codec; the direction bit stays "in", the serial interface drives it |
| PD23 | MDC for FCC1      | out       | Ethernet management clock; not used by this firmware                       |
| PD24 | MDIO              | in/out    | Ethernet management data for both ports; not used by this firmware         |
| PD25 | MDC for FCC2      | out       | Ethernet management clock; not used by this firmware                       |
| PD29 | `amp clipping`    | in        | high = clipping; not used by stock or this firmware                        |
| PD30 | White LED         | out       | status light; high = lit                                                   |
| PD31 | unknown           | out       | U-Boot leaves it high; nothing uses it                                     |

Pins not listed (PA0-PA7, PB4-PB17, PC0-PC3, PC30, PC31, PD0-PD6, PD8-PD13 and PD26-PD28, where the
package has them) are left as inputs by stock, U-Boot and this firmware, and have no known use.

**Don't toggle PC20, PC21, PC25 or PC26 by hand**: they switch the amplifier and its 36 V supply.
Leave the unknown outputs at the level U-Boot gives them.

## Serial console

A row of 4 through-holes next to the processor, with no connector fitted, reachable from both sides of the
board: 3.3 V, 38400 baud 8N1, on SMC2. The hole with square copper around it is 3.3 V from the unit: leave
it unconnected. The other three, with round copper, are ground, TX and RX.
[install.md](install.md#2-the-serial-console) says how to tell them apart.

A JTAG connector hasn't been identified.

## Audio

```
MPC8247 SCC4 --TDM--> AK4626A codec --analog--> TC2001 amplifier --> speakers
```

- **Format:** one 256-bit frame per sample: 8 slots of 32 bits. The first two are the left and right speakers (DAC1).
- **Clock:** 11.2896 MHz into CLK5. BRG1 divides it by 256 for the 44.1 kHz frame clock. The
  hardware has no other rate.
- **Clock adjustment:** the 11.2896 MHz source is adjustable by the PWM on PC8, in steps 0 to 256.
  Measured: 44,091.2 Hz at 0, 44,098.8 Hz at 128 and 44,106.4 Hz at 256, about 1.35 ppm a step.
- **Codec control:** I2C at address `0x10`, 100 kHz at most (this firmware uses 48.8 kHz). The codec can't be read back: a read is
  answered with NACK by design. It needs its audio clock running to leave power-down.
- **Codec outputs:** DAC1 feeds both speaker pairs. This firmware sends nothing to DAC2 and DAC3. In
  tests, neither drove the subwoofer output. Line-in is untested.

### Amplifier sequence

As this firmware does it (`tools/audio/amp_state.c`, `amp_exec.c`):

1. **Start:** 36 V on (PC20 high), wait 500 ms; output stage on (PC26 low) while muted, wait 2.5 s for the
   outputs to settle; check the fault inputs; unmute (PC25 high).
2. **Stop:** mute (PC25 low). If nothing plays for 120 s, stage off (PC26 high), then 36 V off
   (PC20 low).
3. **Fault:** mute, wait 30 ms, stage off, 36 V off.

While the 36 V is on, the inputs are checked every 100 ms: `psfault`, `uv36` from 500 ms after the rail comes on, and
the three temperatures. Above 80 °C the amplifier shuts down. It restarts once every sensor is below 65 °C, if something is still
playing. Any other
fault stays until it is cleared by hand (`play` in the amplifier's sysfs directory,
`/sys/devices/platform/wembley-amp-live/`) or by a reboot.

### What the protection doesn't cover

- **No real fault has been seen.** The over-temperature shutdown was tested on hardware only with the limits
  lowered to about 43 °C and nothing connected to the speaker terminals. 80 °C was never reached. The reaction to
  `psfault` and `uv36` is tested only in software.
- **A sensor can be wrong.** On one unit the CPU2 sensor reads far too low, about 18 °C. Such a sensor never
  triggers the shutdown, which then depends on the other two. The same goes for a sensor that never settles:
  `status` shows its temperature with a `?`. Compare the three on your unit with
  `wembley-manager-cli status`.
- **`uv14`, `amp fault` and `amp thermal warn` don't stop the amplifier.** Stock mutes on `uv14` and `amp fault`; this
  firmware ignores the first and only notes the other two in `/sys/devices/platform/wembley-amp-live/state`.
- What the fault inputs measure exactly, and the wiring between the pins and the amplifier chip, is not known.

### Temperature sensors

Each sensor is a comparator between the sensor's voltage and a PWM. The firmware moves the PWM's duty *n*
(0 to 256) one step every 100 ms until the comparator flips back and forth:

| Sensor | Comparator | PWM | Temperature in °C  |
| ------ | ---------- | --- | ------------------ |
| CPU    | PD19       | PC5 | 94.604 - 0.425 *n* |
| CPU2   | PD18       | PC4 | 96.891 - 0.432 *n* |
| Audio  | PD17       | PC6 | 96.501 - 0.431 *n* |

The names are stock's; where "CPU2" sits on the board is unknown.

## Ethernet

Two 100 Mbit/s ports with separate controllers: FCC1 is eth0 and FCC2 is eth1. **U-Boot's network works only
on FCC2's connector.** The PHYs didn't answer on the management pins, so the firmware assumes 100 Mbit/s full
duplex and can't tell whether a cable is connected.

| Port | Receive clock | Transmit clock |
| ---- | ------------- | -------------- |
| FCC1 | CLK9 (PC23)   | CLK10 (PC22)   |
| FCC2 | CLK13 (PC19)  | CLK14 (PC18)   |

U-Boot sets up only FCC2's clocks; the kernel must route FCC1's.

## Wi-Fi

The AR5416 sits in the mini-PCI slot, at vector 19, and works with Linux's `ath9k`. U-Boot leaves the
PCI bridge uninitialised, so the kernel has to set it up before scanning. The card's regulatory
setting is FCC, which allows 2.4 GHz channels 1-11 only. WPA3 needs encryption in software
(`ath9k.nohwcrypt=1`).

## MAC addresses

A unit has two sources of MAC addresses:

- **The factory data** in NAND block 0 holds the unit's own address.
- **The Wi-Fi card** has another one in its EEPROM, from the card's maker.

Stock doesn't normally use the card's address: both Ethernet ports use the factory address, and Wi-Fi uses the factory
address plus one. This firmware does the same, so all of a unit's addresses follow from one and don't
change if the card is replaced. Wi-Fi falls back to the card's own address only if the factory data can't
be read.
