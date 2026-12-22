/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * cpm2-audio-dai.h — CPM2 SCC TDM audio DAI (fsl,cpm2-audio)
 *
 * Hardware (decoded from the stock Sonos audiodev.o and verified
 * against the MPC8247 RM + live bootloader state — see
 * docs/hardware.md):
 *
 *   SCC4 (param RAM immr+0x8300, regs immr+0x11A60) runs in TOTALLY
 *   TRANSPARENT mode — selected by GSMR_H[TTX,TRX], not by
 *   GSMR_L[MODE] — routed to the SI2 TDM_A2 via CMXSCR[SC4], clocked
 *   at 11.2896 MHz (CLK5) with a 44.1 kHz frame sync (BRG1 = CLK5/256,
 *   out on PC24, looped to L1RSYNCA2).
 *
 *   The SI2 route table routes 8 bytes per frame to SCC4: the AK4626A
 *   DAC1 L/R slots of the 256-bit TDM frame. The DAI presents only
 *   the fixed 44.1 kHz hardware rate to ALSA (measured: 44,099 Hz at the default clock trim).
 */

#ifndef _CPM2_AUDIO_DAI_H
#define _CPM2_AUDIO_DAI_H

#include <linux/kernel.h>

/* ------------------------------------------------------------------ */
/* MPC8272-family CPM register offsets (immap_cpm2.h / MPC8272RM)      */
/* ------------------------------------------------------------------ */

#define CPM2_BRG1			0x119F0
#define CPM2_BRG3			0x119F8
#define CPM2_SCC4_BASE			0x11A60
#define CPM2_CMXSI2CR			0x11B02	/* SI2 clock route */
#define CPM2_CMXSCR			0x11B08
#define CPM2_SI2AMR			0x11B40	/* TDM_A2 mode */
#define CPM2_SI2BMR			0x11B42	/* TDM_B2 mode (unused) */
#define CPM2_SI2GMR			0x11B48	/* SI2 global (ENA bit) */
#define CPM2_SI2CMDR			0x11B4A	/* shadow RAM switch commands */
#define CPM2_SI2STR			0x11B4C	/* which RAM is in use */
#define CPM2_SI2RSR			0x11B4E	/* shadow bank setup */
#define SI2_CSRTA			0x40	/* CMDR: switch TDM-a TX RAM;
						 * STR: TDM-a TX runs the shadow */
#define CPM2_SI2RAM_TX_SHADOW		0x12900	/* stock's TDM-a TX shadow half */
#define CPM2_PDATD			0x10D70	/* port D data (sensor comparators) */

/* SI2 route RAM entries (16-bit each).  Stock writes its working
 * route at 0x12C00; the family RM calls 0x12800 "SI2TxRAM" and
 * 0x12C00 "SI2RxRAM" — the driver writes both. */
#define CPM2_SI2_RAM_BASE		0x12C00
#define CPM2_SI2RAM_TX			0x12800

/* SCC4 parameter RAM (immr + PROFF_SCC4). PROFF_SCC4 comes from
 * asm/cpm2.h; only our extra PRAM offsets are defined here. */
#define CPM2_PRAM_RBASE			0x00
#define CPM2_PRAM_TBASE			0x02
#define CPM2_PRAM_RFCR			0x04
#define CPM2_PRAM_TFCR			0x05
#define CPM2_PRAM_MRBLR			0x06
#define CPM2_PRAM_RBPTR			0x10
#define CPM2_PRAM_TBPTR			0x20
#define CPM2_PRAM_CRC_P			0x30	/* transparent CRC preset */
#define CPM2_PRAM_CRC_C			0x34	/* transparent CRC const */

/* SCC register offsets within the SCC base */
#define SCC_GSMRL			0x00
#define SCC_GSMRH			0x04
#define SCC_PSMR			0x08
#define SCC_SCCE			0x10
#define SCC_SCCM			0x14

/* Register values the stock driver uses on submodel 3,
 * cross-checked against the live bootloader state. */
#define WEMBLEY_CMXSCR_SET		0x12004040  /* bit25=SC4 + clocks */
#define WEMBLEY_CMXSCR_KEEPMASK		0xFF0000
#define WEMBLEY_CMXSI2CR		0x0088   /* A2 RCLK=CLK5, TCLK=CLK6 */
#define WEMBLEY_SI2AMR			0x0179   /* CRT|SL|CE|FE, RFSD/TFSD=1 */
#define WEMBLEY_SI2RSR			0x4000
#define WEMBLEY_SI2GMR_ENA		0x0001   /* TDM_A2 enable (MSB-first ENA) */
#define WEMBLEY_BRG3			0x0001079E
#define WEMBLEY_BRGC1			0x000181FE /* CLK5 in, /256 = 44.1 kHz */
/*
 * GSMR_H: REVD (MSB first) | TRX | TTX (totally transparent, both
 * halves) | CDP | CTSP | CDS | CTSS — the TSA-synchronisation set the
 * transparent-mode chapter requires.
 */
#define WEMBLEY_GSMRH			0x3F80
#define WEMBLEY_SCCE			0x0097
#define WEMBLEY_SCCM			0x0012 /* TXB and TXE only; no RX */

#define WEMBLEY_FRAME_RATE_HZ		44100	/* 11.2896 MHz / 256 */

/*
 * Only slots routed to SCC4 consume its DMA stream. The other 24
 * physical-frame bytes are unsupported slots, not DMA padding.
 */
#define WEMBLEY_TDM_FRAME_BYTES		8
#define WEMBLEY_BD_FRAMES		60	/* 480 B per BD */
#define WEMBLEY_BD_BYTES		(WEMBLEY_BD_FRAMES * WEMBLEY_TDM_FRAME_BYTES)
#define WEMBLEY_PERIOD_BDS		4	/* 240 frames = 5.4 ms */
#define WEMBLEY_PERIOD_FRAMES		(WEMBLEY_PERIOD_BDS * WEMBLEY_BD_FRAMES)
/*
 * The ring is as long as the buffer the application picks: whole periods,
 * from 2 up to WEMBLEY_MAX_PERIODS (7680 frames = 174 ms). The descriptors
 * for the longest ring are allocated once at probe (1 KiB of DPRAM).
 */
#define WEMBLEY_MAX_BDS			128
#define WEMBLEY_MAX_PERIODS		(WEMBLEY_MAX_BDS / WEMBLEY_PERIOD_BDS)
#define WEMBLEY_MAX_RING_BYTES		(WEMBLEY_MAX_BDS * WEMBLEY_BD_BYTES)

/* PRAM function codes / lengths (stock values) */
#define CPM_AUDIO_TFCR			0x30	/* big-endian */
#define CPM_AUDIO_MRBLR			0x1000
#define CPM_AUDIO_CRC_P			0xFFFF
#define CPM_AUDIO_CRC_C			0x0000F0B8

/* BD status bits (LSB-first numbering, per cpm2.h) */
#define CBD_SC_READY			0x8000
#define CBD_SC_WRAP			0x2000
#define CBD_SC_INTRPT			0x1000

/* SCC event/mask bits (transparent mode) */
#define SCC4_EV_TX			0x0002	/* TXB: I-flagged BD done */
#define SCC4_EV_TXE			0x0010	/* TX error / underrun */
#define SCC4_EV_RX			0x0001

#endif /* _CPM2_AUDIO_DAI_H */
