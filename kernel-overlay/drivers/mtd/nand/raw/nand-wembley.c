// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Sonos ZP120 (Wembley) raw-NAND glue — GPIO bus + stock pin wiring.
 *
 * Hardware (from the stock code and GPL nand_rincon.c):
 *   data window @ 0xF8000000 (8 bits wide)
 *   ALE = PA23, CLE = PA22, nCE = PC28, R/nB = PC29 (GPIO, PAR cleared)
 *   ST NAND256W3A2B: 32 MiB, 2048 blocks x 32 pages x 512+16 B (SLC)
 *
 * ECC:
 *   Mainline's software Hamming. Its small-page OOB layout (ECC bytes 0-3, 6 and 7, bad-block
 *   marker 4 and 5, free from 8) is the same as stock's, so factory bad-block markers keep
 *   working and the loader's stamps fit in the free bytes. The stock 2.4 kernel used an older
 *   column-parity table, so most pages it wrote fail mainline's check: never point this driver
 *   at partitions the stock kernel wrote. U-Boot reads the kernel slot without checking ECC.
 *
 * Bad blocks and partitions (docs/flash-layout.md "Bad blocks"):
 *   The loader takes a block as bad when OOB byte 5 of page 0 or page 1 isn't 0xff, numbers the
 *   good blocks across the chip, reads the ptable from good block 1 and reads every slot in
 *   those numbers, skipping bad blocks. With "wembley,ptable-partitions" in the node, this
 *   driver does the same and registers:
 *     mtd0 loader-diags  0 .. the 16th good block (read-only)
 *     mtd1 kernel        from there to the kernel slot's last block
 *     mtd2 rootfs        from there up to /data (block 1024), so a slot moved by bad blocks
 *                        into the spare blocks stays inside it
 *     mtd3 data          1024-2046
 *     mtd4 rootfs-slot   read-only: the rootfs slot's good blocks in order, as the loader
 *                        reads them; squashfs mounts it (root=/dev/mtdblock4)
 *   The flash agent writes mtd1 and mtd2 and checks their offsets against the same rule. If the
 *   table can't be read, or doesn't fit, the DTS partitions apply and mtd4 covers the good
 *   blocks of the DTS rootfs partition.
 */

#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/bitops.h>
#include <linux/gpio/consumer.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/mtd/mtd.h>
#include <linux/mtd/partitions.h>
#include <linux/mtd/rawnand.h>
#include <linux/mtd/nand-ecc-sw-hamming.h>

#include "wembley-ptable.h"


/* mtd4: a read-only view of the rootfs slot without its bad blocks. */
struct wembley_slot_view {
	struct mtd_info mtd;
	struct mtd_info *master;
	u32 *blocks;			/* physical block of each slot block */
};

struct wembley_nand_priv {
	struct wembley_slot_view view;
	struct mtd_partition parts[4];
	void __iomem *data;
	struct gpio_desc *ale;	/* address latch enable, high true */
	struct gpio_desc *cle;	/* command latch enable, high true */
	struct gpio_desc *nce;	/* chip enable, active low */
	struct gpio_desc *rb;	/* ready/busy, high = ready */
};

/* ------------------------------------------------------------------ */
/* GPIO bus ops (unchanged from the reverse-engineered stock wiring) */

static void wembley_nand_ctrl(struct nand_chip *chip, int cmd,
			      unsigned int ctrl)
{
	struct wembley_nand_priv *priv = nand_get_controller_data(chip);

	if (ctrl & NAND_CTRL_CHANGE) {
		gpiod_set_value(priv->cle, !!(ctrl & NAND_CLE));
		gpiod_set_value(priv->ale, !!(ctrl & NAND_ALE));
		gpiod_set_value(priv->nce, !!(ctrl & NAND_NCE));
	}
	if (cmd != NAND_CMD_NONE)
		writeb(cmd, priv->data);
}

static int wembley_nand_dev_ready(struct nand_chip *chip)
{
	struct wembley_nand_priv *priv = nand_get_controller_data(chip);

	return gpiod_get_value(priv->rb);
}

