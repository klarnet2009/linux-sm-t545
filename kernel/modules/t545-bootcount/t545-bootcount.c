// SPDX-License-Identifier: GPL-2.0
/*
 * SM-T545: clear the stage1 chain loader's boot counter once Android is up.
 *
 * The chain loader counts boots in its scratch page (DT t545-scratch@a0f00000, no-map) and keeps the initramfs in its debug
 * init from the second boot on, until something resets the count after a successful boot (a clean reboot resets it too).
 * This replaces "devmem 0xa0f00004 4 0" in the vendor setup script, which needs /dev/mem and CAP_SYS_RAWIO (SELinux).
 * Loaded by init at sys.boot_completed=1; it does its work in init and stays loaded (nothing else to do).
 */
#include <linux/io.h>
#include <linux/module.h>

#define T545_SCRATCH	0xa0f00000UL
#define T545_S_MAGIC	0x54353435u	/* st[0], written by the chain loader */

static int __init t545_bootcount_init(void)
{
	void __iomem *st = ioremap(T545_SCRATCH, 0x20);
	u32 magic, count;

	if (!st)
		return -ENOMEM;
	magic = readl(st);
	count = readl(st + 4);
	if (magic == T545_S_MAGIC)
		writel(0, st + 4);
	iounmap(st);
	pr_info("t545_bootcount: magic %08x, count %u -> %s\n", magic, count,
		magic == T545_S_MAGIC ? "cleared" : "not the chain loader's page, left alone");
	return 0;
}

static void __exit t545_bootcount_exit(void)
{
}

module_init(t545_bootcount_init);
module_exit(t545_bootcount_exit);
MODULE_DESCRIPTION("SM-T545 chain loader boot counter reset");
MODULE_LICENSE("GPL");
