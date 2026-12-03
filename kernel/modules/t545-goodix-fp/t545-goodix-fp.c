// SPDX-License-Identifier: GPL-2.0-only
/*
 * Out-of-tree Goodix GW32J1 secure-mode fingerprint GPIO/Netlink/sysfs driver
 * for Samsung SM-T545 (SDM670) on mainline Linux 6.19.10.
 *
 * SPI15 (0xa9c000, GPIO 81-84) is hardware XPU-locked to TrustZone and driven
 * solely by the securefp TA via sec_tzspi_*. This driver NEVER touches SPI15
 * or GPIO 81-84; it manages only power (PCAL6524 pin 6), reset (PCAL6524 pin 15),
 * IRQ (TLMM GPIO 5), /dev/goodix_fp ioctls, Netlink route 25, and
 * /sys/class/fingerprint/fingerprint/* sysfs attributes.
 */

#define pr_fmt(fmt) "t545-goodix-fp: " fmt

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/gpio/consumer.h>
#include <linux/gpio/driver.h>
#include <linux/gpio/machine.h>
#include <linux/interrupt.h>
#include <linux/delay.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/device.h>
#include <linux/netlink.h>
#include <net/sock.h>
#include <net/netlink.h>

#define GF_DEV_NAME		"goodix_fp"
#define GF_NETLINK_ROUTE	25
#define MAX_NL_MSG_LEN		16

#define GF_IOC_MAGIC		'g'
#define GF_IOC_INIT		_IOR(GF_IOC_MAGIC, 0, u8)
#define GF_IOC_EXIT		_IO(GF_IOC_MAGIC, 1)
#define GF_IOC_RESET		_IO(GF_IOC_MAGIC, 2)
#define GF_IOC_ENABLE_IRQ	_IO(GF_IOC_MAGIC, 3)
#define GF_IOC_DISABLE_IRQ	_IO(GF_IOC_MAGIC, 4)
#define GF_IOC_ENABLE_SPI_CLK	_IOW(GF_IOC_MAGIC, 5, uint32_t)
#define GF_IOC_DISABLE_SPI_CLK	_IO(GF_IOC_MAGIC, 6)
#define GF_IOC_ENABLE_POWER	_IO(GF_IOC_MAGIC, 7)
#define GF_IOC_DISABLE_POWER	_IO(GF_IOC_MAGIC, 8)
#define GF_IOC_ENTER_SLEEP_MODE	_IO(GF_IOC_MAGIC, 10)
#define GF_IOC_GET_FW_INFO	_IOR(GF_IOC_MAGIC, 11, u8)
#define GF_IOC_REMOVE		_IO(GF_IOC_MAGIC, 12)
#define GF_IOC_SET_SENSOR_TYPE	_IOW(GF_IOC_MAGIC, 18, unsigned int)
#define GF_IOC_POWER_CONTROL	_IOW(GF_IOC_MAGIC, 19, unsigned int)
#define GF_IOC_SPEEDUP		_IOW(GF_IOC_MAGIC, 20, unsigned int)
#define GF_IOC_SET_LOCKSCREEN	_IOW(GF_IOC_MAGIC, 21, unsigned int)
#define GF_IOC_GET_ORIENT	_IOR(GF_IOC_MAGIC, 22, unsigned int)

enum gf_netlink_cmd {
	GF_NETLINK_TEST = 0,
	GF_NETLINK_IRQ = 1,
	GF_NETLINK_SCREEN_OFF = 2,
	GF_NETLINK_SCREEN_ON = 3,
};

enum {
	SENSOR_OOO = -2,
	SENSOR_UNKNOWN = -1,
	SENSOR_FAILED = 0,
	SENSOR_VIPER = 1,
	SENSOR_RAPTOR = 2,
	SENSOR_EGIS = 3,
	SENSOR_VIPER_WOG = 4,
	SENSOR_NAMSAN = 5,
	SENSOR_GOODIX = 6,
	SENSOR_QBT2000 = 7,
	SENSOR_MAXIMUM = 8,
};

