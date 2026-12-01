// SPDX-License-Identifier: GPL-2.0
/*
 * NFC controller of the SM-T545 (Galaxy Tab Active Pro): NXP PN80T (PN553 + P73 eSE) on QUP0 se3 i2c @0x2b.
 *
 * Android talks to it through the stock vendor HAL (nxp.android.hardware.nfc@1.1-service, libnfc-nxp.conf
 * NXP_NFC_DEV_NODE="/dev/pn547"), so this driver gives that HAL the char device of Samsung's drivers/nfc/pn547.c as
 * built for this tablet (CONFIG_NFC_PN547_ESE_SUPPORT, FEATURE_PN80T): same name, read/write semantics and ioctl numbers
 * (_IOW(0xE9, n, long), i.e. 0x4008E9nn for the 64-bit HAL). NCI goes through user space unchanged; the kernel NFC
 * subsystem is not used.
 *
 * The eSE is not reachable (its SPI is TZ-only, CONFIG_ESE_SECURE on stock, tlmm 0-3 protected), so the p61 access state
 * only ever sees the NFC side: WIRED (DWP from the NFCC), DWNLD and JCOP download. The eSE power-request pin stays low,
 * SPI session requests get -EBUSY as stock does while the NFC side holds the eSE.
 * Power: PVDD (expander pin) on at probe and never toggled again, VEN and the firmware-download pin per SET_PWR with the
 * stock 5 ms steps. The 19.2 MHz reference clock is requested by the chip itself (CLK_REQ -> PM660 gpio4 -> LN_BB_CLK3,
 * the stock driver has no clock code); an optional "ref" clock is enabled while powered if the DT gives one.
 */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm_wakeup.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#define MAX_BUFFER_SIZE		512

/* Samsung tree drivers/nfc/pn547.h:18-75 */
#define PN547_MAGIC		0xE9
#define PN547_SET_PWR		_IOW(PN547_MAGIC, 0x01, long)
#define P61_SET_SPI_PWR		_IOW(PN547_MAGIC, 0x02, long)
#define P61_GET_PWR_STATUS	_IOR(PN547_MAGIC, 0x03, long)
#define P61_SET_WIRED_ACCESS	_IOW(PN547_MAGIC, 0x04, long)
#define P547_SET_NFC_SERVICE_PID _IOW(PN547_MAGIC, 0x05, long)
#define P547_GET_ESE_ACCESS	_IOW(PN547_MAGIC, 0x06, long)
#define P547_SET_POWER_SCHEME	_IOW(PN547_MAGIC, 0x07, long)
#define P547_REL_SVDD_WAIT	_IOW(PN547_MAGIC, 0x08, long)
#define PN547_SET_DWNLD_STATUS	_IOW(PN547_MAGIC, 0x09, long)
#define P547_REL_DWPONOFF_WAIT	_IOW(PN547_MAGIC, 0x0A, long)

/* p61 access state (pn547.h:81-100) */
#define P61_STATE_INVALID	0x0000
#define P61_STATE_IDLE		0x0100
#define P61_STATE_WIRED		0x0200
#define P61_STATE_SPI		0x0400
#define P61_STATE_DWNLD		0x0800
#define P61_STATE_SPI_PRIO	0x1000
#define P61_STATE_JCP_DWNLD	0x8000
#define JCP_DWNLD_INIT		0x8010
#define JCP_DWNLD_START		0x8020
#define JCP_SPI_DWNLD_COMPLETE	0x8040
#define JCP_DWP_DWNLD_COMPLETE	0x8080

