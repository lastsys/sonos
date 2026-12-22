// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Sonos ZP120 (Wembley) support — MPC8272VR
 *
 * Copyright 2026 Stefan Larsson. GPL-2.0-or-later.
 *
 * Based on ep8248e.c and km82xx.c:
 * Copyright 2007 Freescale Semiconductor, Inc.
 * Author: Scott Wood <scottwood@freescale.com>
 * Copyright 2008-2011 DENX Software Engineering GmbH
 * Author: Heiko Schocher <hs@denx.de>
 *
 * Reference: arch/powerpc/platforms/82xx/ep8248e.c (PQII template) and the
 * removed-upstream mpc8272_ads.c (linux 6.1) — same SoC board file.
 *
 * Hardware notes (from the boards, the stock code and GPL nand_rincon.c):
 *   - Console: SMC2 on PA8/PA9 (stock CONFIG_SMC2_UART; BRG write to
 *     IMMR+0x119F4 = BRGC2; rs_table PROFF_SMC2=64, SIU_INT_SMC2=5).
 *     Baud is set by the kernel from bootargs: 38400, as U-Boot.
 *   - FCC1 = eth0, one RJ45 (PA14..21 + PA26..31, clocks PC23/PC22).
 *   - FCC2 = eth1, the other RJ45, the loader's TFTP port (PB18..31, clocks
 *     PC19/PC18). PA8/PA9 NOT part of FCC2 on MPC8272 (they are SMC2).
 *   - NAND: ALE=PA23, CLE=PA22, CE=PC28, RB=PC29 (GPL nand_rincon.c:132-139)
 *     — GPIO function (PAR cleared), NOT CPM primary mux.
 *   - SCC4 = audio TDM via SI2/TSA — pin mux set up by the audio DAI
 *     driver (snd-soc-cpm2-audio-dai.c programs its own clocks/pins from
 *     the stock audiodev.o sequence). We do NOT touch SCC4 pins here.
 *   - I2C: PD14 (SCL) and PD15 (SDA), secondary function.
 */

#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/delay.h>
#include <linux/fsl_devices.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/slab.h>

#include <asm/io.h>
#include <asm/cpm2.h>
#include <asm/machdep.h>
#include <asm/time.h>

#include <sysdev/fsl_soc.h>
#include <sysdev/cpm2_pic.h>

#include "pq2.h"

struct cpm_pin {
	int port, pin, flags;
};

/*
 * MPC8272 port numbering for cpm2_set_pin: 0=PA, 1=PB, 2=PC, 3=PD, 4=PE.
 * Pin assignments follow mpc8272_ads.c (same SoC) for FCC1/FCC2, plus
 * stock Sonos NAND GPIO pins. NAND ALE/CLE/CE/RB and any audio pins are
 * claimed by their own drivers as GPIO; cpm2_set_pin is only used for
 * the CPM-muxed peripherals here.
 */