static const char *const sensor_status[] = {
	"ooo", "unknown", "failed", "viper", "raptor",
	"egis", "viper_wog", "namsan", "goodix", "qbt2000"
};

struct t545_gf_dev {
	struct device *dev;
	struct miscdevice misc;
	struct class *fp_class;
	struct device *fp_sysfs_dev;

	struct gpio_desc *pwr_gpio;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *irq_gpio;
	int irq;

	struct sock *nl_sk;
	u32 pid;

	struct mutex lock;
	bool irq_enabled;
	bool ldo_onoff;
	bool clk_enabled;
	u8 system_status;
	int sensortype;
	u32 orient;
	u32 spi_speed;
	int interrupt_count;
	int reset_count;
	const char *chipid;
};

static struct t545_gf_dev *g_gf;
static struct platform_device *fallback_pdev;
static struct gpiod_lookup_table *fallback_lookup;

/* ==================== Netlink ==================== */

static void gf_netlink_send(struct t545_gf_dev *gf, int command)
{
	struct nlmsghdr *nlh;
	struct sk_buff *skb;
	int ret;

	if (!gf->nl_sk || !gf->pid)
		return;

	skb = nlmsg_new(MAX_NL_MSG_LEN, GFP_ATOMIC);
	if (!skb)
		return;

	nlh = nlmsg_put(skb, 0, 0, 0, MAX_NL_MSG_LEN, 0);
	if (!nlh) {
		kfree_skb(skb);
		return;
	}
	NETLINK_CB(skb).portid = 0;
	NETLINK_CB(skb).dst_group = 0;
	memset(nlmsg_data(nlh), 0, MAX_NL_MSG_LEN);
	*(char *)nlmsg_data(nlh) = (char)command;

	ret = netlink_unicast(gf->nl_sk, skb, gf->pid, MSG_DONTWAIT);
	if (ret < 0)
		pr_debug("netlink_unicast(pid=%u, cmd=%d) ret=%d\n",
			 gf->pid, command, ret);
}

static void gf_netlink_recv(struct sk_buff *__skb)
{
	struct nlmsghdr *nlh;

	if (!g_gf || !__skb || __skb->len < NLMSG_HDRLEN)
		return;
	nlh = nlmsg_hdr(__skb);
	g_gf->pid = nlh->nlmsg_pid;
	pr_info("netlink registered pid=%u\n", g_gf->pid);
}

/* ==================== Hardware Control ==================== */

static void gf_enable_irq_locked(struct t545_gf_dev *gf)
{
	if (!gf->irq || gf->irq_enabled)
		return;
	enable_irq(gf->irq);
	enable_irq_wake(gf->irq);
	gf->irq_enabled = true;
}

static void gf_disable_irq_locked(struct t545_gf_dev *gf)
{
	if (!gf->irq || !gf->irq_enabled)
		return;
	disable_irq_wake(gf->irq);
	disable_irq(gf->irq);
	gf->irq_enabled = false;
}

static void gf_power_control_locked(struct t545_gf_dev *gf, bool on)
{
	if (on && !gf->ldo_onoff) {
		gpiod_set_value_cansleep(gf->pwr_gpio, 1);
		msleep(11);
		gpiod_set_value_cansleep(gf->reset_gpio, 1);
		gf->ldo_onoff = true;
		pr_info("power ON\n");
	} else if (!on && gf->ldo_onoff) {
		gpiod_set_value_cansleep(gf->reset_gpio, 0);
		msleep(11);
		gpiod_set_value_cansleep(gf->pwr_gpio, 0);
		gf->ldo_onoff = false;
		pr_info("power OFF\n");
	}
}

static void gf_hw_reset_locked(struct t545_gf_dev *gf, unsigned int delay_ms)
{
	gpiod_set_value_cansleep(gf->reset_gpio, 0);
	msleep(3);
	gpiod_set_value_cansleep(gf->reset_gpio, 1);
	if (delay_ms)
		msleep(delay_ms);
	gf->reset_count++;
}