struct pn547 {
	struct i2c_client *client;
	struct miscdevice misc;
	struct gpio_desc *irq_gpio, *ven, *firm, *pvdd, *ese_pwr;
	struct clk *clk;
	int irq;
	bool irq_enabled;
	bool irq_wake;			/* enable_irq_wake succeeded (gpio26 may not be a wakeup pin) */
	bool powered;			/* VEN high from SET_PWR 1/2 */
	atomic_t opened;
	wait_queue_head_t read_wq;
	struct mutex read_mutex;	/* one reader at a time */
	struct mutex state_mutex;	/* power and p61 state (stock p61_state_mutex) */
	bool read_flag;
	bool cancel_read;
	unsigned int p61_state;
	long service_pid;
	bool ese_lock;			/* stock p61_trans_acc_on */
	struct completion ese_comp;
};

static void p61_update(struct pn547 *nfc, unsigned int bits, bool set)
{
	if (set) {
		if (nfc->p61_state == P61_STATE_IDLE)
			nfc->p61_state = P61_STATE_INVALID;
		nfc->p61_state |= bits;
	} else {
		nfc->p61_state &= ~bits;
		if (!nfc->p61_state)
			nfc->p61_state = P61_STATE_IDLE;
	}
}

static irqreturn_t pn547_irq(int irq, void *data)
{
	struct pn547 *nfc = data;

	if (!gpiod_get_value(nfc->irq_gpio))
		return IRQ_HANDLED;
	WRITE_ONCE(nfc->read_flag, true);
	wake_up(&nfc->read_wq);
	pm_wakeup_event(&nfc->client->dev, 2000);	/* stock: 2 s wake lock per IRQ */
	return IRQ_HANDLED;
}

static void pn547_irq_on(struct pn547 *nfc, bool on)
{
	if (on == nfc->irq_enabled)
		return;
	nfc->irq_enabled = on;
	if (on) {
		enable_irq(nfc->irq);
		nfc->irq_wake = !enable_irq_wake(nfc->irq);
	} else {
		if (nfc->irq_wake)
			disable_irq_wake(nfc->irq);
		nfc->irq_wake = false;
		disable_irq_nosync(nfc->irq);
	}
}

static void pn547_clk(struct pn547 *nfc, bool on)
{
	if (!nfc->clk || on == nfc->powered)
		return;
	if (on) {
		if (clk_prepare_enable(nfc->clk))
			dev_warn(&nfc->client->dev, "reference clock not enabled\n");
	} else {
		clk_disable_unprepare(nfc->clk);
	}
}

/* pn547_set_pwr, ESE variant (pn547.c:509-600); there is no SPI side here, so VEN belongs to the NFC side alone */
static int pn547_set_pwr(struct pn547 *nfc, unsigned long arg)
{
	struct device *dev = &nfc->client->dev;

	switch (arg) {
	case 0:		/* power off */
		pn547_irq_on(nfc, false);
		if (nfc->p61_state & P61_STATE_DWNLD)
			p61_update(nfc, P61_STATE_DWNLD, false);
		if (!(nfc->p61_state & (P61_STATE_WIRED | P61_STATE_SPI | P61_STATE_SPI_PRIO)))
			p61_update(nfc, P61_STATE_IDLE, true);
		gpiod_set_value_cansleep(nfc->firm, 0);
		gpiod_set_value_cansleep(nfc->ven, 0);
		pn547_clk(nfc, false);
		nfc->powered = false;
		usleep_range(4900, 5000);
		dev_info(dev, "power off\n");
		return 0;
	case 1:		/* power on */
		if (!(nfc->p61_state & (P61_STATE_WIRED | P61_STATE_SPI | P61_STATE_SPI_PRIO)))
			p61_update(nfc, P61_STATE_IDLE, true);
		if (nfc->p61_state & P61_STATE_DWNLD)
			p61_update(nfc, P61_STATE_DWNLD, false);
		gpiod_set_value_cansleep(nfc->firm, 0);
		pn547_clk(nfc, true);
		nfc->powered = true;
		gpiod_set_value_cansleep(nfc->ven, 1);
		usleep_range(4900, 5000);
		pn547_irq_on(nfc, true);
		dev_info(dev, "power on\n");
		return 0;
	case 2:		/* power on in firmware download mode (needs a VEN reset) */
		if (nfc->p61_state & (P61_STATE_SPI | P61_STATE_SPI_PRIO))
			return -EBUSY;
		p61_update(nfc, P61_STATE_DWNLD, true);
		pn547_clk(nfc, true);
		nfc->powered = true;
		gpiod_set_value_cansleep(nfc->ven, 1);
		gpiod_set_value_cansleep(nfc->firm, 1);
		usleep_range(4900, 5000);
		gpiod_set_value_cansleep(nfc->ven, 0);
		usleep_range(4900, 5000);
		gpiod_set_value_cansleep(nfc->ven, 1);
		usleep_range(4900, 5000);
		pn547_irq_on(nfc, true);
		dev_info(dev, "power on, firmware download mode\n");
		return 0;
	case 3:		/* cancel a blocked read */
		nfc->cancel_read = true;
		WRITE_ONCE(nfc->read_flag, true);
		wake_up(&nfc->read_wq);
		return 0;
	default:
		dev_err(dev, "bad SET_PWR arg %lu\n", arg);
		return -EINVAL;
	}
}

