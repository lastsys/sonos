/*
 * flash-agent - runs on the unit from tmpfs, driven by the maintenance tool (tools/manager).
 *
 *   flash-agent hash /dev/mtdN LABEL      read-only report, one line per erase block:
 *     block N good|bad SHA256-OF-DATA STAMP-OF-FIRST-PAGE STAMP-OF-LAST-PAGE RESULT
 *     A stamp is OOB[8..15] in hex. Page indices count good pages from the partition's
 *     start, as the loader counts them. RESULT is "stamps-ok" when every page carries
 *     the loader's stamp in sequence, "stamps-end" when the last page also carries the
 *     swapped pair that ends a slot, else "stamps-page-P" or "read-error".
 *
 *   flash-agent layout                    read-only: mtd0's size and bad blocks, the
 *     ptable (logical block 1, the second good block), and where the kernel put mtd1 and
 *     mtd2, so the host can check that they are where the loader reads the slots.
 *
 *   flash-agent serve PORT TOKEN          writes the kernel and rootfs slots
 *     Listens for one connection, checks the token, then stops every other process,
 *     because the rootfs they page in from is about to change. Takes blocks, writes
 *     and verifies each one, and reboots when told to. If the connection fails it
 *     restarts the other processes and exits. Writes nothing but mtd1 and mtd2 (mtd0
 *     is only read, by "layout"). The host decides where each block goes and how it is
 *     stamped; a block that fails its erase, write or read-back is marked bad and
 *     reported, and the host carries on around it (docs/flash-layout.md,
 *     "Bad blocks").
 */
#include <errno.h>
#include <signal.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <mtd/mtd-user.h>

#ifndef PROC_MTD
#define PROC_MTD "/proc/mtd"
#endif

#define MAX_BLOCK	0x4000u
#define PAGE		512u
#define PAGES_PER_BLOCK	32u
#define OOB		16u

/* --- SHA-256 (FIPS 180-4), kept here so the binary needs nothing from the rootfs --- */
struct sha256 {
	uint32_t h[8];
	uint8_t buf[64];
	uint64_t len;
	unsigned int fill;
};

static const uint32_t sha_k[64] = {
	0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
	0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
	0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
	0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
	0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
	0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
	0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
	0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2,
};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha_block(struct sha256 *c, const uint8_t *p)
{
	uint32_t w[64], s[8], t1, t2;
	int i;

	for (i = 0; i < 16; i++)
		w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 |
		       (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
	for (; i < 64; i++)
		w[i] = (ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10)) + w[i - 7] +
		       (ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3)) + w[i - 16];
	memcpy(s, c->h, sizeof(s));
	for (i = 0; i < 64; i++) {
		t1 = s[7] + (ROR(s[4], 6) ^ ROR(s[4], 11) ^ ROR(s[4], 25)) +
		     ((s[4] & s[5]) ^ (~s[4] & s[6])) + sha_k[i] + w[i];
		t2 = (ROR(s[0], 2) ^ ROR(s[0], 13) ^ ROR(s[0], 22)) +
		     ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
		s[7] = s[6]; s[6] = s[5]; s[5] = s[4]; s[4] = s[3] + t1;
		s[3] = s[2]; s[2] = s[1]; s[1] = s[0]; s[0] = t1 + t2;
	}
	for (i = 0; i < 8; i++)
		c->h[i] += s[i];
}

static void sha_init(struct sha256 *c)
{
	static const uint32_t iv[8] = { 0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
					0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19 };
	memcpy(c->h, iv, sizeof(iv));
	c->len = 0;
	c->fill = 0;
}

static void sha_update(struct sha256 *c, const uint8_t *p, size_t n)
{
	c->len += n;
	while (n) {
		size_t take = 64 - c->fill;

		if (take > n)
			take = n;
		memcpy(c->buf + c->fill, p, take);
		c->fill += take;
		p += take;
		n -= take;
		if (c->fill == 64) {
			sha_block(c, c->buf);
			c->fill = 0;
		}
	}
}

static void sha_hex(struct sha256 *c, char out[65])
{
	uint64_t bits = c->len * 8;
	uint8_t pad = 0x80, zero = 0, lenb[8];
	int i;

	sha_update(c, &pad, 1);
	while (c->fill != 56)
		sha_update(c, &zero, 1);
	for (i = 0; i < 8; i++)
		lenb[i] = bits >> (56 - i * 8);
	sha_update(c, lenb, 8);
	for (i = 0; i < 8; i++)
		sprintf(out + i * 8, "%08x", c->h[i]);
}