static irqreturn_t gf_irq_handler(int irq, void *data)
{
	struct t545_gf_dev *gf = data;

	gf->interrupt_count++;
	pr_debug("IRQ #%d\n", gf->interrupt_count);
	pm_wakeup_event(gf->dev, 1000);
	gf_netlink_send(gf, GF_NETLINK_IRQ);
	return IRQ_HANDLED;
}

/* ==================== Sysfs (/sys/class/fingerprint/fingerprint/*) ==================== */

static ssize_t bfs_values_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct t545_gf_dev *gf = dev_get_drvdata(dev);
	return sysfs_emit(buf, "\"FP_SPICLK\":\"%u\"\n", gf->spi_speed);
}

static ssize_t type_check_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct t545_gf_dev *gf = dev_get_drvdata(dev);
	return sysfs_emit(buf, "%d\n", gf->sensortype);
}

static ssize_t vendor_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "GOODIX\n");
}

static ssize_t name_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct t545_gf_dev *gf = dev_get_drvdata(dev);
	return sysfs_emit(buf, "%s\n", gf->chipid);
}

static ssize_t adm_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "1\n");
}

static ssize_t intcnt_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct t545_gf_dev *gf = dev_get_drvdata(dev);
	return sysfs_emit(buf, "%d\n", gf->interrupt_count);
}

static ssize_t intcnt_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct t545_gf_dev *gf = dev_get_drvdata(dev);
	if (sysfs_streq(buf, "c"))
		gf->interrupt_count = 0;
	return count;
}

static ssize_t resetcnt_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct t545_gf_dev *gf = dev_get_drvdata(dev);
	return sysfs_emit(buf, "%d\n", gf->reset_count);
}

static ssize_t resetcnt_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct t545_gf_dev *gf = dev_get_drvdata(dev);
	if (sysfs_streq(buf, "c"))
		gf->reset_count = 0;
	return count;
}

static DEVICE_ATTR_RO(bfs_values);
static DEVICE_ATTR_RO(type_check);
static DEVICE_ATTR_RO(vendor);
static DEVICE_ATTR_RO(name);
static DEVICE_ATTR_RO(adm);
static DEVICE_ATTR_RW(intcnt);
static DEVICE_ATTR_RW(resetcnt);

static struct attribute *fp_sysfs_attrs[] = {
	&dev_attr_bfs_values.attr,
	&dev_attr_type_check.attr,
	&dev_attr_vendor.attr,
	&dev_attr_name.attr,
	&dev_attr_adm.attr,
	&dev_attr_intcnt.attr,
	&dev_attr_resetcnt.attr,
	NULL,
};
ATTRIBUTE_GROUPS(fp_sysfs);

/* ==================== Char Device (/dev/goodix_fp) ==================== */

static int gf_open(struct inode *inode, struct file *filp)
{
	filp->private_data = g_gf;
	return 0;
}

static int gf_release(struct inode *inode, struct file *filp)
{
	return 0;
}