/* P61_SET_SPI_PWR (pn547.c:604-891): only the eSE SPI HAL uses it; that path is TZ-only here, so never grant it */
static int pn547_spi_pwr(struct pn547 *nfc, unsigned long arg)
{
	switch (arg) {
	case 0:		/* end of an SPI session: there was none */
		return -EPERM;
	case 1:		/* SPI session start */
	case 3:		/* SPI priority session start */
		dev_info(&nfc->client->dev, "eSE SPI session refused (no SPI path)\n");
		return -EBUSY;
	case 2:		/* eSE reset through its power request: leave the eSE alone */
		return 0;
	case 4:		/* end of a priority session: there was none */
		return -EBADRQC;
	case 5:
		nfc->ese_lock = false;
		complete(&nfc->ese_comp);
		return 0;
	default:
		return -EBADRQC;
	}
}

/* P61_SET_WIRED_ACCESS, FEATURE_PN80T: state only, no GPIO (pn547.c:892-984) */
static int pn547_wired(struct pn547 *nfc, unsigned long arg)
{
	switch (arg) {
	case 0:
		if (!(nfc->p61_state & P61_STATE_WIRED))
			return -EPERM;
		p61_update(nfc, P61_STATE_WIRED, false);
		return 0;
	case 1:
		if (!nfc->p61_state)
			return -EBUSY;
		p61_update(nfc, P61_STATE_WIRED, true);
		return 0;
	case 2:
	case 3:		/* eSE power request low/high: no GPIO on PN80T */
		return 0;
	case 4:
		nfc->ese_lock = false;
		complete(&nfc->ese_comp);
		return 0;
	default:
		return -EBADRQC;
	}
}

/* PN547_SET_DWNLD_STATUS (set_jcop_download_state, pn547.c:1004-1046), without the SPI-side signals */
static int pn547_jcop(struct pn547 *nfc, unsigned long arg)
{
	switch (arg) {
	case JCP_DWNLD_INIT:
	case JCP_DWNLD_START:
		if (nfc->p61_state & P61_STATE_JCP_DWNLD)
			return -EINVAL;
		p61_update(nfc, P61_STATE_JCP_DWNLD, true);
		return 0;
	case JCP_SPI_DWNLD_COMPLETE:
	case JCP_DWP_DWNLD_COMPLETE:
		p61_update(nfc, P61_STATE_JCP_DWNLD, false);
		return 0;
	default:
		return -EBADRQC;
	}
}

/* get_ese_lock (pn547.c:985-1002): arg = timeout in ms */
static long pn547_ese_access(struct pn547 *nfc, unsigned long arg)
{
	reinit_completion(&nfc->ese_comp);
	if (READ_ONCE(nfc->ese_lock) &&
	    !wait_for_completion_timeout(&nfc->ese_comp, msecs_to_jiffies(arg)))
		return -EBUSY;
	WRITE_ONCE(nfc->ese_lock, true);
	return 0;
}