static void wembley_nand_read_buf(struct nand_chip *chip, u8 *buf, int len)
{
	struct wembley_nand_priv *priv = nand_get_controller_data(chip);

	readsb(priv->data, buf, len);
}

static void wembley_nand_write_buf(struct nand_chip *chip,
				   const u8 *buf, int len)
{
	struct wembley_nand_priv *priv = nand_get_controller_data(chip);

	writesb(priv->data, buf, len);
}

/* ------------------------------------------------------------------ */
/* Partitions where the loader reads the slots                          */

static int wembley_view_read(struct mtd_info *mtd, loff_t from, size_t len,
			     size_t *retlen, u_char *buf)
{
	struct wembley_slot_view *view = container_of(mtd, struct wembley_slot_view, mtd);
	int corrected = 0;

	*retlen = 0;
	while (len) {
		u32 index = (u32)(from / WM_BLOCK), at = (u32)(from % WM_BLOCK);
		size_t n = min_t(size_t, len, WM_BLOCK - at), got = 0;
		int ret = mtd_read(view->master, (loff_t)view->blocks[index] * WM_BLOCK + at,
				   n, &got, buf);

		*retlen += got;
		if (ret == -EUCLEAN)
			corrected = 1;
		else if (ret)
			return ret;
		if (got != n)
			return -EIO;
		from += n;
		buf += n;
		len -= n;
	}
	/* _read returns the most bitflips seen; mtd_read turns this into -EUCLEAN. */
	return corrected ? mtd->bitflip_threshold : 0;
}

/* Fills blocks[] (if given) with the first count good blocks from first, before end. */
static int wembley_good_blocks(struct mtd_info *mtd, u32 first, u32 end, u32 *blocks, u32 count)
{
	u32 b, n = 0;

	for (b = first; b < end && n < count; b++) {
		int bad = mtd_block_isbad(mtd, (loff_t)b * WM_BLOCK);

		if (bad < 0)
			return bad;
		if (!bad && blocks)
			blocks[n] = b;
		n += !bad;
	}
	return n;
}

static const char *const wembley_no_parsers[] = { NULL };

static int wembley_register_view(struct device *dev, struct wembley_nand_priv *priv,
				 struct mtd_info *master, u32 first, u32 end, u32 count)
{
	struct wembley_slot_view *view = &priv->view;
	int n;

	view->blocks = devm_kcalloc(dev, end - first, sizeof(u32), GFP_KERNEL);
	if (!view->blocks)
		return -ENOMEM;
	n = wembley_good_blocks(master, first, end, view->blocks, count ? count : end - first);
	if (n < 0)
		return n;
	if (count && n != count)
		return -ENOSPC;
	view->master = master;
	view->mtd.name = "rootfs-slot";
	view->mtd.type = MTD_NANDFLASH;
	view->mtd.flags = MTD_NO_ERASE;		/* read-only */
	view->mtd.size = (u64)n * WM_BLOCK;
	view->mtd.erasesize = WM_BLOCK;
	view->mtd.writesize = master->writesize;
	view->mtd.writebufsize = master->writesize;
	view->mtd.ecc_strength = master->ecc_strength;
	view->mtd.bitflip_threshold = master->bitflip_threshold;
	view->mtd._read = wembley_view_read;
	view->mtd.owner = THIS_MODULE;
	view->mtd.dev.parent = dev;
	dev_info(dev, "rootfs-slot: %d blocks from block %u\n", n, n ? view->blocks[0] : 0);
	return mtd_device_parse_register(&view->mtd, wembley_no_parsers, NULL, NULL, 0);
}

static int wembley_isbad(void *ctx, unsigned int block)
{
	int bad = mtd_block_isbad(ctx, (loff_t)block * WM_BLOCK);

	return bad < 0 ? bad : !!bad;
}

/*
 * The partitions from the ptable, as described at the top (placement: wembley-ptable.h).
 * Returns the rootfs slot length in blocks, or a negative error (then the DTS partitions apply).
 */
