// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The kernel's slot placement (kernel-overlay/drivers/mtd/nand/raw/wembley-ptable.h) against
 * injected bad blocks, checked with a direct model of the loader: slot block n of a partition
 * is good block start + n. Also the rules the maintenance tool's SlotPlan checks on a unit
 * (mtd0 holds 16 good blocks, mtd1 ends with the kernel slot, mtd2 ends at /data). Says nothing
 * about the NAND itself.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../kernel-overlay/drivers/mtd/nand/raw/wembley-ptable.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static unsigned char bad[2048];
static int fail_at = -1;

static int isbad(void *ctx, unsigned int block)
{
	(void)ctx;
	if ((int)block == fail_at)
		return -5;
	return bad[block];
}

static void put32(unsigned char *p, unsigned int v)
{
	p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v;
}

/* magic, version 1, {type, start, length}..., type 0 */
static void table(unsigned char *t, const unsigned int *entries, int n)
{
	int i;

	memset(t, 0, WM_PTABLE_SIZE);
	put32(t, WM_PTABLE_MAGIC);
	put32(t + 4, 1);
	for (i = 0; i < n * 3; i++)
		put32(t + 8 + 4 * i, entries[i]);
}

static const unsigned int v2[] = {0x01, 0, 16, 0x10, 16, 288, 0x11, 304, 720};
static const unsigned int v3[] = {0x01, 0, 16, 0x10, 16, 304, 0x11, 320, 672};

/* The loader's view: physical block of good block n, or -1. */
static int phys(unsigned int n)
{
	unsigned int b;

	for (b = 0; b < 2048; b++)
		if (!bad[b] && n-- == 0)
			return (int)b;
	return -1;
}

static int good_between(unsigned int from, unsigned int to)
{
	int n = 0;

	for (; from < to; from++)
		n += !bad[from];
	return n;
}

/* Every rule for slots s placed as p, against the model. */
static void check_place(const struct wm_slots *s, const struct wm_place *p)
{
	int last_kernel = phys(s->ks + s->kl - 1);

	CHECK(p->loader_end == (unsigned int)phys(WM_LOADER_BLOCKS - 1) + 1);
	CHECK(good_between(0, p->loader_end) == WM_LOADER_BLOCKS);
	CHECK(p->kernel_end == (unsigned int)last_kernel + 1);
	CHECK(good_between(p->loader_end, p->kernel_end) == (int)s->kl);
	CHECK(p->rootfs_first == (unsigned int)phys(s->rs));
	CHECK(p->rootfs_last == (unsigned int)phys(s->rs + s->rl - 1));
	CHECK(p->rootfs_first >= p->kernel_end && p->rootfs_last < WM_DATA_START);
	CHECK(good_between(p->kernel_end, p->rootfs_last + 1) == (int)s->rl);
	CHECK((int)p->spare == good_between(p->rootfs_last + 1, WM_DATA_START));
}

static void test_parse(void)
{
	unsigned char t[WM_PTABLE_SIZE];
	struct wm_slots s;
	static const unsigned int ab[] = {0x01, 0, 16, 0x10, 16, 96, 0x11, 112, 544, 0x10, 656, 96};
	static const unsigned int gap[] = {0x01, 0, 16, 0x10, 16, 288, 0x11, 320, 600};
	static const unsigned int over[] = {0x01, 0, 16, 0x10, 16, 288, 0x11, 304, 721};

	table(t, v3, 3);
	CHECK(wm_parse_ptable(t, &s) == 0);
	CHECK(s.ks == 16 && s.kl == 304 && s.rs == 320 && s.rl == 672);
	table(t, v2, 3);
	CHECK(wm_parse_ptable(t, &s) == 0 && s.rl == 720);
	table(t, ab, 4);
	CHECK(wm_parse_ptable(t, &s) == -2);
	table(t, gap, 3);
	CHECK(wm_parse_ptable(t, &s) == -2);
	table(t, over, 3);
	CHECK(wm_parse_ptable(t, &s) == -2);
	table(t, v3, 3);
	t[0] = 0x65 ^ 1;
	CHECK(wm_parse_ptable(t, &s) == -1);
	memset(t, 0xff, sizeof(t));
	CHECK(wm_parse_ptable(t, &s) == -1);
}

