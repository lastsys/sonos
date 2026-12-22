/*
 * stamp-test - can Linux reproduce pages exactly as the stock loader wrote them?
 *
 * Copies block 0 of the kernel slot (mtd1), which the loader wrote, into the last
 * block of the data partition (mtd3), then compares every data and spare byte with
 * the original. Pages 0-15 use two steps (data through the normal path, then stamps
 * with MEMWRITEOOB); pages 16-31 use one MEMWRITE with MTD_OPS_AUTO_OOB. Then it erases
 * the scratch block and restores any cleanmarker it held, and checks it is as found.
 *
 * Only ever writes the last block of mtd3, and only if that block's data is erased.
 * Requires /data unmounted. Without --write it only prints the checks.
 */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <mtd/mtd-user.h>

#define BLOCK 0x4000u
#define PAGE 512u
#define PAGES 32u
#define OOB 16u
#define DATA_SIZE 0xffc000u

static uint8_t src[BLOCK], src_oob[PAGES][OOB], before_oob[PAGES][OOB];
static uint8_t got[BLOCK], got_oob[PAGES][OOB];

static int read_block(int fd, unsigned int off, uint8_t *data, uint8_t oob[][OOB])
{
	unsigned int p;

	if (pread(fd, data, BLOCK, off) != (ssize_t)BLOCK) {
		perror("read data");
		return -1;
	}
	for (p = 0; p < PAGES; p++) {
		struct mtd_oob_buf b = { .start = off + p * PAGE, .length = OOB, .ptr = oob[p] };

		if (ioctl(fd, MEMREADOOB, &b)) {
			perror("read oob");
			return -1;
		}
	}
	return 0;
}

static int label_is(int num, const char *want, unsigned int want_size)
{
	char line[128], label[32];
	unsigned int size, erase;
	int n, ok = 0;
	FILE *f = fopen("/proc/mtd", "r");

	if (!f)
		return 0;
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "mtd%d: %x %x \"%31[^\"]\"", &n, &size, &erase, label) == 4 &&
		    n == num && !strcmp(label, want) && (!want_size || size == want_size))
			ok = 1;
	fclose(f);
	return ok;
}

static int mounted(const char *needle)
{
	char line[256];
	int found = 0;
	FILE *f = fopen("/proc/mounts", "r");

	if (!f)
		return 1;
	while (fgets(line, sizeof(line), f))
		if (strstr(line, needle))
			found = 1;
	fclose(f);
	return found;
}

static void hex(const char *tag, const uint8_t *b)
{
	unsigned int i;

	printf("  %s ", tag);
	for (i = 0; i < OOB; i++)
		printf("%02x", b[i]);
	printf("\n");
}

/* Prints a result for one group of pages, returns the number of mismatched pages. */
static unsigned int compare(const char *name, unsigned int first, unsigned int count)
{
	unsigned int p, data_bad = 0, ecc_bad = 0, stamp_bad = 0, other_bad = 0, shown = 0;
	static const int ecc_bytes[] = { 0, 1, 2, 3, 6, 7 };

	for (p = first; p < first + count; p++) {
		unsigned int i, ecc = 0;

		if (memcmp(got + p * PAGE, src + p * PAGE, PAGE))
			data_bad++;
		for (i = 0; i < 6; i++)
			if (got_oob[p][ecc_bytes[i]] != src_oob[p][ecc_bytes[i]])
				ecc = 1;
		ecc_bad += ecc;
		if (memcmp(got_oob[p] + 8, src_oob[p] + 8, 8))
			stamp_bad++;
		if (got_oob[p][4] != src_oob[p][4] || got_oob[p][5] != src_oob[p][5])
			other_bad++;
		if (memcmp(got_oob[p], src_oob[p], OOB) && shown < 2) {
			printf(" page %u differs:\n", p);
			hex("loader", src_oob[p]);
			hex("linux ", got_oob[p]);
			shown++;
		}
	}
	printf("%s (pages %u-%u): data %u bad, ecc %u bad, stamps %u bad, oob[4,5] %u bad\n",
	       name, first, first + count - 1, data_bad, ecc_bad, stamp_bad, other_bad);
	return data_bad + ecc_bad + stamp_bad + other_bad;
}

