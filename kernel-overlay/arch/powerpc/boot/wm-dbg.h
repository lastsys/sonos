/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright 2026 Stefan Larsson
 *
 * The wrapper's one console line, sent through the loader's live SMC2 TX BD.
 * The same method as the kernel's udbg_putc_cpm (arch/powerpc/sysdev/cpm_common.c).
 *
 *   TX BD  = 0xf0000088   (CONFIG_PPC_EARLY_DEBUG_CPM_ADDR. NOT 0x808, which is
 *                          the stock stub's address from the park context)
 *   buffer = BD[1] (the loader's own serial buffer, proven writable)
 *   poll   = bounded, R (bit 31) clear; DROP the char on timeout
 *   submit = 0xa0000001 (R | WRAP | len 1)
 */

#define WM_TXBD   0xf0000088ul

static void wm_putc(char c)
{
	volatile unsigned int *bd = (volatile unsigned int *)WM_TXBD;
	volatile unsigned char *buf =
		(volatile unsigned char *)(unsigned long)bd[1];
	int i;

	if (c == '\n')
		wm_putc('\r');
	for (i = 0; i < 100000; i++)
		if (!(bd[0] & 0x80000000))
			break;
	if (bd[0] & 0x80000000)
		return;			/* timeout: drop */
	*buf = (unsigned char)c;
	bd[0] = 0xa0000001;
}

static void wm_puts(const char *s)
{
	while (*s)
		wm_putc(*s++);
}
