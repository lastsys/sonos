// SPDX-License-Identifier: GPL-2.0-only
// Host test for the DAI's SI2 transmit table builder (temperature PWMs). si2-builder-test.sh
// cuts si2_duty/si2_mask_at/si2_build_tx out of
// kernel-overlay/sound/soc/fsl/snd-soc-cpm2-audio-dai.c into si2_builder.inc and compiles this
// with it. Builds tables for every duty on each strobe plus 200,000 random combinations of the
// clock trim and the three sensors. Each table must cover 256 bits, have an even number of
// entries (RM 14.4.3: LST only works on odd-numbered entries), LST only on the last entry, a
// last entry of at least 2 bits, SCC4 on exactly bits 0-63, and each strobe high for exactly
// its duty from the start of the frame.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef unsigned short u16;
#define clamp(v, lo, hi) ((v) < (lo) ? (lo) : (v) > (hi) ? (hi) : (v))
#include "si2_builder.inc"
static int fails;
static unsigned check(unsigned d[4])
{
	u16 e[SI2E_MAX + 2];
	unsigned n = si2_build_tx(e, d), b = 0, i, k, ch, on[4] = {0}, scc4 = 0, bad = 0;

	for (i = 0; i < n; i++) {
		unsigned len = ((e[i] >> 2) & 7) + 1;
		if (e[i] & 2) bad |= 1;
		if ((e[i] & 1) != (i == n - 1)) bad |= 2;
		for (k = 0; k < len; k++, b++) {
			if (e[i] & 0x80) { if (b != scc4) bad |= 4; scc4++; }
			for (ch = 0; ch < 4; ch++)
				if (e[i] & (0x2000 >> ch)) { if (b != on[ch]) bad |= 8; on[ch]++; }
		}
		if (i == n - 1 && len < 2) bad |= 16;
	}
	if (b != 256) bad |= 32;
	if ((n & 1) || n > SI2E_MAX) bad |= 64;
	if (scc4 != 64) bad |= 128;
	for (ch = 0; ch < 4; ch++) if (on[ch] != d[ch]) bad |= 256;
	if (bad && fails++ < 10)
		printf("FAIL %#x: duties %u,%u,%u,%u -> %u entries\n", bad, d[0], d[1], d[2], d[3], n);
	return n;
}
int main(void)
{
	unsigned d[4], maxn = 0, v, ch, t, n;

	for (ch = 0; ch < 4; ch++)
		for (v = 0; v <= 256; v++) {
			memset(d, 0, sizeof(d));
			d[ch] = si2_duty(v);
			if ((n = check(d)) > maxn) maxn = n;
		}
	srand(1);
	for (t = 0; t < 200000; t++) {
		for (ch = 0; ch < 4; ch++) d[ch] = si2_duty(rand() % 257);
		if ((n = check(d)) > maxn) maxn = n;
	}
	printf("si2 builder: %s, at most %u entries\n", fails ? "FAILED" : "all tables valid", maxn);
	return fails != 0;
}