static long gf_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct t545_gf_dev *gf = filp->private_data;
	u8 route = GF_NETLINK_ROUTE;
	u8 fw_info = 1;
	unsigned int val = 0;
	int ret = 0;

	if (!gf || _IOC_TYPE(cmd) != GF_IOC_MAGIC)
		return -EINVAL;

	mutex_lock(&gf->lock);
	switch (cmd) {
	case GF_IOC_INIT:
		if (copy_to_user((void __user *)arg, &route, sizeof(route))) {
			ret = -EFAULT;
			break;
		}
		gf->system_status = 1;
		pr_info("GF_IOC_INIT -> netlink route %u\n", route);
		break;
	case GF_IOC_EXIT:
		gf_disable_irq_locked(gf);
		gf->system_status = 0;
		pr_info("GF_IOC_EXIT\n");
		break;
	case GF_IOC_RESET:
		pr_info("GF_IOC_RESET\n");
		gf_hw_reset_locked(gf, 0);
		break;
	case GF_IOC_ENABLE_IRQ:
		pr_info("GF_IOC_ENABLE_IRQ\n");
		gf_enable_irq_locked(gf);
		break;
	case GF_IOC_DISABLE_IRQ:
		pr_info("GF_IOC_DISABLE_IRQ\n");
		gf_disable_irq_locked(gf);
		break;
	case GF_IOC_ENABLE_SPI_CLK:
		gf->clk_enabled = true;
		break;
	case GF_IOC_DISABLE_SPI_CLK:
		gf->clk_enabled = false;
		break;
	case GF_IOC_ENABLE_POWER:
		gf_power_control_locked(gf, true);
		break;
	case GF_IOC_DISABLE_POWER:
		gf_power_control_locked(gf, false);
		break;
	case GF_IOC_POWER_CONTROL:
		if (copy_from_user(&val, (void __user *)arg, sizeof(val))) {
			ret = -EFAULT;
			break;
		}
		gf_power_control_locked(gf, !!val);
		break;
	case GF_IOC_GET_FW_INFO:
		if (copy_to_user((void __user *)arg, &fw_info, sizeof(fw_info)))
			ret = -EFAULT;
		break;
	case GF_IOC_ENTER_SLEEP_MODE:
	case GF_IOC_REMOVE:
	case GF_IOC_SPEEDUP:
	case GF_IOC_SET_LOCKSCREEN:
		break;
	case GF_IOC_SET_SENSOR_TYPE:
		if (copy_from_user(&val, (void __user *)arg, sizeof(val))) {
			ret = -EFAULT;
			break;
		}
		if ((int)val >= SENSOR_OOO && (int)val < SENSOR_MAXIMUM) {
			gf->sensortype = (int)val;
			pr_info("SET_SENSOR_TYPE: %d (%s)\n",
				gf->sensortype, sensor_status[gf->sensortype + 2]);
		} else {
			gf->sensortype = SENSOR_UNKNOWN;
		}
		break;
	case GF_IOC_GET_ORIENT:
		if (copy_to_user((void __user *)arg, &gf->orient, sizeof(gf->orient)))
			ret = -EFAULT;
		break;
	default:
		pr_warn("unsupported ioctl 0x%x\n", cmd);
		ret = -ENOTTY;
		break;
	}
	mutex_unlock(&gf->lock);
	return ret;
}

static const struct file_operations gf_fops = {
	.owner = THIS_MODULE,
	.open = gf_open,
	.release = gf_release,
	.unlocked_ioctl = gf_ioctl,
};

/* ==================== Platform Driver ==================== */