static __initdata const struct cpm_pin wembley_pins[] = {
	/* SMC2 console (PA8/PA9) */
	{0,  8, CPM_PIN_INPUT  | CPM_PIN_PRIMARY},	/* PA8  = SMRXD2 */
	{0,  9, CPM_PIN_OUTPUT | CPM_PIN_PRIMARY},	/* PA9  = SMTXD2 */

	/*
	 * FCC2 = the wired ethernet. This block is copied from km82xx
	 * (MPC8247, same designer lineage) and VERIFIED against the
	 * stock loader's end state: GFMR2 = MODE_ENET, CMXFCR routes
	 * FCC2 RX=CLK13 / TX=CLK14 (both external, on PC19/PC18 as
	 * inputs), and the port dump shows PB18-31 all special-function
	 * with exactly these directions. The previous table here was
	 * the MPC8272ADS FCC1+FCC2 layout — wrong for this board (PC22
	 * is not MDC, PB31 is not MDC) and it
	 * stomped the working config after every boot.
	 */
	{1, 18, CPM_PIN_INPUT  | CPM_PIN_PRIMARY},	/* PB18 RxD[3] */
	{1, 19, CPM_PIN_INPUT  | CPM_PIN_PRIMARY},	/* PB19 RxD[2] */
	{1, 20, CPM_PIN_INPUT  | CPM_PIN_PRIMARY},	/* PB20 RxD[1] */
	{1, 21, CPM_PIN_INPUT  | CPM_PIN_PRIMARY},	/* PB21 RxD[0] */
	{1, 22, CPM_PIN_OUTPUT | CPM_PIN_PRIMARY},	/* PB22 TxD[0] */
	{1, 23, CPM_PIN_OUTPUT | CPM_PIN_PRIMARY},	/* PB23 TxD[1] */
	{1, 24, CPM_PIN_OUTPUT | CPM_PIN_PRIMARY},	/* PB24 TxD[2] */
	{1, 25, CPM_PIN_OUTPUT | CPM_PIN_PRIMARY},	/* PB25 TxD[3] */
	{1, 26, CPM_PIN_INPUT  | CPM_PIN_PRIMARY},	/* PB26 CRS */
	{1, 27, CPM_PIN_INPUT  | CPM_PIN_PRIMARY},	/* PB27 COL */
	{1, 28, CPM_PIN_INPUT  | CPM_PIN_PRIMARY},	/* PB28 (in) */
	{1, 29, CPM_PIN_OUTPUT | CPM_PIN_SECONDARY},	/* PB29 TX_EN-ish */
	{1, 30, CPM_PIN_INPUT  | CPM_PIN_PRIMARY},	/* PB30 RX_DV */
	{1, 31, CPM_PIN_OUTPUT | CPM_PIN_PRIMARY},	/* PB31 (out) */
	{2, 18, CPM_PIN_INPUT  | CPM_PIN_PRIMARY},	/* PC18 CLK14 = FCC2 TX_CLK */
	{2, 19, CPM_PIN_INPUT  | CPM_PIN_PRIMARY},	/* PC19 CLK13 = FCC2 RX_CLK */

	/*
	 * FCC1, from the stock kernel's FCC setup (0xc016cd34): PPARA |=
	 * 0x3FC3F, PDIRA outputs 0x3C0C, PSORA 0x3F. The loader leaves the
	 * same state. Pin functions per port A are not labelled here because
	 * they haven't been checked against the board.
	 */
	{0, 14, CPM_PIN_INPUT  | CPM_PIN_PRIMARY},
	{0, 15, CPM_PIN_INPUT  | CPM_PIN_PRIMARY},
	{0, 16, CPM_PIN_INPUT  | CPM_PIN_PRIMARY},
	{0, 17, CPM_PIN_INPUT  | CPM_PIN_PRIMARY},
	{0, 18, CPM_PIN_OUTPUT | CPM_PIN_PRIMARY},
	{0, 19, CPM_PIN_OUTPUT | CPM_PIN_PRIMARY},
	{0, 20, CPM_PIN_OUTPUT | CPM_PIN_PRIMARY},
	{0, 21, CPM_PIN_OUTPUT | CPM_PIN_PRIMARY},
	{0, 26, CPM_PIN_INPUT  | CPM_PIN_SECONDARY},
	{0, 27, CPM_PIN_INPUT  | CPM_PIN_SECONDARY},
	{0, 28, CPM_PIN_OUTPUT | CPM_PIN_SECONDARY},
	{0, 29, CPM_PIN_OUTPUT | CPM_PIN_SECONDARY},
	{0, 30, CPM_PIN_INPUT  | CPM_PIN_SECONDARY},
	{0, 31, CPM_PIN_INPUT  | CPM_PIN_SECONDARY},
	{2, 22, CPM_PIN_INPUT  | CPM_PIN_PRIMARY},	/* PC22 CLK10 = FCC1 TX_CLK */
	{2, 23, CPM_PIN_INPUT  | CPM_PIN_PRIMARY},	/* PC23 CLK9  = FCC1 RX_CLK */

	/*
	 * TDM_A2 audio transport — verified against the live bootloader
	 * dump (PAR=1, DIR, SOR per port C/D) and the MPC8247 pin tables:
	 *   PC27 = CLK5 input  (11.2896 MHz -> BRG1 input)
	 *   PC24 = BRG1:BRGO output (44.1 kHz frame sync -> codec LRCK,
	 *          looped on the PCB to PD20/L1RSYNCA2)
	 *   PD20 = TDM_A2 L1RSYNC (input), PD21 = L1RXD, PD22 = L1TXD
	 * (dedicated function pins; the bootloader leaves all three
	 * PDIR=0 inputs and the SI drives L1TXD regardless).
	 */
	{2, 27, CPM_PIN_INPUT  | CPM_PIN_PRIMARY},	/* PC27 CLK5 */
	{2, 24, CPM_PIN_OUTPUT | CPM_PIN_PRIMARY},	/* PC24 BRG1:BRGO */
	{3, 20, CPM_PIN_INPUT  | CPM_PIN_SECONDARY},	/* PD20 L1RSYNCA2 */
	{3, 21, CPM_PIN_INPUT  | CPM_PIN_SECONDARY},	/* PD21 L1RXDA2 */
	{3, 22, CPM_PIN_INPUT  | CPM_PIN_SECONDARY},	/* PD22 L1TXDA2 */

	/*
	 * PA25 = uv36, the 36 V undervoltage sense: a GPIO input, as the stock
	 * audio module's init makes it on model 16 submodel 3 (
	 * docs/hardware.md). The loader leaves it an output driven low,
	 * which would drive against the sense line. The other amp pins already
	 * match stock as the loader leaves them.
	 */
	{0, 25, CPM_PIN_INPUT  | CPM_PIN_GPIO},

	/* PA10-PA13 are left as the loader set them. PA11 is the codec's PDN
	 * and PA12/PA13 the red and amber LEDs, PA10 the mute button's
	 * green one: owned via the DTS. */
};