static long pn547_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct pn547 *nfc = filp->private_data;
	long ret;

	/*
	 * A17: the open-source NXP HAL (hardware/nxp/nfc/pn8x) declares the same ioctls with unsigned int (0x4004E9nn), the
	 * stock HAL with long (0x4008E9nn). Every value travels in arg itself and P61_GET_PWR_STATUS writes an int either way,
	 * so the size field is only normalised.
	 */
	if (_IOC_TYPE(cmd) == PN547_MAGIC && _IOC_SIZE(cmd) == sizeof(unsigned int))
		cmd = _IOC(_IOC_DIR(cmd), PN547_MAGIC, _IOC_NR(cmd), sizeof(long));

	/* the stock "free pass" calls, outside the state lock (pn547.c:1053-1072) */
	switch (cmd) {
	case P547_GET_ESE_ACCESS:
		return pn547_ese_access(nfc, arg);
	case P547_REL_SVDD_WAIT:	/* only SPI-side power changes wait for it */
	case P547_REL_DWPONOFF_WAIT:
		return 0;
	case P547_SET_NFC_SERVICE_PID:	/* kept for the record: signals go only to an SPI client, which cannot exist */
		WRITE_ONCE(nfc->service_pid, (long)arg);
		return 0;
	}

	mutex_lock(&nfc->state_mutex);
	switch (cmd) {
	case PN547_SET_PWR:
		ret = pn547_set_pwr(nfc, arg);
		break;
	case P61_SET_SPI_PWR:
		ret = pn547_spi_pwr(nfc, arg);
		break;
	case P61_GET_PWR_STATUS:
		ret = put_user(nfc->p61_state, (int __user *)arg);
		break;
	case PN547_SET_DWNLD_STATUS:
		ret = pn547_jcop(nfc, arg);
		break;
	case P61_SET_WIRED_ACCESS:
		ret = pn547_wired(nfc, arg);
		break;
	default:	/* P547_SET_POWER_SCHEME included, as stock */
		dev_dbg(&nfc->client->dev, "bad ioctl %#x\n", cmd);
		ret = -EINVAL;
		break;
	}
	mutex_unlock(&nfc->state_mutex);
	return ret;
}

static ssize_t pn547_read(struct file *filp, char __user *buf, size_t count, loff_t *off)
{
	struct pn547 *nfc = filp->private_data;
	char tmp[MAX_BUFFER_SIZE];
	int ret;

	count = min_t(size_t, count, MAX_BUFFER_SIZE);
	mutex_lock(&nfc->read_mutex);
	/* the IRQ is an edge: data may already be waiting, so look at the line first (pn547.c:194-223) */
	if (!gpiod_get_value(nfc->irq_gpio)) {
		WRITE_ONCE(nfc->read_flag, false);
		if (filp->f_flags & O_NONBLOCK) {
			ret = -EAGAIN;
			goto out;
		}
		ret = 0;
		if (!gpiod_get_value(nfc->irq_gpio))
			ret = wait_event_interruptible(nfc->read_wq, READ_ONCE(nfc->read_flag));
		if (nfc->cancel_read) {
			nfc->cancel_read = false;
			ret = -EPERM;		/* the stock returns -1 */
			goto out;
		}
		if (ret)
			goto out;
	}
	ret = i2c_master_recv(nfc->client, tmp, count);
	mutex_unlock(&nfc->read_mutex);
	if (ret < 0)
		return ret;
	if (ret > count)
		return -EIO;
	return copy_to_user(buf, tmp, ret) ? -EFAULT : ret;
out:
	mutex_unlock(&nfc->read_mutex);
	return ret;
}