static int t545_gf_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct t545_gf_dev *gf;
	struct netlink_kernel_cfg nl_cfg = {
		.input = gf_netlink_recv,
	};
	int ret;

	gf = devm_kzalloc(dev, sizeof(*gf), GFP_KERNEL);
	if (!gf)
		return -ENOMEM;

	gf->dev = dev;
	mutex_init(&gf->lock);
	gf->sensortype = SENSOR_UNKNOWN;
	gf->chipid = "GW32J1";
	gf->spi_speed = 4800000;
	gf->orient = 0;

	if (dev->of_node) {
		of_property_read_string(dev->of_node, "goodix,chip_id", &gf->chipid);
		of_property_read_u32(dev->of_node, "goodix,orient", &gf->orient);
	}

	gf->pwr_gpio = devm_gpiod_get(dev, "pwr", GPIOD_OUT_LOW);
	if (IS_ERR(gf->pwr_gpio)) {
		ret = PTR_ERR(gf->pwr_gpio);
		dev_err(dev, "failed to get pwr gpio: %d\n", ret);
		return ret;
	}
	gf->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(gf->reset_gpio)) {
		ret = PTR_ERR(gf->reset_gpio);
		dev_err(dev, "failed to get reset gpio: %d\n", ret);
		return ret;
	}
	gf->irq_gpio = devm_gpiod_get(dev, "irq", GPIOD_IN);
	if (IS_ERR(gf->irq_gpio)) {
		ret = PTR_ERR(gf->irq_gpio);
		dev_err(dev, "failed to get irq gpio: %d\n", ret);
		return ret;
	}

	gf->irq = gpiod_to_irq(gf->irq_gpio);
	if (gf->irq < 0) {
		dev_err(dev, "gpiod_to_irq failed: %d\n", gf->irq);
		return gf->irq;
	}

	device_init_wakeup(dev, true);
	platform_set_drvdata(pdev, gf);
	g_gf = gf;

	gf->nl_sk = netlink_kernel_create(&init_net, GF_NETLINK_ROUTE, &nl_cfg);
	if (!gf->nl_sk) {
		dev_err(dev, "netlink_kernel_create(%d) failed\n", GF_NETLINK_ROUTE);
		ret = -ENOMEM;
		goto err_clear;
	}

	ret = request_threaded_irq(gf->irq, NULL, gf_irq_handler,
				   IRQF_TRIGGER_RISING | IRQF_ONESHOT | IRQF_NO_AUTOEN,
				   "goodix_fp_irq", gf);
	if (ret) {
		dev_err(dev, "request_threaded_irq(%d) failed: %d\n", gf->irq, ret);
		goto err_nl;
	}

	gf->misc.minor = MISC_DYNAMIC_MINOR;
	gf->misc.name = GF_DEV_NAME;
	gf->misc.fops = &gf_fops;
	gf->misc.mode = 0660;
	ret = misc_register(&gf->misc);
	if (ret) {
		dev_err(dev, "misc_register failed: %d\n", ret);
		goto err_irq;
	}

	gf->fp_class = class_create("fingerprint");
	if (!IS_ERR(gf->fp_class)) {
		gf->fp_sysfs_dev = device_create_with_groups(gf->fp_class, dev, 0,
							     gf, fp_sysfs_groups,
							     "fingerprint");
		if (IS_ERR(gf->fp_sysfs_dev)) {
			gf->fp_sysfs_dev = NULL;
			class_destroy(gf->fp_class);
			gf->fp_class = NULL;
		}
	} else {
		gf->fp_class = NULL;
	}

	dev_info(dev, "probed OK (chip=%s irq=%d netlink=%d)\n",
		 gf->chipid, gf->irq, GF_NETLINK_ROUTE);
	return 0;

err_irq:
	free_irq(gf->irq, gf);
err_nl:
	netlink_kernel_release(gf->nl_sk);
err_clear:
	g_gf = NULL;
	return ret;
}

static void t545_gf_remove(struct platform_device *pdev)
{
	struct t545_gf_dev *gf = platform_get_drvdata(pdev);

	if (!gf)
		return;

	mutex_lock(&gf->lock);
	gf_disable_irq_locked(gf);
	gf_power_control_locked(gf, false);
	mutex_unlock(&gf->lock);

	if (gf->fp_sysfs_dev)
		device_unregister(gf->fp_sysfs_dev);
	if (gf->fp_class)
		class_destroy(gf->fp_class);
	misc_deregister(&gf->misc);
	free_irq(gf->irq, gf);
	if (gf->nl_sk)
		netlink_kernel_release(gf->nl_sk);
	g_gf = NULL;
	dev_info(&pdev->dev, "removed\n");
}

static const struct of_device_id t545_gf_of_match[] = {
	{ .compatible = "goodix,fingerprint-t545" },
	{ .compatible = "goodix,fingerprint" },
	{ }
};
MODULE_DEVICE_TABLE(of, t545_gf_of_match);

static struct platform_driver t545_gf_driver = {
	.probe = t545_gf_probe,
	.remove = t545_gf_remove,
	.driver = {
		.name = "t545-goodix-fp",
		.of_match_table = t545_gf_of_match,
	},
};

/* ==================== Dynamic Fallback Lookup (no DTB edit needed) ==================== */