static int wembley_ptable_partitions(struct device *dev, struct wembley_nand_priv *priv,
				     struct mtd_info *mtd, unsigned int *rootfs_first)
{
	struct wm_slots slots;
	struct wm_place place;
	unsigned char *table;
	long at;
	size_t got;
	int ret;

	at = wm_good(wembley_isbad, mtd, 1, WM_LOADER_BLOCKS * 2);
	if (at < 0)
		return at == -1 ? -ENOSPC : (int)at;
	table = kmalloc(WM_PTABLE_SIZE, GFP_KERNEL);
	if (!table)
		return -ENOMEM;
	ret = mtd_read(mtd, (loff_t)at * WM_BLOCK, WM_PTABLE_SIZE, &got, table);
	if ((ret && ret != -EUCLEAN) || got != WM_PTABLE_SIZE) {
		kfree(table);
		return ret && ret != -EUCLEAN ? ret : -EIO;
	}
	ret = wm_parse_ptable(table, &slots);
	kfree(table);
	if (ret) {
		dev_warn(dev, "%s in block %ld\n", ret == -1 ? "no ptable" : "a ptable that isn't this firmware's", at);
		return -EINVAL;
	}
	ret = wm_place_slots(wembley_isbad, mtd, &slots, &place);
	if (ret < 0)
		return ret;
	if (ret) {
		dev_err(dev, "too few good blocks before /data for slots of %u and %u\n", slots.kl, slots.rl);
		return -ENOSPC;
	}

	priv->parts[0] = (struct mtd_partition){
		.name = "loader-diags", .offset = 0,
		.size = (u64)place.loader_end * WM_BLOCK,
		.mask_flags = MTD_WRITEABLE,
	};
	priv->parts[1] = (struct mtd_partition){
		.name = "kernel", .offset = (u64)place.loader_end * WM_BLOCK,
		.size = (u64)(place.kernel_end - place.loader_end) * WM_BLOCK,
	};
	priv->parts[2] = (struct mtd_partition){
		.name = "rootfs", .offset = (u64)place.kernel_end * WM_BLOCK,
		.size = (u64)(WM_DATA_START - place.kernel_end) * WM_BLOCK,
	};
	priv->parts[3] = (struct mtd_partition){
		.name = "data", .offset = (u64)WM_DATA_START * WM_BLOCK,
		.size = (u64)(WM_DATA_END - WM_DATA_START) * WM_BLOCK,
	};
	dev_info(dev, "ptable: kernel slot %u+%u ends at block %u, rootfs slot %u+%u at %u-%u, %u spare\n",
		 slots.ks, slots.kl, place.kernel_end - 1, slots.rs, slots.rl, place.rootfs_first,
		 place.rootfs_last, place.spare);
	*rootfs_first = place.rootfs_first;
	return slots.rl;
}

static int wembley_register(struct device *dev, struct wembley_nand_priv *priv,
			    struct mtd_info *mtd)
{
	struct mtd_info *rootfs;
	u32 first, end;
	int rl, ret;

	rl = -ENOENT;
	if (of_property_read_bool(dev->of_node, "wembley,ptable-partitions"))
		rl = wembley_ptable_partitions(dev, priv, mtd, &first);
	if (rl > 0) {
		/* Given partitions only: the DTS ones are the fallback. */
		ret = mtd_device_parse_register(mtd, wembley_no_parsers, NULL, priv->parts, 4);
		if (ret)
			return ret;
		end = WM_DATA_START;
	} else {
		ret = mtd_device_parse_register(mtd, NULL, NULL, NULL, 0);
		if (ret)
			return ret;
		rootfs = get_mtd_device_nm("rootfs");
		if (IS_ERR(rootfs)) {
			dev_err(dev, "no rootfs partition, no rootfs-slot\n");
			return 0;
		}
		first = (u32)(mtd_get_master_ofs(rootfs, 0) / WM_BLOCK);
		end = first + (u32)(rootfs->size / WM_BLOCK);
		put_mtd_device(rootfs);
		rl = 0;
	}
	ret = wembley_register_view(dev, priv, mtd, first, end, rl);
	if (ret)
		dev_err(dev, "rootfs-slot not registered: %d\n", ret);
	return 0;	/* mtd0-3 stand; the boot fails clearly at root= if mtd4 is missing */
}