/* --- partition checks and per-block report --- */
static int partition_matches(const char *dev, const char *want)
{
	char line[128], label[32];
	unsigned int size, erase;
	int want_num, num;
	char extra;
	FILE *f;

	if (sscanf(dev, "/dev/mtd%d%c", &want_num, &extra) != 1) {
		fprintf(stderr, "%s: expected a /dev/mtdN device\n", dev);
		return 0;
	}
	f = fopen(PROC_MTD, "r");
	if (!f) {
		perror(PROC_MTD);
		return 0;
	}
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "mtd%d: %x %x \"%31[^\"]\"", &num, &size, &erase, label) == 4 &&
		    num == want_num) {
			fclose(f);
			if (!strcmp(label, want))
				return 1;
			fprintf(stderr, "%s is \"%s\", not \"%s\"\n", dev, label, want);
			return 0;
		}
	}
	fclose(f);
	fprintf(stderr, "%s is not listed in %s\n", dev, PROC_MTD);
	return 0;
}

static void stamp_hex(const uint8_t *oob, char out[17])
{
	int i;

	for (i = 0; i < 8; i++)
		sprintf(out + i * 2, "%02x", oob[8 + i]);
}

/* The record continues only if each page has 19 74, generation g, and the index. */
static int stamp_ok(const uint8_t *o, uint32_t page, uint16_t gen, int swapped)
{
	uint32_t idx = o[12] | (uint32_t)o[13] << 8 | (uint32_t)o[14] << 16 |
		       (uint32_t)o[15] << 24;
	uint16_t g = o[10] | (uint16_t)o[11] << 8;

	if (swapped ? (o[8] != 0x74 || o[9] != 0x19) : (o[8] != 0x19 || o[9] != 0x74))
		return 0;
	return g == gen && g != 0 && idx == page;
}

static int do_hash(const char *dev, const char *label)
{
	static uint8_t data[MAX_BLOCK];
	struct mtd_info_user mi;
	uint32_t logical = 0, end_pages;
	unsigned int off, blk = 0;
	int fd;

	if (!partition_matches(dev, label))
		return 1;
	fd = open(dev, O_RDONLY);
	if (fd < 0) {
		perror(dev);
		return 1;
	}
	if (ioctl(fd, MEMGETINFO, &mi) || mi.erasesize != MAX_BLOCK || mi.writesize != PAGE ||
	    mi.oobsize != OOB) {
		fprintf(stderr, "%s: unexpected geometry\n", dev);
		return 1;
	}
	end_pages = mi.size / PAGE;
	for (off = 0; off < mi.size; off += mi.erasesize, blk++) {
		long long pos = off;
		char hex[65] = "-", first[17] = "-", last[17] = "-", result[24] = "stamps-ok";
		int bad = ioctl(fd, MEMGETBADBLOCK, &pos) != 0, end_block = 0;

		if (!bad) {
			struct sha256 c;
			unsigned int p;

			if (pread(fd, data, sizeof(data), off) != (ssize_t)sizeof(data)) {
				strcpy(result, "read-error");
			} else {
				sha_init(&c);
				sha_update(&c, data, sizeof(data));
				sha_hex(&c, hex);
			}
			for (p = 0; p < PAGES_PER_BLOCK; p++) {
				uint8_t oob[OOB];
				struct mtd_oob_buf b = { .start = off + p * PAGE, .length = OOB,
							 .ptr = oob };
				uint32_t index = logical + p;
				int swapped;

				if (ioctl(fd, MEMREADOOB, &b)) {
					strcpy(result, "read-error");
					break;
				}
				/* A slot ends with the swapped pair on its last page, which is the
				 * last page of a block; the host knows where its slots end. */
				swapped = p == PAGES_PER_BLOCK - 1 && oob[8] == 0x74;
				end_block = swapped;
				if (p == 0)
					stamp_hex(oob, first);
				if (p == PAGES_PER_BLOCK - 1)
					stamp_hex(oob, last);
				if (!strcmp(result, "stamps-ok") &&
				    !stamp_ok(oob, index, oob[10] | (uint16_t)oob[11] << 8, swapped))
					snprintf(result, sizeof(result), "stamps-page-%u", p);
			}
			if (!strcmp(result, "stamps-ok") && end_block)
				strcpy(result, "stamps-end");
			logical += PAGES_PER_BLOCK;	/* bad blocks don't advance it */
		}
		printf("block %u %s %s %s %s %s\n", blk, bad ? "bad" : "good", hex, first, last,
		       bad ? "bad" : result);
	}
	printf("end pages=%u\n", (unsigned int)end_pages);
	return fflush(stdout) ? 1 : 0;
}

