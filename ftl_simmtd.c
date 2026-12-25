// SPDX-License-Identifier: GPL-2.0
/*
 * cowftl_simmtd: the ftl_sim NAND model as an MTD device.
 *
 * Gives cowftl (or anything else that uses MTD) a raw NAND with the rules
 * enforced (program once, in order, erase before reuse) and a power-cut
 * switch, so crash recovery can be tested in a real kernel:
 *
 *   modprobe cowftl_simmtd nblocks=512 ppb=64 page_size=4096
 *   echo N > /sys/module/cowftl_simmtd/parameters/cut_after   # arm
 *   ...    # after N more program/erase ops the medium tears that op and dies
 *   echo 1 > /sys/module/cowftl_simmtd/parameters/power_on    # restore
 *   cat /sys/module/cowftl_simmtd/parameters/violations       # must be 0
 *   echo 1 > .../fail_erase_all  # wedged controller: every erase fails
 *   cat .../bad_blocks           # blocks marked bad on this medium
 *   echo 1 > .../forget_marks    # drop markbad's marks, as apple_mtd does
 *                                # at every attach (factory bad stays)
 *
 * The callback parameters work on the loaded medium only (sysfs); given on
 * the insmod command line they are refused (-ENODEV) instead of touching a
 * medium that does not exist yet.
 *
 * The medium survives rmmod/insmod of cowftl (it lives in this module).
 */
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mtd/mtd.h>
#include <linux/vmalloc.h>
#include "ftl_sim.h"

static unsigned int p_nblocks = 256;
module_param_named(nblocks, p_nblocks, uint, 0444);
static unsigned int p_ppb = 64;
module_param_named(ppb, p_ppb, uint, 0444);
static unsigned int p_page = 4096;
module_param_named(page_size, p_page, uint, 0444);
static unsigned int p_seed = 1;
module_param_named(seed, p_seed, uint, 0444);
static char *p_name = "cowftl-sim";
module_param_named(name, p_name, charp, 0444);
MODULE_PARM_DESC(name, "MTD name (tests use apple-nand to check cowftl's refusal)");

static struct ftl_sim *sim;
static struct mtd_info simmtd;
static DEFINE_MUTEX(sim_lock);

static int cut_set(const char *val, const struct kernel_param *kp)
{
	long long n;
	int ret = kstrtoll(val, 0, &n);

	if (ret)
		return ret;
	if (!sim)
		return -ENODEV;
	mutex_lock(&sim_lock);
	ftl_sim_cut_after(sim, n);
	mutex_unlock(&sim_lock);
	pr_notice("cowftl_simmtd: power cut armed after %lld ops\n", n);
	return 0;
}

static int cut_get(char *buf, const struct kernel_param *kp)
{
	if (!sim)
		return -ENODEV;
	return sysfs_emit(buf, "%lld dead=%d\n", (long long)sim->cut_after, sim->dead);
}

static const struct kernel_param_ops cut_ops = { .set = cut_set, .get = cut_get };
module_param_cb(cut_after, &cut_ops, NULL, 0644);

static int power_set(const char *val, const struct kernel_param *kp)
{
	if (!sim)
		return -ENODEV;
	mutex_lock(&sim_lock);
	ftl_sim_power_on(sim);
	mutex_unlock(&sim_lock);
	pr_notice("cowftl_simmtd: power restored\n");
	return 0;
}

static const struct kernel_param_ops power_ops = { .set = power_set };
module_param_cb(power_on, &power_ops, NULL, 0200);

static int viol_get(char *buf, const struct kernel_param *kp)
{
	if (!sim)
		return -ENODEV;
	return sysfs_emit(buf, "%llu\n", (unsigned long long)sim->violations);
}

static const struct kernel_param_ops viol_ops = { .get = viol_get };
module_param_cb(violations, &viol_ops, NULL, 0444);

static int ops_get(char *buf, const struct kernel_param *kp)
{
	if (!sim)
		return -ENODEV;
	return sysfs_emit(buf, "%llu\n", (unsigned long long)sim->ops);
}

static const struct kernel_param_ops ops_ops = { .get = ops_get };
module_param_cb(ops, &ops_ops, NULL, 0444);

static int io_stats_get(char *buf, const struct kernel_param *kp)
{
	if (!sim)
		return -ENODEV;
	return sysfs_emit(buf, "reads=%llu progs=%llu erases=%llu\n",
			  (unsigned long long)sim->nread,
			  (unsigned long long)sim->nprog,
			  (unsigned long long)sim->nerase);
}