/* ------------------------------------------------------------------ */

static int wembley_nand_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct wembley_nand_priv *priv;
	struct nand_chip *chip;
	struct mtd_info *mtd;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	chip = devm_kzalloc(dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;
	mtd = nand_to_mtd(chip);

	priv->data = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(priv->data))
		return PTR_ERR(priv->data);

	/* Control GPIOs (stock pins: PA23=ALE, PA22=CLE, PC28=nCE,
	 * PC29=R/nB; levels per nand_rincon.c). Names match the dts
	 * gpios property order: ale, cle, nce, rb. */
	priv->ale = devm_gpiod_get(dev, "ale", GPIOD_OUT_LOW);
	if (IS_ERR(priv->ale))
		return PTR_ERR(priv->ale);
	priv->cle = devm_gpiod_get(dev, "cle", GPIOD_OUT_LOW);
	if (IS_ERR(priv->cle))
		return PTR_ERR(priv->cle);
	priv->nce = devm_gpiod_get(dev, "nce", GPIOD_OUT_LOW); /* inactive */
	if (IS_ERR(priv->nce))
		return PTR_ERR(priv->nce);
	priv->rb = devm_gpiod_get(dev, "rb", GPIOD_IN);
	if (IS_ERR(priv->rb))
		return PTR_ERR(priv->rb);

	nand_set_controller_data(chip, priv);
	nand_set_flash_node(chip, dev->of_node);

	/* Generic legacy data ops (nand_read_byte/write_byte/read_word) read
	 * through IO_ADDR_R/W — defaults are NULL, which oopsed the very first
	 * READ ID: "NULL pointer dereference ... nand_read_byte+0xc" with
	 * DAR=0 out of nand_readid_op. Point them at the data latch. */
	chip->legacy.IO_ADDR_R = priv->data;
	chip->legacy.IO_ADDR_W = priv->data;

	chip->legacy.cmd_ctrl	= wembley_nand_ctrl;
	chip->legacy.dev_ready	= wembley_nand_dev_ready;
	chip->legacy.read_buf	= wembley_nand_read_buf;
	chip->legacy.write_buf	= wembley_nand_write_buf;

	/* The loader checks the marker in pages 0 and 1; mainline would check only page
	 * 0 for this chip. Marking a block bad then writes both. */
	chip->options = NAND_NO_SUBPAGE_WRITE | NAND_BBM_FIRSTPAGE | NAND_BBM_SECONDPAGE;

	mtd->name = "wembley-nand";
	mtd->dev.parent = dev;

	/*
	 * ECC comes from the DTS: nand-ecc-mode = "soft" selects mainline's software Hamming, whose
	 * bytes equal the stock loader's on pages it wrote. Stock kernel
	 * pages differ, so don't point this at stock partitions (see the top of this file).
	 *
	 * BBM position kept at the stock byte (4/5) so factory markers
	 * are honoured; see nand_rincon_oobinfo.
	 */
	chip->badblockpos = 5;

	ret = nand_scan(chip, 1);
	if (ret)
		return ret;

	return wembley_register(dev, priv, mtd);
}

static const struct of_device_id wembley_nand_of_match[] = {
	{ .compatible = "sonos,nand-rincon" },
	{},
};
MODULE_DEVICE_TABLE(of, wembley_nand_of_match);

static struct platform_driver wembley_nand_driver = {
	.driver = {
		.name = "wembley-nand",
		.of_match_table = wembley_nand_of_match,
	},
	.probe = wembley_nand_probe,
};
module_platform_driver(wembley_nand_driver);

MODULE_AUTHOR("Stefan Larsson");
MODULE_DESCRIPTION("NAND glue for Sonos ZP120 (Wembley), mainline soft Hamming ECC");
MODULE_LICENSE("GPL");