/* --- writing --- */
#define GENERATION	1
#define WRITE_TIMEOUT_S	60

static void make_stamp(uint8_t st[8], uint32_t page, int last)
{
	st[0] = last ? 0x74 : 0x19;
	st[1] = last ? 0x19 : 0x74;
	st[2] = GENERATION;
	st[3] = 0;
	st[4] = page;
	st[5] = page >> 8;
	st[6] = page >> 16;
	st[7] = page >> 24;
}

/*
 * Erase, program with stamps, read back. The host gives the first page's index (the
 * loader counts good pages from the slot's start) and whether this block ends the slot,
 * which puts the swapped pair on its last page. Returns NULL or a short error; *failed
 * is set when the block itself failed (erase, program or read-back), so it should be
 * marked bad, as against a request that was wrong.
 */
static const char *write_block(int fd, unsigned int part_size, uint32_t block,
			       uint32_t first_page, int ends_slot, const uint8_t *data,
			       int *failed)
{
	static uint8_t check[MAX_BLOCK];
	struct erase_info_user ei;
	uint32_t off = block * MAX_BLOCK, p;
	long long pos = off;

	*failed = 0;
	if (off + MAX_BLOCK > part_size)
		return "block outside the slot";
	if (ioctl(fd, MEMGETBADBLOCK, &pos) != 0)
		return "bad block";
	*failed = 1;
	ei.start = off;
	ei.length = MAX_BLOCK;
	if (ioctl(fd, MEMERASE, &ei))
		return "erase failed";
	for (p = 0; p < PAGES_PER_BLOCK; p++) {
		uint32_t at = off + p * PAGE;
		uint8_t st[8];
		struct mtd_write_req w;

		make_stamp(st, first_page + p, ends_slot && p == PAGES_PER_BLOCK - 1);
		memset(&w, 0, sizeof(w));
		w.start = at;
		w.len = PAGE;
		w.ooblen = sizeof(st);
		w.usr_data = (uintptr_t)(data + p * PAGE);
		w.usr_oob = (uintptr_t)st;
		w.mode = MTD_OPS_AUTO_OOB;
		if (ioctl(fd, MEMWRITE, &w))
			return "page write failed";
	}
	if (pread(fd, check, sizeof(check), off) != (ssize_t)sizeof(check))
		return "read back failed";
	if (memcmp(check, data, sizeof(check)))
		return "read back differs";
	for (p = 0; p < PAGES_PER_BLOCK; p++) {
		uint32_t at = off + p * PAGE;
		uint8_t oob[OOB], st[8];
		struct mtd_oob_buf b = { .start = at, .length = OOB, .ptr = oob };

		if (ioctl(fd, MEMREADOOB, &b))
			return "stamp read back failed";
		make_stamp(st, first_page + p, ends_slot && p == PAGES_PER_BLOCK - 1);
		if (memcmp(oob + 8, st, sizeof(st)))
			return "stamp read back differs";
	}
	*failed = 0;
	return NULL;
}

/*
 * After a failed write: mark the block bad, as the loader's own writer does, so the
 * loader and Linux both skip it from now on. The kernel erases it first and writes the
 * marker (OOB byte 5) to the pages it checks.
 */
static int mark_bad(int fd, uint32_t block)
{
	long long pos = (long long)block * MAX_BLOCK;

	return ioctl(fd, MEMSETBADBLOCK, &pos) == 0 && ioctl(fd, MEMGETBADBLOCK, &pos) > 0 ? 0 : -1;
}

static int read_all(int fd, void *buf, size_t n)
{
	uint8_t *p = buf;

	while (n) {
		ssize_t got = read(fd, p, n);

		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0)
			return -1;
		p += got;
		n -= got;
	}
	return 0;
}

static void reply(int fd, const char *text)
{
	char line[64];
	int n = snprintf(line, sizeof(line), "%s\n", text);

	if (write(fd, line, n) != n)
		perror("reply");
}