static ssize_t pn547_write(struct file *filp, const char __user *buf, size_t count, loff_t *off)
{
	struct pn547 *nfc = filp->private_data;
	char tmp[MAX_BUFFER_SIZE];
	int ret, retry = 2;

	count = min_t(size_t, count, MAX_BUFFER_SIZE);
	if (copy_from_user(tmp, buf, count))
		return -EFAULT;
	/* one retry after 6-10 ms: the chip may have been in standby (pn547.c:258-268) */
	do {
		ret = i2c_master_send(nfc->client, tmp, count);
		if (ret == count)
			return ret;
		usleep_range(6000, 10000);
	} while (--retry);
	dev_err(&nfc->client->dev, "i2c_master_send returned %d\n", ret);
	return -EIO;
}

static int pn547_open(struct inode *inode, struct file *filp)
{
	struct pn547 *nfc = container_of(filp->private_data, struct pn547, misc);

	/* the HAL expects one opener (pn547.c:300-311) */
	if (atomic_cmpxchg(&nfc->opened, 0, 1))
		return -EBUSY;
	filp->private_data = nfc;
	return 0;
}

static int pn547_release(struct inode *inode, struct file *filp)
{
	struct pn547 *nfc = filp->private_data;

	mutex_lock(&nfc->state_mutex);
	if (nfc->ese_lock && !(nfc->p61_state & (P61_STATE_SPI | P61_STATE_SPI_PRIO))) {
		nfc->ese_lock = false;
		complete(&nfc->ese_comp);
	}
	mutex_unlock(&nfc->state_mutex);
	atomic_set(&nfc->opened, 0);
	return 0;
}

static const struct file_operations pn547_fops = {
	.owner = THIS_MODULE,
	.read = pn547_read,
	.write = pn547_write,
	.open = pn547_open,
	.release = pn547_release,
	.unlocked_ioctl = pn547_ioctl,
};

static void pn547_off(void *data)
{
	struct pn547 *nfc = data;

	mutex_lock(&nfc->state_mutex);
	pn547_irq_on(nfc, false);
	gpiod_set_value_cansleep(nfc->firm, 0);
	gpiod_set_value_cansleep(nfc->ven, 0);
	pn547_clk(nfc, false);
	nfc->powered = false;
	mutex_unlock(&nfc->state_mutex);
}