static const struct kernel_param_ops io_stats_ops = { .get = io_stats_get };
module_param_cb(io_stats, &io_stats_ops, NULL, 0444);

static int wedge_set(const char *val, const struct kernel_param *kp)
{
	bool on;
	int ret = kstrtobool(val, &on);

	if (ret)
		return ret;
	if (!sim)
		return -ENODEV;
	mutex_lock(&sim_lock);
	sim->fail_erase_all = on;
	mutex_unlock(&sim_lock);
	pr_notice("cowftl_simmtd: %s\n",
		  on ? "every erase fails (wedged controller)" : "erases work again");
	return 0;
}

static int wedge_get(char *buf, const struct kernel_param *kp)
{
	if (!sim)
		return -ENODEV;
	return sysfs_emit(buf, "%d\n", sim->fail_erase_all);
}

static const struct kernel_param_ops wedge_ops = { .set = wedge_set, .get = wedge_get };
module_param_cb(fail_erase_all, &wedge_ops, NULL, 0644);

/* echo N > fail_log: the next cowftl log page with N entries or more fails; 0 again when it has */
static int fail_log_set(const char *val, const struct kernel_param *kp)
{
	u32 n;
	int ret = kstrtou32(val, 0, &n);

	if (ret)
		return ret;
	if (!sim)
		return -ENODEV;
	mutex_lock(&sim_lock);
	sim->fail_log_ents = n;
	mutex_unlock(&sim_lock);
	return 0;
}

static int fail_log_get(char *buf, const struct kernel_param *kp)
{
	if (!sim)
		return -ENODEV;
	return sysfs_emit(buf, "%u\n", sim->fail_log_ents);
}

static const struct kernel_param_ops fail_log_ops = { .set = fail_log_set, .get = fail_log_get };
module_param_cb(fail_log, &fail_log_ops, NULL, 0644);

static int bad_get(char *buf, const struct kernel_param *kp)
{
	u32 i, n = 0;

	if (!sim)
		return -ENODEV;
	mutex_lock(&sim_lock);
	for (i = 0; i < sim->nblocks; i++)
		n += sim->bad[i];
	mutex_unlock(&sim_lock);
	return sysfs_emit(buf, "%u\n", n);
}

static const struct kernel_param_ops bad_ops = { .get = bad_get };
module_param_cb(bad_blocks, &bad_ops, NULL, 0444);

static int forget_set(const char *val, const struct kernel_param *kp)
{
	if (!sim)
		return -ENODEV;
	mutex_lock(&sim_lock);
	ftl_sim_forget_marks(sim);
	mutex_unlock(&sim_lock);
	pr_notice("cowftl_simmtd: bad-block marks forgotten (like an apple_mtd re-attach)\n");
	return 0;
}

static const struct kernel_param_ops forget_ops = { .set = forget_set };
module_param_cb(forget_marks, &forget_ops, NULL, 0200);


/*
 * Like apple_ftl.mtd_write=0 in the Pico's backup loader: the MTD loses
 * MTD_WRITEABLE, so UBI attaches it in read-only mode. Takes effect at the
 * next attach (UBI and cowftl read the flag then).
 */
static int wp_set(const char *val, const struct kernel_param *kp)
{
	bool on;
	int ret = kstrtobool(val, &on);

	if (ret)
		return ret;
	if (!sim)
		return -ENODEV;
	mutex_lock(&sim_lock);
	if (on)
		simmtd.flags &= ~MTD_WRITEABLE;
	else
		simmtd.flags |= MTD_WRITEABLE;
	mutex_unlock(&sim_lock);
	pr_notice("cowftl_simmtd: %s\n", on ? "write-protected" : "writeable");
	return 0;
}

static int wp_get(char *buf, const struct kernel_param *kp)
{
	if (!sim)
		return -ENODEV;
	return sysfs_emit(buf, "%d\n", !(simmtd.flags & MTD_WRITEABLE));
}

static const struct kernel_param_ops wp_ops = { .set = wp_set, .get = wp_get };
module_param_cb(write_protect, &wp_ops, NULL, 0644);