static void __init wembley_init_ioports(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(wembley_pins); i++) {
		const struct cpm_pin *pin = &wembley_pins[i];
		cpm2_set_pin(pin->port, pin->pin, pin->flags);
	}

	/* Clock routing — verified against the loader's CMXFCR
	 * (0x00250000): FCC2 RX=CLK13, TX=CLK14, both external. The loader
	 * leaves FCC1 unrouted; the stock kernel routes it RX=CLK9, TX=CLK10
	 * (0x25000000), and eth0 can't transmit without that.
	 * SMC2 console on BRG2 (the loader's BRGC2 selection). The SCC4
	 * audio clocks come from the audio DAI driver (CLK5), leave alone.
	 */
	cpm2_smc_clk_setup(CPM_CLK_SMC2, CPM_BRG2);
	cpm2_clk_setup(CPM_CLK_FCC2, CPM_CLK13, CPM_CLK_RX);
	cpm2_clk_setup(CPM_CLK_FCC2, CPM_CLK14, CPM_CLK_TX);
	cpm2_clk_setup(CPM_CLK_FCC1, CPM_CLK9, CPM_CLK_RX);
	cpm2_clk_setup(CPM_CLK_FCC1, CPM_CLK10, CPM_CLK_TX);
}

static void __init wembley_pic_init(void)
{
	struct device_node *np;

	np = of_find_compatible_node(NULL, NULL, "fsl,cpm2-pic");
	if (!np) {
		pr_err("wembley: cpm2-pic device tree node not found\n");
		return;
	}

	cpm2_pic_init(np);
	of_node_put(np);
}

/*
 * The 2003-era U-Boot leaves the CPM communication channels running when
 * it jumps away (it never cleans up after TFTP). On a live network the
 * FCC2 receiver keeps taking broadcast packets into the firmware-era BD
 * rings, latching CPIC pending bits at higher priority than the SMC:
 * SIPNR saturates, the SMC2 request never wins arbitration, and the
 * console never receives a keystroke (the 'RX dead' bug). Disable every
 * channel and ack all events; each driver re-enables its own channel
 * with clean state at probe.
 */
static void __init wm_quiesce_cpm_channels(void)
{
	int i;

	for (i = 0; i < 4; i++) {
		scc_t __iomem *sccp = &cpm2_immr->im_scc[i];
		clrbits32(&sccp->scc_gsmrl, SCC_GSMRL_ENR | SCC_GSMRL_ENT);
		out_be16(&sccp->scc_scce, 0xffff);
	}
	for (i = 0; i < 3; i++) {
		fcc_t __iomem *fccp = &cpm2_immr->im_fcc[i];
		clrbits32(&fccp->fcc_gfmr, FCC_GFMR_ENR | FCC_GFMR_ENT);
		out_be16(&fccp->fcc_fcce, 0xffff);
	}
	out_be32(&cpm2_immr->im_intctl.ic_sipnrh, 0xffffffff);
	out_be32(&cpm2_immr->im_intctl.ic_sipnrl, 0xffffffff);
}

/*
 * CPM-II I2C pin mux.  The mainline i2c-cpm driver does not assign the pads;
 * the stock audiodev.o does it in i2c_device_init with
 * m8260_port_set(3, 15, 0x161) for SDA and (3, 14, 0x162) for SCL:
 * PPAR=1 (dedicated I2C function), PSOR=1, PDIR=0 (peripheral drives),
 * PODR=1 for open-drain SDA / 0 for SCL. This establishes the peripheral
 * routing; it does not explain the earlier INIT_TRX timeout or prove
 * that an external device is powered and responding.
 */
