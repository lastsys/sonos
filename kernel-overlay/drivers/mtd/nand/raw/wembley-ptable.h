/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Where the stock loader reads the kernel and rootfs slots, from its ptable and the bad blocks
 * (docs/flash-layout.md, "Bad blocks"). Pure C with no kernel calls, so
 * tools/flash/test_wembley_ptable.c runs it against injected bad blocks; nand-wembley.c uses it.
 *
 * The loader numbers good blocks across the chip. The ptable is in good block 1: a big-endian
 * magic, a version word, then {type, start, length} entries in good-block numbers, ending at type
 * 0. Slot n of a partition is the n-th good block from good block `start`.
 */
#ifndef WEMBLEY_PTABLE_H
#define WEMBLEY_PTABLE_H

#define WM_BLOCK		16384
#define WM_LOADER_BLOCKS	16
#define WM_DATA_START		1024		/* first block of /data */
#define WM_DATA_END		2047		/* block 2047 is left out, as in the DTS */
#define WM_PTABLE_SIZE		512
#define WM_PTABLE_MAGIC		0x653503e4u
#define WM_TYPE_KERNEL		0x10
#define WM_TYPE_ROOTFS		0x11

struct wm_slots {
	unsigned int ks, kl;	/* kernel slot: first good block, length */
	unsigned int rs, rl;	/* rootfs slot */
};

/*
 * The partitions as nand-wembley.c registers them, in physical blocks (end exclusive):
 *   loader-diags [0, loader_end)  holds the 16 good blocks of the loader area
 *   kernel       [loader_end, kernel_end)  ends with the kernel slot's last block
 *   rootfs       [kernel_end, WM_DATA_START)
 * rootfs_first is the rootfs slot's first block, spare the good blocks after the rootfs slot.
 */
struct wm_place {
	unsigned int loader_end, kernel_end, rootfs_first, rootfs_last, spare;
};

static inline unsigned int wm_be32(const unsigned char *p)
{
	return (unsigned int)p[0] << 24 | (unsigned int)p[1] << 16 | (unsigned int)p[2] << 8 | p[3];
}

/* This firmware's table: one kernel slot right after the loader, the rootfs slot right after
 * it, both before /data. 0, or -1 with no magic, -2 if it isn't this firmware's. */
static inline int wm_parse_ptable(const unsigned char *t, struct wm_slots *s)
{
	unsigned int kernels = 0, rootfses = 0, at;

	if (wm_be32(t) != WM_PTABLE_MAGIC)
		return -1;
	for (at = 8; at + 12 <= WM_PTABLE_SIZE && wm_be32(t + at); at += 12) {
		unsigned int type = wm_be32(t + at);

		if (type == WM_TYPE_KERNEL) {
			kernels++;
			s->ks = wm_be32(t + at + 4);
			s->kl = wm_be32(t + at + 8);
		} else if (type == WM_TYPE_ROOTFS) {
			rootfses++;
			s->rs = wm_be32(t + at + 4);
			s->rl = wm_be32(t + at + 8);
		}
	}
	if (kernels != 1 || rootfses != 1 || s->ks != WM_LOADER_BLOCKS || !s->kl ||
	    s->rs != s->ks + s->kl || !s->rl || s->rs + s->rl > WM_DATA_START)
		return -2;
	return 0;
}

/*
 * Places the slots. isbad(ctx, block) returns 1 for a bad block, 0 for a good one, negative on
 * error (returned). The physical block of good block 1, where the table is, is wm_good(.., 1).
 * Returns 0, or 1 if fewer than kl + rl good blocks lie between the loader area and /data.
 */
typedef int (*wm_isbad_fn)(void *ctx, unsigned int block);

/* The physical block of good block n below `end`, or -1 (or isbad's error). */
static inline long wm_good(wm_isbad_fn isbad, void *ctx, unsigned int n, unsigned int end)
{
	unsigned int b;

	for (b = 0; b < end; b++) {
		int bad = isbad(ctx, b);

		if (bad < 0)
			return bad;
		if (!bad && n-- == 0)
			return b;
	}
	return -1;
}

static inline int wm_place_slots(wm_isbad_fn isbad, void *ctx, const struct wm_slots *s,
				 struct wm_place *p)
{
	unsigned int b, good = 0;
	int bad;

	p->loader_end = p->kernel_end = p->rootfs_first = p->rootfs_last = p->spare = 0;
	for (b = 0; b < WM_DATA_START; b++) {
		bad = isbad(ctx, b);
		if (bad < 0)
			return bad;
		if (bad)
			continue;
		if (good == WM_LOADER_BLOCKS - 1)
			p->loader_end = b + 1;
		else if (good == s->ks + s->kl - 1)
			p->kernel_end = b + 1;
		if (good == s->rs)
			p->rootfs_first = b;
		if (good == s->rs + s->rl - 1)
			p->rootfs_last = b;
		else if (good >= s->rs + s->rl)
			p->spare++;
		good++;
	}
	return good < s->rs + s->rl ? 1 : 0;
}

#endif