static int simmtd_read(struct mtd_info *mtd, loff_t from, size_t len,
		       size_t *retlen, u_char *buf)
{
	u32 page = mtd_div_by_ws(from, mtd), off = mtd_mod_by_ws(from, mtd);
	unsigned int maxflips = 0;
	bool eccfail = false;
	int ret = 0;

	mutex_lock(&sim_lock);
	while (len) {
		u32 n = min_t(size_t, len, mtd->writesize - off);

		ret = ftl_sim_ops.read(sim, page, off, buf, n);
		if (ret == -EBADMSG) {
			/* like real NAND: the data is returned, flagged uncorrectable */
			mtd->ecc_stats.failed++;
			eccfail = true;
		} else if (ret < 0) {
			break;
		} else if (ret > 0) {
			mtd->ecc_stats.corrected++;
			maxflips = 1;
		}
		ret = 0;
		*retlen += n;
		buf += n;
		len -= n;
		off = 0;
		page++;
	}
	mutex_unlock(&sim_lock);
	if (ret)
		return ret;
	return eccfail ? -EBADMSG : maxflips;
}

static int simmtd_write(struct mtd_info *mtd, loff_t to, size_t len,
			size_t *retlen, const u_char *buf)
{
	u32 page = mtd_div_by_ws(to, mtd);
	int ret = 0;

	if (mtd_mod_by_ws(to, mtd) || mtd_mod_by_ws(len, mtd))
		return -EINVAL;
	mutex_lock(&sim_lock);
	while (len) {
		ret = ftl_sim_ops.prog(sim, page, buf);
		if (ret)
			break;
		*retlen += mtd->writesize;
		buf += mtd->writesize;
		len -= mtd->writesize;
		page++;
	}
	mutex_unlock(&sim_lock);
	return ret;
}

static int simmtd_erase(struct mtd_info *mtd, struct erase_info *instr)
{
	u32 blk = mtd_div_by_eb(instr->addr, mtd);
	u32 n = mtd_div_by_eb(instr->len, mtd);
	int ret = 0;

	mutex_lock(&sim_lock);
	for (; n; n--, blk++) {
		ret = ftl_sim_ops.erase(sim, blk);
		if (ret) {
			instr->fail_addr = (loff_t)blk * mtd->erasesize;
			break;
		}
	}
	mutex_unlock(&sim_lock);
	return ret;
}

static int simmtd_isbad(struct mtd_info *mtd, loff_t ofs)
{
	return ftl_sim_ops.isbad(sim, mtd_div_by_eb(ofs, mtd));
}

static int simmtd_markbad(struct mtd_info *mtd, loff_t ofs)
{
	int ret;

	mutex_lock(&sim_lock);
	ret = ftl_sim_ops.markbad(sim, mtd_div_by_eb(ofs, mtd));
	mutex_unlock(&sim_lock);
	return ret;
}

static int __init simmtd_init(void)
{
	int ret;

	if (!is_power_of_2(p_page) || p_page < 512 || p_ppb < 4 || p_nblocks < 16)
		return -EINVAL;
	sim = ftl_sim_create(p_page, p_ppb, p_nblocks, p_seed);
	if (!sim)
		return -ENOMEM;
	simmtd.name = p_name;
	simmtd.type = MTD_NANDFLASH;
	simmtd.flags = MTD_CAP_NANDFLASH;
	simmtd.size = (u64)p_nblocks * p_ppb * p_page;
	simmtd.erasesize = p_ppb * p_page;
	simmtd.writesize = p_page;
	simmtd.writebufsize = p_page;
	simmtd.oobsize = 0;	/* like apple_mtd: all metadata in-band */
	simmtd.ecc_strength = 1;
	simmtd.bitflip_threshold = 1;
	simmtd.owner = THIS_MODULE;
	simmtd._read = simmtd_read;
	simmtd._write = simmtd_write;
	simmtd._erase = simmtd_erase;
	simmtd._block_isbad = simmtd_isbad;
	simmtd._block_markbad = simmtd_markbad;
	ret = mtd_device_register(&simmtd, NULL, 0);
	if (ret) {
		ftl_sim_destroy(sim);
		return ret;
	}
	pr_info("cowftl_simmtd: %u blocks x %u pages x %u bytes (%llu MiB)\n",
		p_nblocks, p_ppb, p_page, (unsigned long long)simmtd.size >> 20);
	return 0;
}

static void __exit simmtd_exit(void)
{
	WARN_ON(mtd_device_unregister(&simmtd));
	pr_info("cowftl_simmtd: %llu NAND rule violations\n",
		(unsigned long long)sim->violations);
	ftl_sim_destroy(sim);
}

module_init(simmtd_init);
module_exit(simmtd_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Simulated raw NAND (MTD) with power-cut injection for cowftl tests");