static int pn547_probe(struct i2c_client *client)
{
	static const char probe_cmd[4] = { 0x20, 0x00, 0x01, 0x01 };	/* the stock probe frame (pn547.c:1452, :1641) */
	struct device *dev = &client->dev;
	struct pn547 *nfc;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -ENODEV;
	nfc = devm_kzalloc(dev, sizeof(*nfc), GFP_KERNEL);
	if (!nfc)
		return -ENOMEM;
	nfc->client = client;
	nfc->p61_state = P61_STATE_IDLE;
	init_waitqueue_head(&nfc->read_wq);
	init_completion(&nfc->ese_comp);
	ret = devm_mutex_init(dev, &nfc->read_mutex);
	if (!ret)
		ret = devm_mutex_init(dev, &nfc->state_mutex);
	if (ret)
		return ret;
	i2c_set_clientdata(client, nfc);

	/* PVDD first and for good (stock: gpio_direction_output(pvdd, 1) before anything else, pn547.c:1517-1524) */
	nfc->pvdd = devm_gpiod_get_optional(dev, "pvdd", GPIOD_OUT_HIGH);
	if (IS_ERR(nfc->pvdd))
		return dev_err_probe(dev, PTR_ERR(nfc->pvdd), "pvdd gpio\n");
	nfc->ven = devm_gpiod_get(dev, "ven", GPIOD_OUT_LOW);
	if (IS_ERR(nfc->ven))
		return dev_err_probe(dev, PTR_ERR(nfc->ven), "ven gpio\n");
	nfc->firm = devm_gpiod_get(dev, "firmware", GPIOD_OUT_LOW);
	if (IS_ERR(nfc->firm))
		return dev_err_probe(dev, PTR_ERR(nfc->firm), "firmware gpio\n");
	/* the eSE power request stays low: no SPI user (stock drives it low at probe, pn547.c:1586-1588) */
	nfc->ese_pwr = devm_gpiod_get_optional(dev, "ese-pwr", GPIOD_OUT_LOW);
	if (IS_ERR(nfc->ese_pwr))
		return dev_err_probe(dev, PTR_ERR(nfc->ese_pwr), "ese-pwr gpio\n");
	nfc->irq_gpio = devm_gpiod_get(dev, "irq", GPIOD_IN);
	if (IS_ERR(nfc->irq_gpio))
		return dev_err_probe(dev, PTR_ERR(nfc->irq_gpio), "irq gpio\n");
	nfc->clk = devm_clk_get_optional(dev, "ref");
	if (IS_ERR(nfc->clk))
		return dev_err_probe(dev, PTR_ERR(nfc->clk), "reference clock\n");
	usleep_range(1000, 1100);

	nfc->irq = gpiod_to_irq(nfc->irq_gpio);
	if (nfc->irq < 0)
		return dev_err_probe(dev, nfc->irq, "irq\n");
	ret = devm_request_irq(dev, nfc->irq, pn547_irq, IRQF_TRIGGER_RISING | IRQF_NO_AUTOEN, "pn547", nfc);
	if (ret)
		return dev_err_probe(dev, ret, "request irq %d\n", nfc->irq);
	ret = devm_device_init_wakeup(dev);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, pn547_off, nfc);
	if (ret)
		return ret;

	/* the stock probe check: download-mode power-up, one frame for an address ACK, power down (pn547.c:1634-1661) */
	gpiod_set_value_cansleep(nfc->ven, 1);
	gpiod_set_value_cansleep(nfc->firm, 1);
	usleep_range(4900, 5000);
	gpiod_set_value_cansleep(nfc->ven, 0);
	usleep_range(4900, 5000);
	gpiod_set_value_cansleep(nfc->ven, 1);
	usleep_range(4900, 5000);
	ret = i2c_master_send(client, probe_cmd, sizeof(probe_cmd));
	if (ret <= 0)	/* one retry, as the stock address loop */
		ret = i2c_master_send(client, probe_cmd, sizeof(probe_cmd));
	gpiod_set_value_cansleep(nfc->ven, 0);
	gpiod_set_value_cansleep(nfc->firm, 0);
	if (ret > 0)
		dev_info(dev, "NFC controller answers at 0x%02x\n", client->addr);
	else
		dev_warn(dev, "NFC controller does not answer at 0x%02x: %d\n", client->addr, ret);

	nfc->misc.minor = MISC_DYNAMIC_MINOR;
	nfc->misc.name = "pn547";	/* NXP_NFC_DEV_NODE of the vendor libnfc-nxp.conf */
	nfc->misc.fops = &pn547_fops;
	nfc->misc.parent = dev;
	return misc_register(&nfc->misc);
}

static void pn547_remove(struct i2c_client *client)
{
	struct pn547 *nfc = i2c_get_clientdata(client);

	misc_deregister(&nfc->misc);
}

static void pn547_shutdown(struct i2c_client *client)
{
	pn547_off(i2c_get_clientdata(client));
}

static const struct of_device_id pn547_of_match[] = {
	{ .compatible = "nxp,pn553-t545" },
	{ }
};
MODULE_DEVICE_TABLE(of, pn547_of_match);

static struct i2c_driver pn547_driver = {
	.driver = {
		.name = "pn547-t545",
		.of_match_table = pn547_of_match,
		/* misc_deregister does not wait for an open /dev/pn547: no unbind while the HAL may hold it */
		.suppress_bind_attrs = true,
	},
	.probe = pn547_probe,
	.remove = pn547_remove,
	.shutdown = pn547_shutdown,
};
module_i2c_driver(pn547_driver);

MODULE_DESCRIPTION("PN80T NFC char device of the SM-T545 for the stock NXP HAL (/dev/pn547)");
MODULE_LICENSE("GPL");