static void __init wembley_i2c_pinmux(void)
{
	/* CPM2 port registers are MSB-first: pin N = bit (31 - N). */
	u32 mask = (1u << (31 - 14)) | (1u << (31 - 15));
	u32 *dir  = &cpm2_immr->im_ioport.iop_pdird;
	u32 *par  = &cpm2_immr->im_ioport.iop_ppard;
	u32 *sor  = &cpm2_immr->im_ioport.iop_psord;
	u32 *odr  = &cpm2_immr->im_ioport.iop_podrd;

	/*
	 * Route PD14/15 to the CPM-II I2C peripheral, exactly as the stock
	 * i2c_device_init does: PPAR=1 and PSOR=1 for both pins, PDIR=0 so
	 * the peripheral drives them, SDA (PD15) open-drain, SCL (PD14)
	 * push-pull. GPIO bit-banging instead requires clearing PPAR/PSOR.
	 */
	out_be32(dir, in_be32(dir) & ~mask);
	out_be32(par, in_be32(par) | mask);
	out_be32(sor, in_be32(sor) | mask);
	out_be32(odr, (in_be32(odr) & ~(1u << (31 - 14))) |
		      (1u << (31 - 15)));
}

/*
 * G2 (MPC8272) PCI bridge bring-up.
 *
 * The stock loader never touches the PCI block (its NOR image has no
 * reference to 0x108xx/0x10028 at all), and the generic pq2 code only
 * installs the indirect config accessors.  The stock 2.4 kernel did the
 * full init itself; this is that sequence, decoded instruction by
 * instruction from the stock kernel (0xc0164f94):
 *
 *   EMR = 0x00000ff7	all error reporting except ESR[NO_RSP] (bit 3)
 *   ESR = 0x00001fff	clear latched state
 *   GCR = 0x00000001	deassert PCI_RST (the loader leaves it low)
 *   <wait Trhfa>
 *   PCIBR0/PCIMSK0	1 GiB 60x->PCI window at 0x80000000
 *   ATU 0/1/2		prefetch / non-prefetch memory + I/O
 *   PITAR0/PIBAR0	PCI masters (WLAN DMA) -> local RAM
 *   command register	memory space + bus master
 *   ACR/ALRH		park the 60x bus on PCI
 *
 * The EMR bit is the critical one: with the reset values every config
 * read from an empty slot (master abort, ESR[NO_RSP]) is a *machine
 * check*, a panic in __indirect_read_config.
 * The stock kernel re-enables EMR[NO_RSP] only after enumeration, in
 * pcibios_after_init() ("Did post-init PCI EMR/ESR reset").
 *
 * All PCI-block registers are little-endian (RM 9.11.2.27), hence the
 * out_le32()/in_le16() accessors; PCIBR/PCIMSK and the SIU ACR/ALRH are
 * ordinary big-endian SIU registers.
 */