static char exp_label[64];
static char tlmm_label[64];

static int setup_fallback_device(void)
{
	struct device_node *exp_np, *tlmm_np;
	struct gpio_device *exp_gdev, *tlmm_gdev;
	struct gpiod_lookup_table *tbl;

	exp_np = of_find_node_by_path("/i2c-gpio-exp/gpio@22");
	tlmm_np = of_find_node_by_path("/soc@0/pinctrl@3400000");
	if (!exp_np || !tlmm_np) {
		pr_err("DT nodes for gpio_exp/tlmm not found\n");
		of_node_put(exp_np);
		of_node_put(tlmm_np);
		return -ENODEV;
	}

	exp_gdev = gpio_device_find_by_fwnode(of_fwnode_handle(exp_np));
	tlmm_gdev = gpio_device_find_by_fwnode(of_fwnode_handle(tlmm_np));
	of_node_put(exp_np);
	of_node_put(tlmm_np);

	if (!exp_gdev || !tlmm_gdev) {
		pr_err("gpio_device_find_by_fwnode failed (exp=%p tlmm=%p)\n",
		       exp_gdev, tlmm_gdev);
		if (exp_gdev)
			gpio_device_put(exp_gdev);
		if (tlmm_gdev)
			gpio_device_put(tlmm_gdev);
		return -EPROBE_DEFER;
	}

	strscpy(exp_label, gpio_device_get_label(exp_gdev), sizeof(exp_label));
	strscpy(tlmm_label, gpio_device_get_label(tlmm_gdev), sizeof(tlmm_label));
	gpio_device_put(exp_gdev);
	gpio_device_put(tlmm_gdev);

	pr_info("fallback GPIOs: exp='%s' (pwr=6, reset=15), tlmm='%s' (irq=5)\n",
		exp_label, tlmm_label);

	tbl = kzalloc(struct_size(tbl, table, 4), GFP_KERNEL);
	if (!tbl)
		return -ENOMEM;

	tbl->dev_id = "t545-goodix-fp";
	tbl->table[0] = (struct gpiod_lookup)GPIO_LOOKUP(exp_label, 6, "pwr", GPIO_ACTIVE_HIGH);
	tbl->table[1] = (struct gpiod_lookup)GPIO_LOOKUP(exp_label, 15, "reset", GPIO_ACTIVE_HIGH);
	tbl->table[2] = (struct gpiod_lookup)GPIO_LOOKUP(tlmm_label, 5, "irq", GPIO_ACTIVE_HIGH);
	/* table[3] is zero-terminated sentinel */

	gpiod_add_lookup_table(tbl);
	fallback_lookup = tbl;

	fallback_pdev = platform_device_register_simple("t545-goodix-fp", -1, NULL, 0);
	if (IS_ERR(fallback_pdev)) {
		int ret = PTR_ERR(fallback_pdev);
		fallback_pdev = NULL;
		gpiod_remove_lookup_table(fallback_lookup);
		kfree(fallback_lookup);
		fallback_lookup = NULL;
		return ret;
	}
	return 0;
}

static int __init t545_gf_init(void)
{
	int ret;

	ret = platform_driver_register(&t545_gf_driver);
	if (ret)
		return ret;

	if (!g_gf) {
		ret = setup_fallback_device();
		if (ret) {
			platform_driver_unregister(&t545_gf_driver);
			return ret;
		}
	}
	return 0;
}

static void __exit t545_gf_exit(void)
{
	if (fallback_pdev) {
		platform_device_unregister(fallback_pdev);
		fallback_pdev = NULL;
	}
	if (fallback_lookup) {
		gpiod_remove_lookup_table(fallback_lookup);
		kfree(fallback_lookup);
		fallback_lookup = NULL;
	}
	platform_driver_unregister(&t545_gf_driver);
}

module_init(t545_gf_init);
module_exit(t545_gf_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("SM-T545 Goodix GW32J1 secure-mode fingerprint GPIO/Netlink driver");