/*
 * The freeze would stop the watchdog daemon, and softdog would then reboot mid-write. The
 * host has already signalled the daemon: getting the device proves it has let go, and 'V'
 * before closing disarms the timer. A kernel with no watchdog is fine.
 */
static int release_watchdog(const char *path)
{
	int i, fd = -1;

	for (i = 0; i < 20; i++) {
		fd = open(path, O_WRONLY);
		if (fd >= 0 || errno != EBUSY)
			break;
		usleep(100000);
	}
	if (fd < 0)
		return errno == ENOENT ? 0 : -1;
	if (write(fd, "V", 1) != 1) {
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

static int slot_open(const char *dev, const char *label, unsigned int *size)
{
	struct mtd_info_user mi;
	int fd;

	if (!partition_matches(dev, label))
		return -1;
	fd = open(dev, O_RDWR);
	if (fd < 0) {
		perror(dev);
		return -1;
	}
	if (ioctl(fd, MEMGETINFO, &mi) || mi.erasesize != MAX_BLOCK || mi.writesize != PAGE ||
	    mi.oobsize != OOB) {
		fprintf(stderr, "%s: unexpected geometry\n", dev);
		return -1;
	}
	*size = mi.size;
	return fd;
}

/* After the freeze. Returns only on failure: success ends in a reboot. */
static void serve_blocks(int conn, int kernel, unsigned int ksize, int rootfs, unsigned int rsize)
{
	static uint8_t data[MAX_BLOCK];
	char want[65], have[65];

	for (;;) {
		/* 'W', slot tag, block (BE32), first page index (BE32), flags (bit 0: ends the
		 * slot), the block's data, its SHA-256 in hex. */
		uint8_t head[11];
		uint32_t block, first_page;
		struct sha256 c;
		const char *err;
		char line[64];
		int fd, failed;
		unsigned int size;

		if (read_all(conn, head, 1))
			return;
		if (head[0] == 'R') {
			sync();
			reply(conn, "rebooting");
			reboot(RB_AUTOBOOT);
			return;
		}
		if (head[0] != 'W' || read_all(conn, head + 1, 10) ||
		    read_all(conn, data, sizeof(data)) || read_all(conn, want, 64))
			return;
		want[64] = 0;
		block = (uint32_t)head[2] << 24 | head[3] << 16 | head[4] << 8 | head[5];
		first_page = (uint32_t)head[6] << 24 | head[7] << 16 | head[8] << 8 | head[9];
		sha_init(&c);
		sha_update(&c, data, sizeof(data));
		sha_hex(&c, have);
		if (strcmp(want, have)) {
			reply(conn, "checksum mismatch");
			return;
		}
		if (head[1] == 'k') {
			fd = kernel;
			size = ksize;
		} else if (head[1] == 'r') {
			fd = rootfs;
			size = rsize;
		} else {
			reply(conn, "unknown slot");
			return;
		}
		err = write_block(fd, size, block, first_page, head[10] & 1, data, &failed);
		if (err && failed) {
			/* The host moves the rest of the slot past this block and carries on. */
			if (mark_bad(fd, block)) {
				snprintf(line, sizeof(line), "%s, and marking it bad failed", err);
				reply(conn, line);
				return;
			}
			snprintf(line, sizeof(line), "bad %s", err);
			reply(conn, line);
			continue;
		}
		if (err) {
			reply(conn, err);
			return;
		}
		reply(conn, "ok");
	}
}

static int __attribute__((unused)) do_serve(const char *port_arg, const char *token)
{
	struct sockaddr_in addr;
	struct timeval tv = { .tv_sec = WRITE_TIMEOUT_S };
	unsigned int ksize, rsize;
	char got[64];
	size_t tlen = strlen(token);
	int kernel, rootfs, lfd, conn, one = 1;

	if (tlen < 16 || tlen >= sizeof(got)) {
		fprintf(stderr, "bad token\n");
		return 2;
	}
	kernel = slot_open("/dev/mtd1", "kernel", &ksize);
	rootfs = slot_open("/dev/mtd2", "rootfs", &rsize);
	if (kernel < 0 || rootfs < 0)
		return 1;
	lfd = socket(AF_INET, SOCK_STREAM, 0);
	if (lfd < 0)
		return 1;
	setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(atoi(port_arg));
	if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) || listen(lfd, 1)) {
		perror("listen");
		return 1;
	}
	setsockopt(lfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

	/* Report success to the SSH session, then carry on detached from it. */
	printf("listening\n");
	fflush(stdout);
	if (fork() > 0)
		_exit(0);
	setsid();
	signal(SIGHUP, SIG_IGN);
	signal(SIGPIPE, SIG_IGN);
	close(0);
	close(1);
	close(2);

	conn = accept(lfd, NULL, NULL);
	if (conn < 0)
		return 1;		/* nobody came, and nothing was changed */
	setsockopt(conn, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	if (read_all(conn, got, tlen) || memcmp(got, token, tlen)) {
		reply(conn, "bad token");
		return 1;
	}
	if (release_watchdog("/dev/watchdog")) {
		reply(conn, "watchdog still running");
		return 1;
	}
	/* Everything but init and this process. Kernel threads ignore it. */
	kill(-1, SIGSTOP);
	reply(conn, "frozen");
	serve_blocks(conn, kernel, ksize, rootfs, rsize);
	kill(-1, SIGCONT);
	return 1;
}

/* --- layout: read-only --- */
#ifndef SYS_MTD
#define SYS_MTD "/sys/class/mtd"
#endif
#define LOADER_BLOCKS	16

/*
 * What the host needs to place the slots as the loader reads them: mtd0's size and bad
 * blocks (a bad-block-aware kernel grows mtd0 to hold 16 good blocks, the loader's
 * logical 0-15), the ptable from logical block 1, and the offsets of mtd1 and mtd2.
 */
static int do_layout(void)
{
	static uint8_t table[PAGE];
	struct mtd_info_user mi;
	unsigned int blk, blocks, good = 0, i;
	int fd, n, found = 0;

	if (!partition_matches("/dev/mtd0", "loader-diags"))
		return 1;
	fd = open("/dev/mtd0", O_RDONLY);
	if (fd < 0) {
		perror("/dev/mtd0");
		return 1;
	}
	if (ioctl(fd, MEMGETINFO, &mi) || mi.erasesize != MAX_BLOCK || mi.writesize != PAGE ||
	    mi.size < LOADER_BLOCKS * MAX_BLOCK || mi.size % MAX_BLOCK) {
		fprintf(stderr, "/dev/mtd0: unexpected geometry\n");
		return 1;
	}
	blocks = mi.size / MAX_BLOCK;
	printf("blocks0 %u\nbad0", blocks);
	for (blk = 0; blk < blocks; blk++) {
		long long pos = (long long)blk * MAX_BLOCK;

		if (ioctl(fd, MEMGETBADBLOCK, &pos) != 0) {
			printf(" %u", blk);
			continue;
		}
		if (good++ == 1 && !found) {
			if (pread(fd, table, sizeof(table), pos) != (ssize_t)sizeof(table)) {
				fprintf(stderr, "/dev/mtd0: cannot read the ptable\n");
				return 1;
			}
			found = 1;
		}
	}
	printf("\nptable ");
	if (!found) {
		fprintf(stderr, "/dev/mtd0: no second good block\n");
		return 1;
	}
	for (i = 0; i < sizeof(table); i++)
		printf("%02x", table[i]);
	printf("\n");
	for (n = 1; n <= 2; n++) {
		char path[64], value[32] = "";
		FILE *f;

		snprintf(path, sizeof(path), SYS_MTD "/mtd%d/offset", n);
		f = fopen(path, "r");
		if (!f || !fgets(value, sizeof(value), f)) {
			fprintf(stderr, "%s: cannot read\n", path);
			if (f)
				fclose(f);
			return 1;
		}
		fclose(f);
		value[strcspn(value, "\n")] = 0;
		printf("offset mtd%d %s\n", n, value);
	}
	printf("end\n");
	return fflush(stdout) ? 1 : 0;
}

#ifndef FLASH_AGENT_NO_MAIN
int main(int argc, char **argv)
{
	if (argc == 4 && !strcmp(argv[1], "hash"))
		return do_hash(argv[2], argv[3]);
	if (argc == 4 && !strcmp(argv[1], "serve"))
		return do_serve(argv[2], argv[3]);
	if (argc == 2 && !strcmp(argv[1], "layout"))
		return do_layout();
	fprintf(stderr, "usage: flash-agent hash /dev/mtdN LABEL | layout | serve PORT TOKEN\n");
	return 2;
}
#endif