static void __init wembley_pci_hw_init(void)
{
	phys_addr_t immr = get_immrbase();
	void __iomem *siu;
	u16 cmd;

	siu = ioremap(immr + 0x10000, 0x2000);
	if (!siu) {
		pr_err("wembley: cannot map SIU/PCI registers, PCI disabled\n");
		return;
	}

	/* 60x bus arbitration: park on the core, core highest priority,
	 * while the bridge is programmed (stock 0x61207893). */
	out_be32(siu + 0x002c, 0x61207893);	/* ALRH */
	out_8(siu + 0x0028, 0x06);		/* ACR: park on core */

	/* CPU view of PCI space: 1 GiB of memory at 0x80000000 covers
	 * both ATU memory windows; 32 MiB of I/O at 0xf6000000. */
	out_be32(siu + 0x01ac, 0x80000000 | 1);	/* PCIBR0 */
	out_be32(siu + 0x01c4, 0xc0000000);	/* PCIMSK0: 1 GiB */
	out_be32(siu + 0x01b0, 0xf6000000 | 1);	/* PCIBR1 */
	out_be32(siu + 0x01c8, 0xfe000000);	/* PCIMSK1: 32 MiB */

	/* Disable only the no-response (master abort) report; a config
	 * read of an empty slot must not become a machine check. */
	out_le32(siu + 0x0888, 0x00000ff7);	/* EMR */
	out_le32(siu + 0x0884, 0x00001fff);	/* ESR, write-1-to-clear */

	/* Deassert PCI_RST, then wait Trhfa (2^25 PCI clocks = ~1.0 s
	 * at 33 MHz; the stock waits ~15 s, 1.1 s is the RM minimum). */
	out_le32(siu + 0x0880, 0x00000001);	/* PCI_GCR: SPRST */
	mdelay(1100);

	/* Outbound ATU (values as the register sees them):
	 *   0: prefetchable, 512 MiB at PCI 0x80000000 -> CPU 0x80000000
	 *   1: non-prefetch, 512 MiB at PCI 0xa0000000 -> CPU 0xa0000000
	 *   2: I/O,          32 MiB at PCI 0x00000000 -> CPU 0xf6000000
	 */
	out_le32(siu + 0x0800, 0x80000000 >> 12);		/* POTAR0 */
	out_le32(siu + 0x0808, 0x80000000 >> 12);		/* POBAR0 */
	out_le32(siu + 0x0810, 0xa0000000 |
		 ((~0x1fffffffu) >> 12));			/* POCMR0 */
	out_le32(siu + 0x0818, 0xa0000000 >> 12);		/* POTAR1 */
	out_le32(siu + 0x0820, 0xa0000000 >> 12);		/* POBAR1 */
	out_le32(siu + 0x0828, 0x80000000 |
		 ((~0x1fffffffu) >> 12));			/* POCMR1 */
	out_le32(siu + 0x0830, 0x00000000);			/* POTAR2 */
	out_le32(siu + 0x0838, 0xf6000000 >> 12);		/* POBAR2 */
	out_le32(siu + 0x0840, 0xc0000000 |
		 ((~0x01ffffffu) >> 12));			/* POCMR2 */

	/* Inbound: PCI masters see local RAM at PCI address 0. */
	out_le32(siu + 0x08e8, 0);			/* PITAR0 */
	out_le32(siu + 0x08f0, 0);			/* PIBAR0 */
	out_le32(siu + 0x08f8, 0xa0000000 |
		 ((~0x01ffffffu) >> 12));		/* PICMR0 */

	/* Host bridge command register: memory space + bus master. */
	out_le32(siu + 0x0900, 0x80000004);	/* CFG_ADDR: bus 0/dev 0/reg 4 */
	cmd = in_le16(siu + 0x0904);		/* CFG_DATA: command */
	out_le16(siu + 0x0904, cmd | 0x0006);

	/* Done: park the 60x bus on PCI, PCI lowest arbitration
	 * priority (stock 0x01236745 / ACR=3). */
	out_be32(siu + 0x002c, 0x01236745);	/* ALRH */
	out_8(siu + 0x0028, 0x03);		/* ACR: park on PCI */

	/* The WLAN's INTA# is on IRQ1.  SIEXR[EDI1] = 0 selects "low
	 * assertion" (level), 1 would select edge.  The stock kernel
	 * does the same for its PCI IRQ, so the level is sampled even
	 * if the card asserted while the line was still masked. */
	clrbits32(&cpm2_immr->im_intctl.ic_siexr, 1u << 14);

	iounmap(siu);

	pr_info("wembley: PCI bridge up (mem 0x80000000+1G, io 0xf6000000+32M)\n");
}

static void __init wembley_discover_phbs(void)
{
	wembley_pci_hw_init();
	pq2_init_pci();
}

static void __init wembley_setup_arch(void)
{
	cpm2_reset();
	wm_quiesce_cpm_channels();
	wembley_i2c_pinmux();

	/* erratum SIU18: disable PLDP (snoop CPM DMA) — see ep8248e */
	clrbits32(&cpm2_immr->im_siu_conf.siu_82xx.sc_bcr,
		  MPC82XX_BCR_PLDP);

	wembley_init_ioports();
}

static const struct of_device_id of_bus_ids[] __initconst = {
	{ .compatible = "simple-bus", },
	{},
};

static int __init wembley_platform_init(void)
{
	/*
	 * of_platform_default_populate instead of the legacy
	 * of_platform_bus_probe(of_bus_ids): the legacy probe only descends
	 * into "simple-bus" nodes, which left the boot-NOR (cfi-flash, at
	 * the tree root) unpopulated — no /dev/mtd for it. The modern
	 * populate walks everything with a registered driver.
	 */
	of_platform_default_populate(NULL, NULL, NULL);
	return 0;
}

machine_device_initcall(wembley, wembley_platform_init);

define_machine(wembley)
{
	.name		= "Sonos ZP120 (Wembley)",
	.compatible	= "sonos,wembley",
	.setup_arch	= wembley_setup_arch,
	.discover_phbs	= wembley_discover_phbs,	/* G2 bridge init, for the AR5416 (ath9k) */
	.init_IRQ	= wembley_pic_init,
	.get_irq	= cpm2_get_irq,
	.restart	= pq2_restart,
	.progress	= NULL,	/* no UDBG console on ZP120 */
};
