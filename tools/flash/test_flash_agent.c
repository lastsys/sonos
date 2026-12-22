/*
 * Host test for flash-agent's block writer, against an in-memory slot. It checks the
 * agent's decisions and stamps; only a boot proves the loader accepts the result.
 *
 *   cc -std=gnu11 -Wall -Wextra -o /tmp/test_flash_agent test_flash_agent.c && /tmp/test_flash_agent
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <mtd/mtd-user.h>

#define T_BLOCKS 4
#define T_SIZE (T_BLOCKS * 0x4000u)
static unsigned char nand[T_SIZE], spare[T_SIZE / 512][16];
static int erase_calls, write_calls, bad_at = -1, fail_erase, flip_data, flip_stamp, marked = -1, fail_mark;

static int mock_ioctl(int fd, unsigned long req, void *arg)
{
	(void)fd;
	if (req == MEMGETBADBLOCK)
		return *(long long *)arg / 0x4000 == bad_at || *(long long *)arg / 0x4000 == marked;
	if (req == MEMSETBADBLOCK) {
		if (fail_mark) { errno = EIO; return -1; }
		marked = *(long long *)arg / 0x4000;
		return 0;
	}
	if (req == MEMERASE) {
		struct erase_info_user *e = arg;

		erase_calls++;
		if (fail_erase) { errno = EIO; return -1; }
		memset(nand + e->start, 0xff, e->length);
		memset(spare[e->start / 512], 0xff, 16 * e->length / 512);
		return 0;
	}
	if (req == MEMWRITE) {
		struct mtd_write_req *w = arg;
		unsigned int i;
		const unsigned char *d = (const void *)(uintptr_t)w->usr_data;
		const unsigned char *o = (const void *)(uintptr_t)w->usr_oob;

		write_calls++;
		if (w->mode != MTD_OPS_AUTO_OOB || w->len != 512 || w->ooblen != 8) { errno = EINVAL; return -1; }
		for (i = 0; i < 512; i++) nand[w->start + i] &= d[i];
		for (i = 0; i < 8; i++) spare[w->start / 512][8 + i] &= o[i];
		if (flip_data) nand[w->start] ^= 1;
		if (flip_stamp) spare[w->start / 512][8] ^= 1;
		return 0;
	}
	if (req == MEMREADOOB) {
		struct mtd_oob_buf *b = arg;

		memcpy(b->ptr, spare[b->start / 512], 16);
		return 0;
	}
	errno = EINVAL;
	return -1;
}

static ssize_t mock_pread(int fd, void *buf, size_t n, off_t off)
{
	(void)fd;
	memcpy(buf, nand + off, n);
	return n;
}

#define FLASH_AGENT_NO_MAIN
#define ioctl mock_ioctl
#define pread mock_pread
#include "flash-agent.c"
#undef ioctl
#undef pread

static int failures;
static unsigned char data[0x4000];

static void reset(void)
{
	size_t i;

	memset(nand, 0, sizeof(nand));	/* not erased: the writer must erase */
	memset(spare, 0, sizeof(spare));
	for (i = 0; i < sizeof(data); i++) data[i] = (unsigned char)(i * 13 + 5);
	erase_calls = write_calls = fail_erase = flip_data = flip_stamp = fail_mark = 0;
	bad_at = marked = -1;
}

static void expect(const char *name, int ok)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", name);
	if (!ok) failures++;
}

static int result_is(const char *got, const char *want)
{
	return want ? got && !strcmp(got, want) : !got;
}

int main(void)
{
	const unsigned char *o;
	int failed;

	/* Mirrors the real values from a unit's kernel slot. */
	reset();
	expect("a block writes cleanly", result_is(write_block(3, T_SIZE, 1, 32, 0, data, &failed), NULL));
	expect("  and didn't fail", !failed);
	expect("erases once", erase_calls == 1);
	expect("programs 32 pages", write_calls == 32);
	expect("data is stored", !memcmp(nand + 0x4000, data, sizeof(data)));
	o = spare[32];
	expect("first page stamp", !memcmp(o + 8, "\x19\x74\x01\x00\x20\x00\x00\x00", 8));
	o = spare[63];
	expect("later page stamp", !memcmp(o + 8, "\x19\x74\x01\x00\x3f\x00\x00\x00", 8));
	expect("other blocks untouched", nand[0] == 0 && nand[0x8000] == 0);

	reset();
	expect("the slot's end block writes", result_is(write_block(3, T_SIZE, T_BLOCKS - 1, 96, 1, data, &failed), NULL));
	o = spare[T_SIZE / 512 - 1];
	expect("its last page is swapped", !memcmp(o + 8, "\x74\x19\x01\x00\x7f\x00\x00\x00", 8));
	o = spare[T_SIZE / 512 - 2];
	expect("the page before is not", !memcmp(o + 8, "\x19\x74\x01\x00\x7e\x00\x00\x00", 8));

	/* Past a bad block the loader counts good pages only: the host gives the index. */
	reset();
	expect("a block after a bad one", result_is(write_block(3, T_SIZE, 2, 32, 1, data, &failed), NULL));
	o = spare[64];
	expect("  is numbered from the host's index", !memcmp(o + 8, "\x19\x74\x01\x00\x20\x00\x00\x00", 8));
	o = spare[95];
	expect("  and can end a slot that isn't the partition's end",
	       !memcmp(o + 8, "\x74\x19\x01\x00\x3f\x00\x00\x00", 8));

	reset();
	expect("outside the slot is refused", result_is(write_block(3, T_SIZE, T_BLOCKS, 0, 0, data, &failed), "block outside the slot"));
	expect("  without erasing, and not as a failed block", erase_calls == 0 && !failed);

	reset(); bad_at = 1;
	expect("a bad block is refused", result_is(write_block(3, T_SIZE, 1, 0, 0, data, &failed), "bad block"));
	expect("  without erasing, and not as a failed block", erase_calls == 0 && !failed);

	reset(); fail_erase = 1;
	expect("an erase failure is reported", result_is(write_block(3, T_SIZE, 1, 0, 0, data, &failed), "erase failed"));
	expect("  as a failed block, without programming", failed && write_calls == 0);

	reset(); flip_data = 1;
	expect("bad data read back is caught", result_is(write_block(3, T_SIZE, 1, 0, 0, data, &failed), "read back differs"));
	expect("  as a failed block", failed);

	reset(); flip_stamp = 1;
	expect("bad stamp read back is caught", result_is(write_block(3, T_SIZE, 1, 0, 0, data, &failed), "stamp read back differs"));
	expect("  as a failed block", failed);

	reset();
	expect("a failed block is marked bad", mark_bad(3, 2) == 0 && marked == 2);
	expect("  and then refused", result_is(write_block(3, T_SIZE, 2, 0, 0, data, &failed), "bad block"));
	reset(); fail_mark = 1;
	expect("a failed mark is reported", mark_bad(3, 2) != 0);

	{
		char path[] = "/tmp/test-wdog-XXXXXX";
		int fd = mkstemp(path);
		char got = 0;

		expect("no watchdog device is fine", !release_watchdog("/nonexistent/watchdog"));
		expect("a device that can't be opened refuses", release_watchdog("/") != 0);
		expect("a free device is released", fd >= 0 && !release_watchdog(path));
		expect("release writes the magic close", pread(fd, &got, 1, 0) == 1 && got == 'V');
		close(fd);
		unlink(path);
	}

	printf("%s\n", failures ? "FAILED" : "all passed");
	return failures ? 1 : 0;
}