static void test_clean_chip(void)
{
	struct wm_slots s = {16, 288, 304, 720};
	struct wm_place p;

	memset(bad, 0, sizeof(bad));
	CHECK(wm_place_slots(isbad, NULL, &s, &p) == 0);
	/* Layout v2: a kernel with fixed partitions. */
	CHECK(p.loader_end == 16 && p.kernel_end == 304 && p.rootfs_first == 304 &&
	      p.rootfs_last == 1023 && p.spare == 0);
	CHECK(wm_good(isbad, NULL, 1, 32) == 1);
	s = (struct wm_slots){16, 304, 320, 672};
	CHECK(wm_place_slots(isbad, NULL, &s, &p) == 0);
	CHECK(p.loader_end == 16 && p.kernel_end == 320 && p.rootfs_first == 320 &&
	      p.rootfs_last == 991 && p.spare == 32);
}

static void test_bad_blocks(void)
{
	struct wm_slots s = {16, 304, 320, 672};
	struct wm_place p;

	memset(bad, 0, sizeof(bad));
	bad[1] = bad[3] = bad[100] = bad[319] = bad[320] = bad[700] = 1;
	CHECK(wm_good(isbad, NULL, 1, 32) == 2);	/* the table moves too */
	CHECK(wm_place_slots(isbad, NULL, &s, &p) == 0);
	check_place(&s, &p);
	CHECK(p.loader_end == 18 && p.spare == 26);
	/* v2 with any bad block below /data no longer fits. */
	s = (struct wm_slots){16, 288, 304, 720};
	CHECK(wm_place_slots(isbad, NULL, &s, &p) == 1);
	/* Bad blocks in /data don't matter. */
	memset(bad, 0, sizeof(bad));
	bad[1500] = 1;
	CHECK(wm_place_slots(isbad, NULL, &s, &p) == 0 && p.rootfs_last == 1023);
}

static void test_margin(void)
{
	struct wm_slots s = {16, 304, 320, 672};
	struct wm_place p;
	int i;

	memset(bad, 0, sizeof(bad));
	for (i = 0; i < 32; i++)
		bad[400 + i] = 1;
	CHECK(wm_place_slots(isbad, NULL, &s, &p) == 0 && p.spare == 0 && p.rootfs_last == 1023);
	bad[5] = 1;
	CHECK(wm_place_slots(isbad, NULL, &s, &p) == 1);
}

static void test_isbad_error(void)
{
	struct wm_slots s = {16, 304, 320, 672};
	struct wm_place p;

	memset(bad, 0, sizeof(bad));
	fail_at = 500;
	CHECK(wm_place_slots(isbad, NULL, &s, &p) == -5);
	fail_at = 1;
	CHECK(wm_good(isbad, NULL, 1, 32) == -5);
	fail_at = -1;
}

static void test_random(void)
{
	struct wm_slots s = {16, 304, 320, 672};
	struct wm_place p;
	int round, i;

	srand(1);
	for (round = 0; round < 2000; round++) {
		int count = rand() % 34, below = 0;

		memset(bad, 0, sizeof(bad));
		for (i = 0; i < count; i++)
			bad[rand() % 2048] = 1;
		for (i = 0; i < WM_DATA_START; i++)
			below += bad[i];
		i = wm_place_slots(isbad, NULL, &s, &p);
		if (below <= 32) {
			CHECK(i == 0);
			if (i == 0)
				check_place(&s, &p);
		} else {
			CHECK(i == 1);
		}
	}
}

int main(void)
{
	test_parse();
	test_clean_chip();
	test_bad_blocks();
	test_margin();
	test_isbad_error();
	test_random();
	if (failures) {
		printf("%d failed\n", failures);
		return 1;
	}
	printf("all passed\n");
	return 0;
}
