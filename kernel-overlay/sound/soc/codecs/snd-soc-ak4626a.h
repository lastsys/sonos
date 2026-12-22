/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * AK4626A register definitions (AKM MS0397-E-01)
 *
 * 2ch ADC + 6ch DAC, 7-bit I2C address 0x10..0x13 (00100 CAD1 CAD0).
 * The part is a slave receiver only: it has NO read command, so every
 * access below is write-only. Registers 0x0b..0x1f must not be written.
 */

#ifndef _SND_SOC_AK4626A_H
#define _SND_SOC_AK4626A_H

#define AK4626A_REG_CONTROL1		0x00
#define AK4626A_REG_CONTROL2		0x01
#define AK4626A_REG_LOUT1		0x02
#define AK4626A_REG_ROUT1		0x03
#define AK4626A_REG_LOUT2		0x04
#define AK4626A_REG_ROUT2		0x05
#define AK4626A_REG_LOUT3		0x06
#define AK4626A_REG_ROUT3		0x07
#define AK4626A_REG_DEEMPH		0x08
#define AK4626A_REG_ATT_RESET		0x09
#define AK4626A_REG_ZERO_DETECT		0x0a
#define AK4626A_REG_MAX			0x0a

/* Control 1 */
#define AK4626A_SMUTE			BIT(0)
#define AK4626A_DIF_MASK		GENMASK(3, 2)
#define AK4626A_DIF_I2S			(3 << 2)
#define AK4626A_TDM0			BIT(4)
#define AK4626A_TDM1			BIT(5)

/* Control 2 */
#define AK4626A_ACKS			BIT(1)
#define AK4626A_DFS_MASK		GENMASK(6, 5)
#define AK4626A_SDOS			BIT(4)

/* ATT speed & reset */
#define AK4626A_RSTN			BIT(0)
#define AK4626A_ATS_MASK		GENMASK(5, 4)

/* Zero detect / power */
#define AK4626A_PWDAN			BIT(0)	/* DAC1-3 normal operation */
#define AK4626A_PWADN			BIT(1)	/* ADC normal operation */
#define AK4626A_PWVRN			BIT(2)
#define AK4626A_OVFE			BIT(7)

/* Digital attenuator: 0x00 = 0dB, 0x01 = -0.5dB ... 0x7e = -63dB,
 * 0x7f and above = mute. */
#define AK4626A_ATT_0DB			0x00
#define AK4626A_ATT_MUTE		0x7f
#define AK4626A_ATT_MAX			0x7e
#define AK4626A_ATT_BOOT		0x3c	/* -30 dB: 0.5 dB per step */

#define AK4626A_CONTROL1_RESET		0x08	/* MS0397-E-01 reset value */

/* TDM256: TDM0=1, DIF=11, SMUTE=0 (stock submodel-3 value) */
#define AK4626A_CONTROL1_TDM256		(AK4626A_TDM0 | AK4626A_DIF_I2S)

#endif /* _SND_SOC_AK4626A_H */