int main(int argc, char **argv)
{
	int do_write = argc > 1 && !strcmp(argv[1], "--write");
	struct mtd_info_user mi;
	unsigned int off, p, i, bad = 0;
	long long pos;
	struct erase_info_user ei;
	int kfd, dfd, cleanmarker = 0;

	if (!label_is(1, "kernel", 0) || !label_is(3, "data", DATA_SIZE)) {
		fprintf(stderr, "mtd1 or mtd3 is not the expected partition\n");
		return 1;
	}
	if (mounted("mtdblock3") || mounted("jffs2")) {
		fprintf(stderr, "/data is mounted, refusing\n");
		return 1;
	}
	kfd = open("/dev/mtd1", O_RDONLY);
	dfd = open("/dev/mtd3", do_write ? O_RDWR : O_RDONLY);
	if (kfd < 0 || dfd < 0) {
		perror("open");
		return 1;
	}
	if (ioctl(dfd, MEMGETINFO, &mi) || mi.size != DATA_SIZE || mi.erasesize != BLOCK ||
	    mi.writesize != PAGE || mi.oobsize != OOB) {
		fprintf(stderr, "unexpected geometry\n");
		return 1;
	}
	off = mi.size - BLOCK;
	pos = off;
	if (ioctl(dfd, MEMGETBADBLOCK, &pos) != 0) {
		fprintf(stderr, "scratch block is bad, refusing\n");
		return 1;
	}
	pos = 0;
	if (ioctl(kfd, MEMGETBADBLOCK, &pos) != 0) {
		fprintf(stderr, "kernel block 0 is bad, refusing\n");
		return 1;
	}
	if (read_block(kfd, 0, src, src_oob) || read_block(dfd, off, got, before_oob))
		return 1;
	for (i = 0; i < BLOCK; i++) {
		if (got[i] != 0xff) {
			fprintf(stderr, "scratch block holds data, refusing\n");
			return 1;
		}
	}
	for (p = 0; p < PAGES; p++)
		for (i = 0; i < OOB; i++)
			if (before_oob[p][i] != 0xff) {
				if (p > 1) {
					fprintf(stderr, "scratch block has unexpected spare data on page %u, refusing\n", p);
					return 1;
				}
				cleanmarker = 1;
			}
	printf("scratch: mtd3 offset %#x, data erased, %s\n", off,
	       cleanmarker ? "has a cleanmarker in the spare area" : "spare erased");
	hex("page 0 spare now:", before_oob[0]);
	hex("loader page 0:   ", src_oob[0]);
	hex("loader page 31:  ", src_oob[31]);
	if (!do_write) {
		printf("dry run: nothing written\n");
		return 0;
	}

	/* Method A: data, then stamps. */
	for (p = 0; p < 16; p++) {
		struct mtd_oob_buf b = { .start = off + p * PAGE, .length = 8, .ptr = src_oob[p] + 8 };
		uint8_t full[OOB];

		if (pwrite(dfd, src + p * PAGE, PAGE, off + p * PAGE) != (ssize_t)PAGE) {
			perror("method A data");
			bad = 1;
			goto cleanup;
		}
		/* MEMWRITEOOB takes raw spare positions: keep the rest as 0xff (no change). */
		memset(full, 0xff, sizeof(full));
		memcpy(full + 8, src_oob[p] + 8, 8);
		b.length = OOB;
		b.ptr = full;
		if (ioctl(dfd, MEMWRITEOOB, &b)) {
			perror("method A stamps");
			bad = 1;
			goto cleanup;
		}
	}
	/* Method B: both at once. AUTO mode maps the buffer onto the free spare bytes. */
	for (p = 16; p < PAGES; p++) {
		struct mtd_write_req w;

		memset(&w, 0, sizeof(w));
		w.start = off + p * PAGE;
		w.len = PAGE;
		w.ooblen = 8;
		w.usr_data = (uintptr_t)(src + p * PAGE);
		w.usr_oob = (uintptr_t)(src_oob[p] + 8);
		w.mode = MTD_OPS_AUTO_OOB;
		if (ioctl(dfd, MEMWRITE, &w)) {
			perror("method B");
			bad = 1;
			goto cleanup;
		}
	}
	if (read_block(dfd, off, got, got_oob)) {
		bad = 1;
		goto cleanup;
	}
	bad += compare("two steps ", 0, 16);
	bad += compare("MEMWRITE  ", 16, 16);

cleanup:
	ei.start = off;
	ei.length = BLOCK;
	if (ioctl(dfd, MEMERASE, &ei)) {
		perror("cleanup erase");
		fprintf(stderr, "SCRATCH BLOCK NOT ERASED at %#x\n", off);
		return 2;
	}
	/* Pages 0-1 can hold the cleanmarker; put back exactly what was there. */
	for (p = 0; p < 2 && cleanmarker; p++) {
		struct mtd_oob_buf b = { .start = off + p * PAGE, .length = OOB, .ptr = before_oob[p] };

		if (ioctl(dfd, MEMWRITEOOB, &b)) {
			perror("restore cleanmarker");
			return 2;
		}
	}
	if (read_block(dfd, off, got, got_oob))
		return 2;
	for (i = 0; i < BLOCK; i++)
		if (got[i] != 0xff) {
			fprintf(stderr, "scratch block data not erased after cleanup\n");
			return 2;
		}
	if (memcmp(got_oob, before_oob, sizeof(before_oob))) {
		fprintf(stderr, "scratch block spare differs from how it was found\n");
		hex("found:", before_oob[0]);
		hex("now:  ", got_oob[0]);
		return 2;
	}
	printf("cleanup: scratch block restored exactly\n");
	printf("%s\n", bad ? "RESULT: differences found" : "RESULT: pages match the loader's byte for byte");
	return bad ? 1 : 0;
}
