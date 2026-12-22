/* Early RAM-boot init. Never writes to MTD; fail closed on setup errors. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

static void fail(const char *what)
{
	dprintf(2, "safe-init: %s: %s; halted, no fallback to flash init\n",
		what, strerror(errno));
	for (;;) pause();
}

int main(void)
{
	int i;
	if (mount("devtmpfs", "/dev", "devtmpfs", MS_NOSUID, NULL))
		fail("mount devtmpfs");
	/* mtd4 is the rootfs slot without its bad blocks, as the loader reads it (nand-wembley.c). */
	for (i = 0; i < 30; i++) {
		if (!access("/dev/mtdblock4", F_OK)) break;
		sleep(1);
	}
	if (i == 30) { errno = ENOENT; fail("wait for mtdblock4"); }
	if (mount("/dev/mtdblock4", "/newroot", "squashfs",
		  MS_RDONLY | MS_NOSUID, NULL))
		fail("mount read-only root");
	if (mount("/safe-inittab", "/newroot/etc/inittab", NULL, MS_BIND, NULL))
		fail("bind safe inittab");
#ifdef WEMBLEY_RAMBOOT_TEST
	/* Bench kernels only: a newer rootfs's boot programs from the initramfs, read-only on
	 * /mnt, which such a build's inittab starts in place of the NAND ones. */
	if (mount("/test", "/newroot/mnt", NULL, MS_BIND, NULL))
		fail("bind test programs");
	if (mount(NULL, "/newroot/mnt", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY | MS_NOSUID, NULL))
		fail("remount test programs read-only");
#endif
	if (mount("/dev", "/newroot/dev", NULL, MS_MOVE, NULL))
		fail("move devtmpfs");
	if (chdir("/newroot")) fail("chdir newroot");
	if (mount(".", "/", NULL, MS_MOVE, NULL)) fail("move root");
	if (chroot(".")) fail("chroot");
	if (chdir("/")) fail("chdir root");
	execl("/sbin/init", "init", (char *)NULL);
	fail("exec init");
	return 1;
}
