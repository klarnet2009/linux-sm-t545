// SPDX-License-Identifier: GPL-2.0
/*
 * Titan 170 (SDM845/SDM670) ICP bring-up for the SM-T545: copy CAMERA_ICP.elf to IOVA 0, start the A5,
 * do the HFI register handshake and SYS_INIT / PING / BPS handle round trips over the HFI queues.
 * Boot order, register map and queue protocol are ported from the downstream msm cam_icp driver
 * (a5_core.c, hfi.c, fw_inc/hfi_reg.h, hfi_sys_defs.h). Test module: binds "t545,titan170-icp" by hand (insmod).
 */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/elf.h>
#include <linux/firmware.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iommu.h>
#include <linux/iopoll.h>
#include <linux/kernel_read_file.h>
#include <linux/lcm.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include "t545-isp.h"

/* "sierra" block (0xac10000): A5 CSR + HFI general purpose registers */
#define A5_HW_VERSION		0x0
#define A5_NSEC_RESET		0x4
#define A5_CONTROL		0x8
#define A5_A2HOSTINTEN		0x10
#define A5_A2HOSTINTCLR		0x18
#define A5_A2HOSTINTSTATUS	0x1c
#define A5_HOST2ICPINT		0x30
#define A5_STATUS		0x200
#define HFI_FW_VERSION		0x44
#define HFI_INIT_REQUEST	0x48
#define HFI_INIT_RESPONSE	0x4c
#define HFI_SHMEM_PTR		0x50
#define HFI_SHMEM_SIZE		0x54
#define HFI_QTBL_PTR		0x58
#define HFI_HEAP_PTR		0x5c
#define HFI_HEAP_SIZE		0x60
#define HFI_QDSS_IOVA		0x6c
#define HFI_QDSS_SIZE		0x70

#define CTRL_WAKE_UP_EN		BIT(4)
#define CTRL_A5_EN		BIT(9)
#define CTRL_CLKGATE_WFI	BIT(12)
#define STATUS_WFI		BIT(7)

#define HFI_CMD_SYS_INIT		0x10001
#define HFI_CMD_SYS_PC_PREP		0x10002
#define HFI_CMD_SYS_SET_PROPERTY	0x10003
#define HFI_CMD_SYS_PING		0x10005
#define HFI_CMD_IPEBPS_CREATE_HANDLE	0x1010008
#define HFI_MSG_SYS_INIT_DONE		0x20001
#define HFI_MSG_SYS_PC_PREP_DONE	0x20002
#define HFI_MSG_SYS_DEBUG		0x20003
#define HFI_MSG_SYS_PING_ACK		0x20006
#define HFI_MSG_IPEBPS_CREATE_HANDLE_ACK 0x1020008
#define HFI_PROP_SYS_DEBUG_CFG		0x1

/* shared memory block: qtbl, then the three queues (sizes from hfi_reg.h) */
#define QTBL_OFF	0x0
#define CMDQ_OFF	0x1000
#define MSGQ_OFF	0x2000
#define DBGQ_OFF	0x3000
#define CMDQ_SIZE	4096
#define MSGQ_SIZE	4096
#define DBGQ_SIZE	102400
#define SHMEM_SIZE	SZ_1M
/* the A5 MMU only maps this IOVA window (FW data abort otherwise): every buffer passed by address must be inside;
 * iommu-dma hands out 32-bit IOVAs top-down, so the window is the top 96 MB (downstream: 100 MB "shared" region) */
#define SHM_WIN_BASE	0xfa000000
#define SHM_WIN_SIZE	0x06000000
#define HEAP_SIZE	SZ_1M
#define QDSS_SIZE	SZ_1M

enum { Q_CMD, Q_MSG, Q_DBG, NUM_Q };

/* every field sits behind 15 padding words (hfi_reg.h struct hfi_q_hdr, 956 bytes) */
enum { QH_STATUS, QH_START, QH_TYPE, QH_QSIZE, QH_PKTSIZE, QH_DROP, QH_RXWM, QH_TXWM, QH_RXREQ, QH_TXREQ,
       QH_RXIRQ, QH_TXIRQ, QH_RIDX, QH_WIDX, QH_NFIELDS };
#define QHDR_WORDS	(QH_NFIELDS * 16 + 15)
#define QTBL_HDR_WORDS	6

struct t545_icp {
	struct device *dev;
	void __iomem *sierra;
	struct clk_bulk_data *clks;
	int nclks;
	bool *clk_on;
	void *fw_va;
	phys_addr_t fw_phys;
	size_t fw_size;
	void *fw_elf;
	size_t fw_elf_size;
	int irq;
	struct iommu_domain *domain;
	u32 *shmem;
	dma_addr_t shmem_iova;
	dma_addr_t heap_iova, qdss_iova;
	u32 *work;
	dma_addr_t work_iova;
	bool cpu_on;
	wait_queue_head_t wq;		/* woken by the A5 interrupt */
	/* /dev/t545-isp */
	struct miscdevice misc;
	bool misc_on;
	struct mutex lock;		/* one frame at a time: the work buffer and the BPS handle are shared */
	u32 bps;			/* firmware BPS handle */
	bool bps_ok;
	bool need_boot;			/* A5 stopped (idle/suspend) or hung: boot it again on the next ioctl */
	bool pm_active;			/* pm_runtime ref held while A5/clocks are active */
	struct delayed_work idle_work;	/* power down A5/clocks/GDSCs when idle */
	u32 lsc_lut[2 * 17 * 13];	/* BPS LSC LUTs for the current frame */
	void __iomem *bps_regs;
	void __iomem *camnoc, *cpas_top;
	u32 cfg[6];			/* geometry of the last accepted CONFIG_IO (w, h, fmt, bayer, in stride, out stride) */
	u32 req_id;
	u32 msg[1024];
};

static u32 *qhdr(struct t545_icp *icp, int q)
{
	return icp->shmem + QTBL_HDR_WORDS + q * QHDR_WORDS;
}

#define QH(icp, q, f)	(qhdr(icp, q)[(f) * 16 + 15])

static void icp_irq_ack(struct t545_icp *icp)
{
	u32 st = readl(icp->sierra + A5_A2HOSTINTSTATUS);

	writel(st, icp->sierra + A5_A2HOSTINTCLR);
	if (st & 0x110)
		dev_err(icp->dev, "A5 watchdog, int status %#x\n", st);
}

static irqreturn_t icp_isr(int irq, void *data)
{
	struct t545_icp *icp = data;

	icp_irq_ack(icp);
	wake_up(&icp->wq);
	return IRQ_HANDLED;
}

/* hfi_write_cmd(): copy one packet into the command ring, bump write index, ring HOST2ICPINT */
static int hfi_write(struct t545_icp *icp, const void *pkt)
{
	u32 words = *(const u32 *)pkt >> 2, qsize = QH(icp, Q_CMD, QH_QSIZE);
	u32 r = READ_ONCE(QH(icp, Q_CMD, QH_RIDX)), w = QH(icp, Q_CMD, QH_WIDX);
	u32 *ring = icp->shmem + CMDQ_OFF / 4, i;
	u32 space = w >= r ? qsize - (w - r) : r - w;

	if (!words || space <= words)
		return -EIO;
	for (i = 0; i < words; i++)
		ring[(w + i) % qsize] = ((const u32 *)pkt)[i];
	wmb();
	WRITE_ONCE(QH(icp, Q_CMD, QH_WIDX), (w + words) % qsize);
	wmb();
	writel(1, icp->sierra + A5_HOST2ICPINT);
	return 0;
}

/* hfi_read_message(): one packet from the msg or debug ring into icp->msg, returns its size in words or 0 */
static u32 hfi_read(struct t545_icp *icp, int q)
{
	u32 qsize = QH(icp, q, QH_QSIZE), r = QH(icp, q, QH_RIDX), w = READ_ONCE(QH(icp, q, QH_WIDX));
	u32 *ring = icp->shmem + (q == Q_MSG ? MSGQ_OFF : DBGQ_OFF) / 4;
	u32 avail = (w + qsize - r) % qsize, words, i;

	if (!avail)
		return 0;
	rmb();
	words = ring[r] >> 2;
	if (!words || words > avail || words > ARRAY_SIZE(icp->msg)) {
		dev_err(icp->dev, "q%d: bad packet size %u (avail %u), dropping queue\n", q, words, avail);
		WRITE_ONCE(QH(icp, q, QH_RIDX), w);
		return 0;
	}
	for (i = 0; i < words; i++)
		icp->msg[i] = ring[(r + i) % qsize];
	mb();
	WRITE_ONCE(QH(icp, q, QH_RIDX), (r + words) % qsize);
	return words;
}

static void hfi_drain_debug(struct t545_icp *icp)
{
	u32 n;

	/* struct hfi_msg_debug: size, type, msg_type, msg_size, ts_hi, ts_lo, text */
	while ((n = hfi_read(icp, Q_DBG)))
		if (icp->msg[1] == HFI_MSG_SYS_DEBUG && n > 6)
			dev_info(icp->dev, "FW: %.*s\n", (int)min_t(u32, (n - 6) * 4, icp->msg[3]),
				 (char *)&icp->msg[6]);
}

static bool hfi_msg_pending(struct t545_icp *icp)
{
	return READ_ONCE(QH(icp, Q_MSG, QH_WIDX)) != READ_ONCE(QH(icp, Q_MSG, QH_RIDX));
}

/* wait (A5 interrupt, 2 ms polling as a fallback) for a message packet of @type; other packets are logged and skipped */
static int hfi_wait(struct t545_icp *icp, u32 type, unsigned int ms)
{
	unsigned long end = jiffies + msecs_to_jiffies(ms);
	u32 n;

	do {
		hfi_drain_debug(icp);
		while ((n = hfi_read(icp, Q_MSG))) {
			if (icp->msg[1] == type)
				return n;
			dev_info(icp->dev, "msg %#x (%u words) w2=%#x\n", icp->msg[1], n, n > 2 ? icp->msg[2] : 0);
		}
		wait_event_timeout(icp->wq, hfi_msg_pending(icp), msecs_to_jiffies(2));
	} while (time_before(jiffies, end) || hfi_msg_pending(icp));
	dev_err(icp->dev, "timeout waiting for %#x: cmd r/w %u/%u msg r/w %u/%u, A5_STATUS %#x int %#x\n", type,
		QH(icp, Q_CMD, QH_RIDX), QH(icp, Q_CMD, QH_WIDX), QH(icp, Q_MSG, QH_RIDX), QH(icp, Q_MSG, QH_WIDX),
		readl(icp->sierra + A5_STATUS), readl(icp->sierra + A5_A2HOSTINTSTATUS));
	return -ETIMEDOUT;
}

static void icp_free_fw_elf(void *data)
{
	vfree(data);
}

static int icp_load_fw(struct t545_icp *icp)
{
	const struct firmware *fw = NULL;
	const struct elf32_hdr *eh;
	const struct elf32_phdr *ph;
	const char *name = "CAMERA_ICP.elf";
	const u8 *data;
	void *buf = NULL;
	bool from_cache = false;
	size_t size;
	int i, ret;

	if (icp->fw_elf) {
		data = icp->fw_elf;
		size = icp->fw_elf_size;
		from_cache = true;
	} else {
		of_property_read_string(icp->dev->of_node, "firmware-name", &name);
		ret = firmware_request_nowarn(&fw, name, icp->dev);
		if (!ret) {
			data = fw->data;
			size = fw->size;
		} else {
			/* boot-time insmod (init.target.rc): the image is on the vendor partition, outside firmware_class.path */
			char *path = kasprintf(GFP_KERNEL, "/vendor/firmware/%s", name);
			ssize_t n;

			if (!path)
				return -ENOMEM;
			n = kernel_read_file_from_path(path, 0, &buf, SZ_16M, NULL, READING_FIRMWARE);
			kfree(path);
			if (n < 0) {
				dev_err(icp->dev, "%s: request_firmware %d, /vendor/firmware %zd\n", name, ret, n);
				return n;
			}
			data = buf;
			size = n;
		}
	}
	eh = (const void *)data;
	ret = -EINVAL;
	if (size < sizeof(*eh) || memcmp(eh->e_ident, ELFMAG, SELFMAG) || eh->e_ident[EI_CLASS] != ELFCLASS32 ||
	    eh->e_machine != EM_ARM || eh->e_phoff + (u64)eh->e_phnum * sizeof(*ph) > size)
		goto out;
	memset(icp->fw_va, 0, icp->fw_size);
	ph = (const void *)(data + eh->e_phoff);
	for (i = 0; i < eh->e_phnum; i++, ph++) {
		if (ph->p_type != PT_LOAD || !ph->p_flags)
			continue;
		if ((u64)ph->p_vaddr + ph->p_memsz > icp->fw_size || (u64)ph->p_offset + ph->p_filesz > size) {
			dev_err(icp->dev, "segment %d out of range\n", i);
			goto out;
		}
		memcpy(icp->fw_va + ph->p_vaddr, data + ph->p_offset, ph->p_filesz);
	}
	wmb();
	if (!from_cache) {
		void *copy = vmalloc(size);

		if (copy) {
			memcpy(copy, data, size);
			ret = devm_add_action_or_reset(icp->dev, icp_free_fw_elf, copy);
			if (!ret) {
				icp->fw_elf = copy;
				icp->fw_elf_size = size;
			}
		} else {
			dev_warn(icp->dev, "unable to cache %zu-byte firmware ELF in RAM\n", size);
		}
	}
	dev_info(icp->dev, "%s%s: %zu bytes, %u segments copied to %pa (IOVA 0)\n",
		 from_cache ? "cached " : (buf ? "/vendor/firmware/" : ""), name,
		 size, eh->e_phnum, &icp->fw_phys);
	ret = 0;
out:
	release_firmware(fw);
	vfree(buf);
	return ret;
}

/* cam_hfi_init(): queue table, GP registers, INIT_REQUEST, wait for INIT_RESPONSE */
static int icp_hfi_init(struct t545_icp *icp)
{
	static const u32 qoff[NUM_Q] = { CMDQ_OFF, MSGQ_OFF, DBGQ_OFF }, qsz[NUM_Q] = { CMDQ_SIZE, MSGQ_SIZE, DBGQ_SIZE };
	u32 *t = icp->shmem, st;
	int q, ret;

	t[0] = 0xffffffff;				/* qtbl_version */
	t[1] = (QTBL_HDR_WORDS + 4 * QHDR_WORDS) * 4;	/* sizeof(struct hfi_qtbl) */
	t[2] = QTBL_HDR_WORDS * 4;
	t[3] = QHDR_WORDS * 4;
	t[4] = NUM_Q;
	t[5] = NUM_Q;
	for (q = 0; q < NUM_Q; q++) {
		QH(icp, q, QH_STATUS) = 1;		/* QHDR_ACTIVE */
		QH(icp, q, QH_START) = icp->shmem_iova + qoff[q];
		QH(icp, q, QH_QSIZE) = qsz[q] >> 2;
		QH(icp, q, QH_TYPE) = q;		/* INTR_MODE */
		QH(icp, q, QH_RXWM) = 1;
		QH(icp, q, QH_TXWM) = q == Q_DBG ? 1024 : 1;
		QH(icp, q, QH_RXREQ) = q != Q_DBG;
	}
	wmb();
	writel(CTRL_A5_EN | CTRL_WAKE_UP_EN | CTRL_CLKGATE_WFI, icp->sierra + A5_CONTROL);
	writel(icp->shmem_iova + QTBL_OFF, icp->sierra + HFI_QTBL_PTR);
	writel(SHM_WIN_BASE, icp->sierra + HFI_SHMEM_PTR);
	writel(SHM_WIN_SIZE, icp->sierra + HFI_SHMEM_SIZE);
	writel(icp->heap_iova, icp->sierra + HFI_HEAP_PTR);
	writel(HEAP_SIZE, icp->sierra + HFI_HEAP_SIZE);
	writel(1, icp->sierra + HFI_INIT_REQUEST);
	writel(icp->qdss_iova, icp->sierra + HFI_QDSS_IOVA);
	writel(QDSS_SIZE, icp->sierra + HFI_QDSS_SIZE);
	ret = readl_poll_timeout(icp->sierra + HFI_INIT_RESPONSE, st, st != 0, 1000, 2000000);
	dev_info(icp->dev, "INIT_RESPONSE %u (%s), FW_VERSION %#x, A5_STATUS %#x\n", st,
		 st == 1 ? "success" : ret ? "timeout" : "failed", readl(icp->sierra + HFI_FW_VERSION),
		 readl(icp->sierra + A5_STATUS));
	if (st != 1)
		return ret ?: -EIO;
	writel(1, icp->sierra + A5_A2HOSTINTEN);
	return 0;
}

/* cam_hfi_disable_cpu(): wait for WFI, drop A5_EN/WAKE_UP_EN, pulse NSEC_RESET */
static void icp_stop_cpu(struct t545_icp *icp)
{
	u32 v;

	if (!icp->cpu_on)
		return;
	writel(0, icp->sierra + A5_A2HOSTINTEN);
	/* ensure icp_isr() is not running before clocks/GDSCs are gated */
	if (icp->irq > 0)
		synchronize_irq(icp->irq);
	writel(0, icp->sierra + HFI_INIT_REQUEST);
	if (readl_poll_timeout(icp->sierra + A5_STATUS, v, v & STATUS_WFI, 1000, 500000))
		dev_warn(icp->dev, "A5 not in WFI (%#x), stopping anyway\n", v);
	v = readl(icp->sierra + A5_CONTROL) & ~(CTRL_A5_EN | CTRL_WAKE_UP_EN);
	writel(v, icp->sierra + A5_CONTROL);
	writel(readl(icp->sierra + A5_NSEC_RESET), icp->sierra + A5_NSEC_RESET);
	icp->cpu_on = false;
}

static void icp_clks_on(struct t545_icp *icp)
{
	int i, ret;

	for (i = 0; i < icp->nclks; i++) {
		if (icp->clk_on[i])
			continue;
		ret = clk_prepare_enable(icp->clks[i].clk);
		icp->clk_on[i] = !ret;
		if (ret)
			dev_warn(icp->dev, "clock %s: %d\n", icp->clks[i].id, ret);
	}
}

static void icp_clks_off(struct t545_icp *icp)
{
	int i;

	if (!icp->clk_on)
		return;
	for (i = icp->nclks - 1; i >= 0; i--) {
		if (icp->clk_on[i])
			clk_disable_unprepare(icp->clks[i].clk);
		icp->clk_on[i] = false;
	}
}

static void icp_unmap_fw(void *data)
{
	struct t545_icp *icp = data;

	iommu_unmap(icp->domain, 0, icp->fw_size);
}

static int exp;
module_param(exp, int, 0444);
MODULE_PARM_DESC(exp, "run the BPS/IPE config-io / frame-process probes after SYS_INIT");
static int strip0, iq0;
module_param(strip0, int, 0444);
module_param(iq0, int, 0444);
/* experiment knobs: "off=val,off=val" (hex or dec), val written as u32 at that byte offset of the IQ settings / striping buffer */
static char iqset[512], stset[512], wait_ms[8] = "100";
module_param_string(iqset, iqset, sizeof(iqset), 0444);
module_param_string(stset, stset, sizeof(stset), 0444);
module_param_string(wait_ms, wait_ms, sizeof(wait_ms), 0444);

static void apply_sets(u8 *base, const char *spec)
{
	char buf[512], *p = buf, *tok;

	strscpy(buf, spec, sizeof(buf));
	while ((tok = strsep(&p, ","))) {
		char *eq = strchr(tok, '=');
		unsigned long off, val;

		if (!eq)
			continue;
		*eq = 0;
		if (kstrtoul(tok, 0, &off) || kstrtoul(eq + 1, 0, &val))
			continue;
		*(u32 *)(base + off) = val;
	}
}

#define HFI_CMD_IPEBPS_ASYNC_INDIRECT	0x101000e
#define HFI_MSG_IPEBPS_ASYNC_INDIRECT_ACK 0x102000e
static int exp_w = 640, exp_h = 480, ifmt = 2, istride, ostride, autocfg;
static char rawfile[64], outfile[64] = "/data/local/tmp/isp_out.nv12";
module_param(exp_w, int, 0444);
module_param(exp_h, int, 0444);
module_param(ifmt, int, 0444);
module_param(istride, int, 0444);
module_param(ostride, int, 0444);
module_param(autocfg, int, 0444);
module_param_string(rawfile, rawfile, sizeof(rawfile), 0444);
module_param_string(outfile, outfile, sizeof(outfile), 0444);
#define EXP_W exp_w
#define EXP_H exp_h
#define WK_BPS_IO	0x0
#define WK_IPE_IO	0x1000
#define WK_BPS_FRAME	0x2000
#define WK_IQ		0x4000
#define WK_STRIP	0x8000
#define WK_CDMPROG	0x10000
#define WK_CDM		0x100000
#define WK_CDM_SIZE	0x100000
#define WK_IN		0x200000
#define WK_OUT_Y	0x800000
#define WK_OUT_UV	0xc00000
#define WORK_SIZE	SZ_16M

/* firmware layout (DWARF of CAMERA_ICP.elf, ImageDescriptor = 0x54 bytes = 21 words, not the 15 guessed from downstream):
 * ImageInfo (13 words): format, width, height, bayerOrder, pixelPackingAlignment, yuv422Order, enableByteSwap,
 * ubwcVersion, ubwcLossyMode, ubwcBwLimit, ubwcThreshLossy0, ubwcThreshLossy1, argbAlpha;
 * then bufferLayout[2] {stride, height} at word 13 and metadataBufferLayout[2] at word 17 */
#define IMG_DESC_WORDS	21
static void set_desc(u32 *d, u32 fmt, u32 w, u32 h, u32 s0, u32 h0, u32 s1, u32 h1)
{
	d[0] = fmt;
	d[1] = w;
	d[2] = h;
	d[3] = 1;	/* FIRST_PIXEL_GR */
	d[13] = s0;
	d[14] = h0;
	d[15] = s1;
	d[16] = h1;
}

/* BPS register space (cam address 0x6f000; downstream dts: bps_top 0xac6f000). Offsets below come from the firmware tables */
#define BPS_BASE	0x0ac6f000
#define BPS_SPAN	0x8000
static int snap_ms, snap_lo = 0x6f08, snap_len = 0x70;
module_param(snap_ms, int, 0444);
module_param(snap_lo, int, 0444);
module_param(snap_len, int, 0444);

/* read BPS registers (clocks and GDSCs are held on by this module) while a frame is stuck */
static void bps_snap(struct t545_icp *icp)
{
	void __iomem *r = ioremap(BPS_BASE, BPS_SPAN);
	u32 off;

	if (!r)
		return;
	for (off = 0; off < 0x40; off += 16)
		dev_info(icp->dev, "BPSREG %04x: %08x %08x %08x %08x\n", off, readl(r + off), readl(r + off + 4),
			 readl(r + off + 8), readl(r + off + 12));
	for (off = snap_lo; off < snap_lo + snap_len && off + 16 <= BPS_SPAN; off += 16) {
		u32 a = readl(r + off), b = readl(r + off + 4), c = readl(r + off + 8), d = readl(r + off + 12);

		if (a | b | c | d)
			dev_info(icp->dev, "BPSREG %04x: %08x %08x %08x %08x\n", off, a, b, c, d);
	}
	iounmap(r);
}

/* HFI_CMD_IPEBPS_ASYNC_COMMAND_INDIRECT (struct hfi_cmd_ipebps_async, 40 bytes), wait for its ack */
static int icp_async(struct t545_icp *icp, u32 handle, u32 opcode, u32 payload)
{
	u32 pkt[10] = { 40, HFI_CMD_IPEBPS_ASYNC_INDIRECT, opcode, 0x5545, 0, opcode, 0, 1, handle, payload };
	int n;

	if (hfi_write(icp, pkt))
		return -EIO;
	if (opcode == 2 && snap_ms) {
		if (snap_ms < 0) {	/* timeline: every 10 ms for -snap_ms ms */
			void __iomem *r = ioremap(BPS_BASE, BPS_SPAN);
			u8 *w8 = (u8 *)icp->work;
			int t, row;

			for (t = 0; r && t < -snap_ms; t += 10) {
				u32 rows = 0, urows = 0;

				for (row = 0; row < EXP_H; row++)
					rows += w8[0x280000 + row * EXP_W] != 0xaa;
				for (row = 0; row < EXP_H / 2; row++)
					urows += w8[0x2d0000 + row * EXP_W] != 0xaa;
				dev_info(icp->dev, "TL t=%3d top20 %08x top30 %08x we0 cfg %08x addr %08x we1 cfg %08x addr %08x Yrows %u UVrows %u\n",
					 t, readl(r + 0x20), readl(r + 0x30), readl(r + 0x6a08), readl(r + 0x6a14),
					 readl(r + 0x6b08), readl(r + 0x6b14), rows, urows);
				msleep(10);
			}
			if (r)
				iounmap(r);
		} else {
			msleep(snap_ms);
			bps_snap(icp);
		}
	}
	n = hfi_wait(icp, HFI_MSG_IPEBPS_ASYNC_INDIRECT_ACK, 3000);
	if (n > 0 && (exp || icp->msg[7]))	/* ack: size, type, opcode, user_data1 (u64), user_data2 (u64), err_type, msg_data[] */
		dev_info(icp->dev, "async op %u ack: opcode %u err %#x data %*ph\n", opcode, icp->msg[2], icp->msg[7],
			 (int)min(n - 8, 6) * 4, &icp->msg[8]);
	hfi_drain_debug(icp);
	return n;
}


/*
 * BpsStripingLibOutMultiFrame (DWARF, 0x178 bytes) + one BpsStripingLibOutStripe (0x15c bytes): single stripe,
 * one pass, no scaling. Pass 0 sits at +8; numStripes at +0xb4, stripesArrayOffset at +0xb8 (relative to +8).
 * Field meanings (pixelRange / crop / enable) are guesses, refined by experiment.
 */
static void put16(u8 *p, u32 off, u16 v) { *(u16 *)(p + off) = v; }
static void put32(u8 *p, u32 off, u32 v) { *(u32 *)(p + off) = v; }

static int vol, hol, vin, cbw = 1;
module_param(cbw, int, 0444);
module_param(vol, int, 0444);
module_param(hol, int, 0444);
module_param(vin, int, 0444);
static int nst = 1, ov, fsw = 2, chroma = 1, hstep = 0x400000, vstep = 0x400000, reso = 2;
static char cm[16] = "";
module_param(fsw, int, 0444);
module_param_string(cm, cm, sizeof(cm), 0444);
module_param(nst, int, 0444);
module_param(ov, int, 0444);
module_param(chroma, int, 0444);
module_param(hstep, int, 0444);
module_param(vstep, int, 0444);
module_param(reso, int, 0444);

/* BpsStripingLibOutMultiFrame for one pass: n stripes of a w x h frame with ov px fetch margins, NV12 output (Y client +
 * interleaved CbCr client) */
/*
 * @step 0: n stripes of equal width (multiple of 8); else stripe k > 0 starts at ov + k * step (the LSC needs the
 * fetch start of every stripe on a subgrid boundary, see isp_lsc_geometry())
 */
static void bps_build_striping(u8 *mf, u32 w, u32 h, int n, int ov, u32 step)
{
	int i, k;
	u32 ws;

	if (n < 1)
		n = 1;
	ws = (w + n - 1) / n;

	ws = (ws + 7) & ~7u;
	memset(mf, 0, 0x178 + 0x15c * n);
	put16(mf, 0x0, n);			/* numStripesUsed */
	put16(mf, 0x2, n);			/* numStripesMax */
	put32(mf, 0x4, 1);			/* frame.numPassesUsed */
	for (i = 0; i < 6; i++) {		/* pass 0 lineRange[6][2] at +8 */
		put16(mf, 8 + i * 4, 0);
		put16(mf, 8 + i * 4 + 2, h - 1);
	}
	for (i = 0; i < 15; i++) {		/* pass 0 module1d.crop[15] at +0x20 (vertical windows) */
		put16(mf, 0x20 + i * 4, 0);
		put16(mf, 0x20 + i * 4 + 2, h - 1);
	}
	if (chroma) {
		static const int cc[] = { 3, 9 };	/* post-MNDS chroma crops: half height */

		for (i = 0; i < 2; i++)
			put16(mf, 0x20 + cc[i] * 4 + 2, h / 2 - 1);
		/* pass-level (vertical) chroma MNDS = mnds[2] at +0x5c + 0x30; step Q22 (0x400000 = 1:1) */
		put32(mf, 0x8c, 0);
		put32(mf, 0x90, vstep);
		put16(mf, 0x94, 1);			/* en */
		put16(mf, 0x96, vin ? vin : h);		/* input_l */
		put16(mf, 0x98, vol ? vol : h / 2);	/* output_l */
		put16(mf, 0x9a, 0);			/* pixel_offset */
		put16(mf, 0x9c, reso);			/* interp_reso */
	}
	put16(mf, 0xb4, n);			/* pass 0 numStripes */
	put32(mf, 0xb8, 0x170);			/* pass 0 stripesArrayOffset (from +8) */
	put32(mf, 0x170, w * h);		/* metaData.pixelCount */

	for (k = 0; k < n; k++) {
		u8 *st = mf + 0x178 + 0x15c * k;
		int o0 = step ? (k ? ov + k * step : 0) : k * ws;
		int o1 = min_t(int, step ? ov + (k + 1) * step : (k + 1) * ws, w) - 1;
		int f0 = max_t(int, o0 - ov, 0), f1 = min_t(int, o1 + ov, w - 1);
		int ow = o1 - o0 + 1;

		put16(st, 0, f0);			/* pixelRange[0] = fetch */
		put16(st, 2, f1);
		for (i = 1; i < 6; i++) {		/* the other ranges = this stripe's output span (Y bytes, UV bytes) */
			put16(st, i * 4, o0);
			put16(st, i * 4 + 2, o1);
		}
		st[0x18] = st[0x19] = fsw ? 1 : (k == 0);	/* hot / cold pixel flags, not edge flags */
		for (i = 0; i < 15; i++) {		/* module1d.crop[15] at +0x1c: window in the coordinates of that stage */
			int lo, hi;

			if (i == 14) {			/* pre-demosaic: the whole fetched span (with margins) */
				lo = 0;
				hi = f1 - f0;
			} else if (i == 0 || i == 1) {	/* first crops after demosaic: trim the margins away */
				lo = o0 - f0;
				hi = o1 - f0;
			} else {			/* later stages see the trimmed stripe */
				lo = 0;
				hi = ow - 1;
			}
			put16(st, 0x1c + i * 4, lo);
			put16(st, 0x1c + i * 4 + 2, hi);
		}
		memset(st + 0xa0, 1, 15);		/* enable[15] */
		if (chroma) {
			put16(st, 0x1c + 3 * 4, 0);	/* crop[3], crop[9]: chroma after the 2:1 horizontal MNDS */
			put16(st, 0x1c + 3 * 4 + 2, cbw ? ow - 1 : ow / 2 - 1);
			put16(st, 0x1c + 9 * 4, 0);
			put16(st, 0x1c + 9 * 4 + 2, cbw ? ow - 1 : ow / 2 - 1);
			put32(st, 0x88, 0);		/* mnds[2]: phase_init, phase_step, en, input_l, output_l, pixel_offset, interp_reso */
			put32(st, 0x8c, hstep);
			put16(st, 0x90, 1);
			put16(st, 0x92, ow);
			put16(st, 0x94, hol ? hol : ow / 2);
			put16(st, 0x96, 0);
			put16(st, 0x98, reso);
		}
	}
}

static int dumphang;
module_param(dumphang, int, 0444);
static int pat;
module_param(pat, int, 0444);
static int ofmt = 20;
module_param(ofmt, int, 0444);
static int loop, reconf;
module_param(reconf, int, 0444);
module_param(loop, int, 0444);
static int rowdump, uvdump = -1;
module_param(rowdump, int, 0444);
module_param(uvdump, int, 0444);
static int bayer = 1, in_w, in_h;
module_param(bayer, int, 0444);
module_param(in_w, int, 0444);
module_param(in_h, int, 0444);
static char regpoke[512];
module_param_string(regpoke, regpoke, sizeof(regpoke), 0444);

/* print the non-zero 32-byte rows of a firmware memory range (A5 vaddr == offset into the carveout) */
static void fw_dump(struct t545_icp *icp, u32 vaddr, u32 len)
{
	u32 off;
	char line[128];

	for (off = 0; off < len; off += 32) {
		const u8 *p = icp->fw_va + vaddr + off;
		int z = 0, k;

		for (k = 0; k < 32; k++)
			z |= p[k];
		if (!z)
			continue;
		hex_dump_to_buffer(p, 32, 32, 4, line, sizeof(line), false);
		dev_info(icp->dev, "FWMEM %06x: %s\n", vaddr + off, line);
	}
}

/* run-length summary of how many bytes per row were written (0xaa = untouched fill) */
static void rows_rle(struct t545_icp *icp, const char *tag, const u8 *base, int rows, int stride)
{
	char buf[160];
	int r, n = 0, prev = -1, start = 0, c, k;

	buf[0] = 0;
	for (r = 0; r <= rows; r++) {
		c = -2;
		if (r < rows) {
			c = 0;
			for (k = 0; k < stride; k++)
				c += base[r * stride + k] != 0xaa;
		}
		if (c != prev) {
			if (prev >= 0 && n < (int)sizeof(buf) - 24)
				n += scnprintf(buf + n, sizeof(buf) - n, " %d-%d:%d", start, r - 1, prev);
			if (n > (int)sizeof(buf) - 40) {
				dev_info(icp->dev, "%s%s\n", tag, buf);
				n = 0;
				buf[0] = 0;
			}
			start = r;
			prev = c;
		}
	}
	if (n)
		dev_info(icp->dev, "%s%s\n", tag, buf);
}

/* same for a host buffer, offsets relative to its start */
static void mem_dump(struct t545_icp *icp, const char *tag, const u8 *base, u32 len)
{
	u32 off;
	char line[128];

	for (off = 0; off < len; off += 32) {
		int z = 0, k;

		for (k = 0; k < 32; k++)
			z |= base[off + k];
		if (!z)
			continue;
		hex_dump_to_buffer(base + off, 32, 32, 4, line, sizeof(line), false);
		dev_info(icp->dev, "%s %05x: %s\n", tag, off, line);
	}
}

static void save_output(struct t545_icp *icp, const u8 *y, const u8 *uv, u32 ost, u32 h)
{
	struct file *f = filp_open(outfile, O_CREAT | O_WRONLY | O_TRUNC, 0666);
	loff_t pos = 0;

	if (IS_ERR(f)) {
		dev_err(icp->dev, "cannot open %s: %ld\n", outfile, PTR_ERR(f));
		return;
	}
	kernel_write(f, y, (size_t)ost * h, &pos);
	kernel_write(f, uv, (size_t)ost * (h / 2), &pos);
	filp_close(f, NULL);
	dev_info(icp->dev, "wrote %s: %u bytes\n", outfile, (unsigned int)pos);
}

static void icp_experiments(struct t545_icp *icp, u32 bps)
{
	u32 ipe_handle[7] = { 28, HFI_CMD_IPEBPS_CREATE_HANDLE, 3 /* IPE_NON_RT */, 0x4321, 0, 0, 0 };
	u8 *w8 = (u8 *)icp->work;
	u32 *d, iova = icp->work_iova, i, changed = 0;

	memset(icp->work, 0, WORK_SIZE);
	/* guess: BPS config io mirrors hfi_cmd_ipe_config: image_desc[BPS_IO_IMAGES_MAX] + u64 user_data */
	d = icp->work + WK_BPS_IO / 4;
	{
		u32 ist = istride ? istride : (ifmt == 2 ? EXP_W * 10 / 8 : EXP_W);
		u32 ost = ostride ? ostride : EXP_W;

		set_desc(d + 0 * IMG_DESC_WORDS, ifmt, EXP_W, EXP_H, ist, EXP_H, 0, 0);
		d[3] = bayer;		/* BayerPixelOrder: 0 R, 1 GR, 2 B, 3 GB */
		if (in_w && in_h) {
			d[1] = in_w;
			d[2] = in_h;
		}
		if (ofmt == 21)		/* LINEAR_PLAIN_16 */
			set_desc(d + 1 * IMG_DESC_WORDS, 21, EXP_W, EXP_H, ost * 2, EXP_H, ost * 2, EXP_H / 2);
		else
			set_desc(d + 1 * IMG_DESC_WORDS, 20 /* LINEAR_NV12 */, EXP_W, EXP_H, ost, EXP_H, ost, EXP_H / 2);
	}
	icp_async(icp, bps, 1 /* BPS_CONFIG_IO */, iova + WK_BPS_IO);

	hfi_write(icp, ipe_handle);
	if (hfi_wait(icp, HFI_MSG_IPEBPS_CREATE_HANDLE_ACK, 1000) > 0) {
		u32 ipe = icp->msg[3];

		dev_info(icp->dev, "IPE CREATE_HANDLE_ACK err %#x fw_handle %#x\n", icp->msg[2], ipe);
		d = icp->work + WK_IPE_IO / 4;
		set_desc(d + 0 * IMG_DESC_WORDS, 20, EXP_W, EXP_H, EXP_W, EXP_H, EXP_W, EXP_H / 2);	/* IPE_INPUT_IMAGE_FULL */
		set_desc(d + 8 * IMG_DESC_WORDS, 20, EXP_W, EXP_H, EXP_W, EXP_H, EXP_W, EXP_H / 2);	/* IPE_OUTPUT_IMAGE_DISPLAY */
		icp_async(icp, ipe, 5 /* IPE_CONFIG_IO */, iova + WK_IPE_IO);
	}

	if (exp < 2)
		return;
	/* struct bps_frame_process_data: frame_buffer[9] (4 words each), then the scalar fields */
	memset(w8 + WK_IN, 0x55, EXP_W * 10 / 8 * EXP_H);
	if (rawfile[0]) {
		const struct firmware *rfw;

		if (request_firmware(&rfw, rawfile, icp->dev)) {
			dev_err(icp->dev, "cannot load %s\n", rawfile);
			return;
		}
		if (rfw->size > 0x600000) {
			dev_err(icp->dev, "raw file too big (%zu)\n", rfw->size);
			release_firmware(rfw);
			return;
		}
		memcpy(w8 + WK_IN, rfw->data, rfw->size);
		dev_info(icp->dev, "loaded %s: %zu bytes\n", rawfile, rfw->size);
		release_firmware(rfw);
	} else if (pat) {	/* MIPI10: 4 pixels = 4 high bytes + 1 byte of low bits; pat 1: x gradient, 2: y gradient, 3: checker */
		int x, y;

		for (y = 0; y < EXP_H; y++) {
			u8 *row = w8 + WK_IN + y * (EXP_W * 10 / 8);

			for (x = 0; x < EXP_W; x++) {
				u8 v;

				if (pat == 8) {		/* four 160 px bars: white, red, green, blue on a GR Bayer grid */
					static const u8 bar[4][3] = { { 255, 255, 255 }, { 255, 0, 0 }, { 0, 255, 0 }, { 0, 0, 255 } };
					const u8 *c = bar[(x / 160) & 3];
					bool isr = !(y & 1) && (x & 1), isb = (y & 1) && !(x & 1);

					v = isr ? c[0] : isb ? c[2] : c[1];
				} else if (pat >= 5 && pat <= 7) {	/* single colour scene: 5 = R only, 6 = G only, 7 = B only (GR Bayer) */
					bool isr = !(y & 1) && (x & 1), isb = (y & 1) && !(x & 1);

					v = (pat == 5 && isr) || (pat == 7 && isb) || (pat == 6 && !isr && !isb) ? 0xc8 : 0;
				} else if (pat == 4)	/* GR Bayer scene: G=0x64 R=0xc8 B=0x32 */
					v = !(y & 1) ? ((x & 1) ? 0xc8 : 0x64) : ((x & 1) ? 0x64 : 0x32);
				else
					v = pat == 1 ? x : pat == 2 ? y : ((x ^ y) & 1) ? 0xf0 : 0x10;

				row[(x / 4) * 5 + (x & 3)] = v;
			}
			for (x = 0; x < EXP_W / 4; x++)
				row[x * 5 + 4] = 0;
		}
	}
	memset(w8 + WK_OUT_Y, 0xaa, WK_OUT_UV + EXP_W * EXP_H / 2 - WK_OUT_Y);
	d = icp->work + WK_BPS_FRAME / 4;
	d[0] = iova + WK_IN;
	d[4] = iova + WK_OUT_Y;
	d[5] = iova + WK_OUT_UV;
	d[36] = 1;			/* max_num_cores */
	d[40] = iova + WK_CDM;		/* cdm_buffer_addr */
	d[41] = WK_CDM_SIZE;
	d[42] = iova + WK_IQ;		/* iq_settings_addr */
	d[43] = iova + WK_STRIP;	/* strip_lib_out_addr */
	d[44] = iova + WK_CDMPROG;	/* cdm_prog_addr */
	d[45] = 1;			/* request_id */
	if (autocfg) {	/* the working recipe: demosaic + CC as RGB->YCbCr (half-scale chroma), WB gains 1.0 */
		if (nst < 2)
			nst = (EXP_W + 447) / 448;
		*(u32 *)(w8 + WK_IQ + 0x108) = 1;
		*(u32 *)(w8 + WK_IQ + 0x1a0) = 1;
		*(u32 *)(w8 + WK_IQ + 0x110) = 1;
		*(u32 *)(w8 + WK_IQ + 0x114) = 1;
		if (!regpoke[0])
			strscpy(regpoke, "0x2868=0x04000400,0x286c=0x400,0x2e68=0x0feb004b,0x2e6c=0xfe5,0x2e70=0x0020000f,0x2e74=0xffb,"
				"0x2e78=0x0ff50026,0x2e7c=0x20,0x2e80=0x0fff0000,0x2e84=0xfff", sizeof(regpoke));
	}
	if (!strip0)
		bps_build_striping(w8 + WK_STRIP, EXP_W, EXP_H, nst, ov, 0);
	apply_sets(w8 + WK_STRIP, stset);
	apply_sets(w8 + WK_IQ, iqset);
	if (strip0)
		icp->work[WK_STRIP / 4] = strip0;
	if (iq0)
		icp->work[WK_IQ / 4] = iq0;
	wmb();
	if (regpoke[0]) {	/* write BPS registers directly (persist until the next HW reset) */
		void __iomem *r = ioremap(BPS_BASE, BPS_SPAN);
		char buf[512], *p = buf, *tok;

		strscpy(buf, regpoke, sizeof(buf));
		while (r && (tok = strsep(&p, ","))) {
			char *eq = strchr(tok, '=');
			unsigned long off, val;

			if (!eq)
				continue;
			*eq = 0;
			if (kstrtoul(tok, 0, &off) || kstrtoul(eq + 1, 0, &val) || off >= BPS_SPAN)
				continue;
			writel(val, r + off);
		}
		if (r)
			iounmap(r);
	}
	icp_async(icp, bps, 2 /* BPS_FRAME_PROCESS */, iova + WK_BPS_FRAME);
	if (loop > 1) {		/* repeat the same frame to check stability and measure the per-frame time */
		int it, okc = 1;
		ktime_t t0 = ktime_get();

		for (it = 1; it < loop; it++) {
			if (reconf && icp_async(icp, bps, 1, iova + WK_BPS_IO) <= 0)
				break;
			d[45] = it + 1;			/* request_id */
			wmb();
			if (icp_async(icp, bps, 2, iova + WK_BPS_FRAME) > 0 && !icp->msg[7])
				okc++;
		}
		dev_info(icp->dev, "LOOP: %d/%d frames ok, %lld us per frame\n", okc, loop,
			 ktime_to_us(ktime_sub(ktime_get(), t0)) / max(loop - 1, 1));
	}
	msleep(100);
	hfi_drain_debug(icp);
	{
		u32 cy = 0, cuv = 0;
		u32 sum_y = 0, sum_u = 0;

		for (i = 0; i < EXP_W * EXP_H; i++) {
			cy += w8[WK_OUT_Y + i] != 0xaa;
			sum_y += w8[WK_OUT_Y + i];
		}
		for (i = 0; i < EXP_W * EXP_H / 2; i++) {
			cuv += w8[WK_OUT_UV + i] != 0xaa;
			sum_u += w8[WK_OUT_UV + i];
		}
		dev_info(icp->dev, "BPS output: Y changed %u/%u (mean %u), UV changed %u/%u (mean %u)\n", cy, EXP_W * EXP_H,
			 sum_y / (EXP_W * EXP_H), cuv, EXP_W * EXP_H / 2, sum_u / (EXP_W * EXP_H / 2));
		dev_info(icp->dev, "BPS output: Y[0..15] %16ph UV[0..15] %16ph\n", w8 + WK_OUT_Y, w8 + WK_OUT_UV);
		dev_info(icp->dev, "BPS output: Y(240,0) %16ph Y(240,300) %16ph Y(100,472) %16ph Y(400,600) %16ph\n",
			 w8 + WK_OUT_Y + 240 * EXP_W, w8 + WK_OUT_Y + 240 * EXP_W + 300, w8 + WK_OUT_Y + 100 * EXP_W + 472,
			 w8 + WK_OUT_Y + 400 * EXP_W + 600);
		dev_info(icp->dev, "BPS output: UV(120,0) %16ph UV(120,300) %16ph UV(50,300) %16ph\n",
			 w8 + WK_OUT_UV + 120 * EXP_W, w8 + WK_OUT_UV + 120 * EXP_W + 300, w8 + WK_OUT_UV + 50 * EXP_W + 300);
		{
			char b[200];
			int n = 0, r, k, mx, first;

			for (r = 0; r < EXP_H && n < 180; r += 20) {
				mx = 0;
				first = -1;
				for (k = 0; k < EXP_W; k++) {
					u8 v = w8[WK_OUT_Y + r * EXP_W + k];

					if (v > mx)
						mx = v;
					if (v && first < 0)
						first = k;
				}
				n += scnprintf(b + n, sizeof(b) - n, " %d:%d/%d", r, mx, first);
			}
			dev_info(icp->dev, "BPS output: Y row max/firstnz%s\n", b);
		}
		{
			u32 nz = 0, sm = 0;
			int x;

			for (x = 0; x < 400; x++) {
				u8 v = w8[WK_OUT_Y + 100 * EXP_W + x];

				nz += v != 0;
				sm += v;
			}
			dev_info(icp->dev, "BPS output: Ynz100 %u sum %u\n", nz, sm);
			if (uvdump >= 0) {
				int rr;

				for (rr = uvdump; rr < uvdump + 2; rr++)
					mem_dump(icp, "UVROW", w8 + WK_OUT_UV + rr * EXP_W, 96);
			}
			if (rowdump > 0) {
				int rr;

				for (rr = rowdump; rr < rowdump + 2; rr++)
					mem_dump(icp, "YROW", w8 + WK_OUT_Y + rr * EXP_W, EXP_W);
			}
			if (pat == 1) {
				u32 good100 = 0, good300 = 0, run = 0;
				bool inrun = true;

				for (x = 0; x < EXP_W; x++) {
					u8 e = x & 0xff;

					good100 += w8[WK_OUT_Y + 100 * EXP_W + x] == e;
					good300 += w8[WK_OUT_Y + 300 * EXP_W + x] == e;
					if (inrun && w8[WK_OUT_Y + 100 * EXP_W + x] == e)
						run++;
					else
						inrun = false;
				}
				dev_info(icp->dev, "BPS output: Ygood100 %u Ygood300 %u firstbad100 %u\n", good100, good300, run);
				{
					char b2[200];
					int n2 = 0, rr, xx;

					for (rr = 0; rr < EXP_H && n2 < 170; rr += 40) {
						u32 gl = 0, gr = 0;

						for (xx = 0; xx < EXP_W; xx++) {
							bool ok = w8[WK_OUT_Y + rr * EXP_W + xx] == (xx & 0xff);

							if (xx < EXP_W / 2)
								gl += ok;
							else
								gr += ok;
						}
						n2 += scnprintf(b2 + n2, sizeof(b2) - n2, " r%d:%u/%u", rr, gl, gr);
					}
					dev_info(icp->dev, "BPS output: good L/R per row%s\n", b2);
				}
			}
		}
		if (ofmt == 21) {
			int rr, done = 0, lastrow = -1, partial = 0;

			for (rr = 0; rr < EXP_H; rr++) {
				const u8 *row = w8 + WK_OUT_Y + rr * EXP_W * 2;
				bool f = row[0] != 0xaa || row[1] != 0xaa;
				bool l = row[EXP_W * 2 - 2] != 0xaa || row[EXP_W * 2 - 1] != 0xaa;

				done += f && l;
				partial += f != l;
				if (f)
					lastrow = rr;
			}
			dev_info(icp->dev, "BPS output: P16 rows complete %d partial %d lastrow %d\n", done, partial, lastrow);
		}
		if (ofmt == 21)
			dev_info(icp->dev, "BPS output: P16(240,300) %16ph P16(100,10) %16ph P16(400,600) %16ph\n",
				 w8 + WK_OUT_Y + 240 * EXP_W * 2 + 600, w8 + WK_OUT_Y + 100 * EXP_W * 2 + 20,
				 w8 + WK_OUT_Y + 400 * EXP_W * 2 + 1200);
		if (pat == 8) {
			int b, xx;
			char b3[160];
			int n3 = 0;

			for (b = 0; b < 4; b++) {
				xx = b * 160 + 80;
				n3 += scnprintf(b3 + n3, sizeof(b3) - n3, " bar%d Y=%u Cb=%u Cr=%u", b, w8[WK_OUT_Y + 240 * EXP_W + xx],
						w8[WK_OUT_UV + 120 * EXP_W + (xx & ~1)], w8[WK_OUT_UV + 120 * EXP_W + (xx & ~1) + 1]);
			}
			dev_info(icp->dev, "BPS output: BARS%s\n", b3);
		}
		rows_rle(icp, "Yrows", w8 + WK_OUT_Y, EXP_H, EXP_W);
		rows_rle(icp, "UVrows", w8 + WK_OUT_UV, EXP_H / 2, EXP_W);
	}
	if (rawfile[0])
		save_output(icp, w8 + WK_OUT_Y, w8 + WK_OUT_UV, ostride ? ostride : EXP_W, EXP_H);
	(void)changed;
	if (dumphang & 1)
		fw_dump(icp, 0x1107ec, 19328);
	if (dumphang & 2)	/* CDM buffer the firmware filled: register writes it issued */
		mem_dump(icp, "CDMBUF", w8 + WK_CDM, 0x8000);
	if (dumphang & 4)
		mem_dump(icp, "CDMPROG", w8 + WK_CDMPROG, 0x400);
}

/* ---- /dev/t545-isp: frames on demand through the BPS handle created at probe (the recipe of autocfg=1) ---- */

static int isp_ov = 8, isp_maxw = 448;
module_param(isp_ov, int, 0600);
MODULE_PARM_DESC(isp_ov, "stripe fetch margin, pixels");
module_param(isp_maxw, int, 0600);
MODULE_PARM_DESC(isp_maxw, "max fetched stripe width (RGB path breaks above ~480)");

struct isp_dbuf {
	struct dma_buf *db;
	struct dma_buf_attachment *at;
	struct sg_table *sgt;
	enum dma_data_direction dir;
	dma_addr_t iova;
	size_t len;
};

static void isp_dbuf_put(struct isp_dbuf *b)
{
	if (!b->db)
		return;
	if (!IS_ERR_OR_NULL(b->sgt))
		dma_buf_unmap_attachment_unlocked(b->at, b->sgt, b->dir);
	if (!IS_ERR_OR_NULL(b->at))
		dma_buf_detach(b->db, b->at);
	dma_buf_put(b->db);
	b->db = NULL;
}

/* import a dma-buf into the ICP IOMMU domain; the BPS takes one address per plane, so it must be IOVA-contiguous */
static int isp_dbuf_get(struct t545_icp *icp, int fd, enum dma_data_direction dir, struct isp_dbuf *b)
{
	struct scatterlist *sg;
	dma_addr_t next;
	int i, ret;

	memset(b, 0, sizeof(*b));
	b->dir = dir;
	b->db = dma_buf_get(fd);
	if (IS_ERR(b->db)) {
		ret = PTR_ERR(b->db);
		b->db = NULL;
		return ret;
	}
	b->at = dma_buf_attach(b->db, icp->dev);
	if (IS_ERR(b->at)) {
		ret = PTR_ERR(b->at);
		goto err;
	}
	b->sgt = dma_buf_map_attachment_unlocked(b->at, dir);
	if (IS_ERR(b->sgt)) {
		ret = PTR_ERR(b->sgt);
		goto err;
	}
	b->iova = next = sg_dma_address(b->sgt->sgl);
	for_each_sgtable_dma_sg(b->sgt, sg, i) {
		if (sg_dma_address(sg) != next) {
			dev_err(icp->dev, "dma-buf fd %d is not contiguous in IOVA space\n", fd);
			ret = -EINVAL;
			goto err;
		}
		next += sg_dma_len(sg);
	}
	b->len = next - b->iova;
	return 0;
err:
	isp_dbuf_put(b);
	return ret;
}

/* WB13 gains and the colour correction matrix (used as RGB -> YCbCr with half-scale chroma), written straight to the BPS */
/* @lin_black: the black level (wb_off) is subtracted by the linearization already, the WB offsets stay 0 */
static void isp_program_colour(struct t545_icp *icp, const struct t545_isp_frame *f, bool lin_black)
{
	static const s16 bt601[9] = { 38, 75, 15, -11, -21, 32, 32, -27, -5 };	/* rows Y, Cb/2, Cr/2 x cols R, G, B */
	/* Y -48: the 14 -> 8 bit output rounding turns >= 16352 into 256, which wraps to black */
	static const s16 bt601_off[3] = { -48, 4095, 4095 };
	static const s16 unity[9] = { 128, 0, 0, 0, 128, 0, 0, 0, 128 }, zero[3];
	/*
	 * T545_ISP_F_GAMMA: colour transform (CST) after the GLUT, BT.601 full range, Q10, 10-bit data. Per channel 4
	 * registers from 0x3468 (CamX camxbpscst12 packing): m0 [12:0] | m1 [28:16]; m2 [12:0]; input offset (subtracted)
	 * [10:0] | output offset [26:16], 11-bit signed; clamp min [9:0] | max [25:16]. Max 0x3fc: 1023 rounds to 256 in
	 * the 8-bit output and wraps to 0. (Max 0 = the reset value made the CST look broken: everything clamped to 0.)
	 */
	static const s16 cst601[3][4] = { { 306, 601, 117, 0 }, { -173, -339, 512, 512 }, { 512, -429, -83, 512 } };
	bool gamma = f->flags & T545_ISP_F_GAMMA, user = f->flags & T545_ISP_F_CC;
	const s16 *m = user ? f->cc : gamma ? unity : bt601, *o = user ? f->cc_off : gamma ? zero : bt601_off;
	int k;
	u32 gr = f->wb[0] ?: 0x400, gg = f->wb[1] ?: 0x400, gb = f->wb[2] ?: 0x400;
	void __iomem *r = icp->bps_regs;

#define CC(row, col)	((u32)m[(row) * 3 + (col)] & 0xfff)
	bool wbo = (f->flags & T545_ISP_F_WB_OFF) && !lin_black;

	writel((gg & 0x7fff) | (gb & 0x7fff) << 16, r + 0x2868);	/* WB: G | B << 16, Q10 */
	writel(gr & 0x7fff, r + 0x286c);				/* WB: R */
	/* WB input offsets, 15-bit signed: out = clip((in + offset) * gain); always written, they stick otherwise */
	writel(wbo ? ((u32)f->wb_off[1] & 0x7fff) | ((u32)f->wb_off[2] & 0x7fff) << 16 : 0, r + 0x2870);
	writel(wbo ? (u32)f->wb_off[0] & 0x7fff : 0, r + 0x2874);
	/* CC: a register pair per input channel G, B, R; low / high half = output 0 / 1, single register = output 2 */
	writel(CC(0, 1) | CC(1, 1) << 16, r + 0x2e68);
	writel(CC(2, 1), r + 0x2e6c);
	writel(CC(0, 2) | CC(1, 2) << 16, r + 0x2e70);
	writel(CC(2, 2), r + 0x2e74);
	writel(CC(0, 0) | CC(1, 0) << 16, r + 0x2e78);
	writel(CC(2, 0), r + 0x2e7c);
	writel(((u32)o[0] & 0x1fff) | ((u32)o[1] & 0x1fff) << 16, r + 0x2e80);
	writel((u32)o[2] & 0x1fff, r + 0x2e84);
#undef CC
	for (k = 0; gamma && k < 3; k++) {
		const s16 *c = cst601[k];

		writel(((u32)c[0] & 0x1fff) | ((u32)c[1] & 0x1fff) << 16, r + 0x3468 + 0x10 * k);
		writel((u32)c[2] & 0x1fff, r + 0x346c + 0x10 * k);
		writel(((u32)c[3] & 0x7ff) << 16, r + 0x3470 + 0x10 * k);
		writel(0x3fc << 16, r + 0x3474 + 0x10 * k);
	}
}

/*
 * debug (writable at runtime), "off=val,...": isp_poke = BPS register writes after the colour setup of every frame,
 * isp_iq = words of the firmware IQ settings (BpsIQSettings offsets) on top of the driver's defaults
 */
static char isp_poke[512], isp_iq[256], isp_st[256];
module_param_string(isp_poke, isp_poke, sizeof(isp_poke), 0444);
module_param_string(isp_iq, isp_iq, sizeof(isp_iq), 0444);
module_param_string(isp_st, isp_st, sizeof(isp_st), 0444);	/* words of the striping buffer */

static void isp_apply_spec(const char *spec, u32 span, void (*put)(void *ctx, u32 off, u32 val), void *ctx)
{
	char buf[512], *p = buf, *tok;

	strscpy(buf, spec, sizeof(buf));
	while ((tok = strsep(&p, ",\n"))) {
		char *eq = strchr(tok, '=');
		unsigned long off, val;

		if (!eq)
			continue;
		*eq = 0;
		if (kstrtoul(tok, 0, &off) || kstrtoul(eq + 1, 0, &val) || off >= span || (off & 3))
			continue;
		put(ctx, off, val);
	}
}

static void isp_put_reg(void *ctx, u32 off, u32 val)
{
	writel(val, (u8 __iomem *)ctx + off);
}

static void isp_put_word(void *ctx, u32 off, u32 val)
{
	*(u32 *)((u8 *)ctx + off) = val;
}

static void isp_apply_poke(struct t545_icp *icp)
{
	isp_apply_spec(isp_poke, BPS_SPAN, isp_put_reg, (void __force *)icp->bps_regs);
}

/* debug: isp_dump=<off>,<len> prints that BPS register range after every frame */
static unsigned int isp_dump[2];
static int isp_dump_n;
module_param_array(isp_dump, uint, &isp_dump_n, 0444);

static void isp_dump_regs(struct t545_icp *icp)
{
	u32 off = isp_dump[0] & ~3u, end = min(off + isp_dump[1], (u32)BPS_SPAN), v[4];
	int i;

	for (; off < end; off += 16) {
		for (i = 0; i < 4; i++)
			v[i] = off + 4 * i < BPS_SPAN ? readl(icp->bps_regs + off + 4 * i) : 0;
		dev_info(icp->dev, "reg %04x: %08x %08x %08x %08x\n", off, v[0], v[1], v[2], v[3]);
	}
}

/*
 * LUTs reach the BPS only through the CDM: the firmware runs the programs of the CDMProgramArray (FRAME_PROCESS
 * cdmProgramArrayAddr) before the frame. Found in CamX (camxbpsgamma16: WriteDMI(0x3208, LUT 1..3, 0x100 bytes each)):
 * generic DMI command 0x1 (the BPS CDM rejects DMI_32 0xa as "invalid command"), CdmProgram LEN = bytes - 1.
 */
#define WK_PROG_CMD		0x400	/* inside WK_CDMPROG: CDM command buffer */
#define WK_PROG_LUT		0x800	/* LUT data */
#define BPS_GLUT_DMI_CFG	0x3208	/* LUT select 1..3 = colour matrix outputs 0..2 */
#define CDM_CMD_DMI		0x1
#define PROG_BPS_GLUT		7	/* firmware ProgramType BPS_GLUT_LUT_PROGRAM */
#define GLUT_ENTRIES		64	/* per channel: 14-bit input in 64 segments, output 10 bit */

/*
 * Lens shading (camxbpslsc34: WriteDMI(0x2608, LUT 1 and 2, 0x374 bytes each)): mesh of 17 x 13 gains per Bayer channel,
 * two channels per 32-bit entry (low [12:0], high [25:13]); LUT 1 = channels 0 | 1 << 13, LUT 2 = 3 | 2 << 13.
 */
#define BPS_LSC_DMI_CFG		0x2608
#define PROG_BPS_LSC		5	/* BPS_LENS_ROLLOFF_LUT_PROGRAM */
#define LSC_ENTRIES		(17 * 13)

/*
 * Linearization (camxbpslinearization34: WriteDMI(0x1808, LUT 1, 0x90 bytes) + 16 registers from 0x1868): per channel 8
 * knee points (14 bit, two per register) and 9 segments, LUT word 4 * segment + channel = base [13:0] | slope [27:14].
 */
#define BPS_LIN_DMI_CFG		0x1808
#define PROG_BPS_LIN		1	/* BPS_LINEARIZATION_LUT_PROGRAM */
#define LIN_ENTRIES		36

/*
 * LSC34 geometry (CamX, camera.qcom.so 0x124ff8): 16 x 12 blocks over the Bayer channel plane (w/2 x h/2), 2^n
 * subgrids per block, n from 3 down until the mesh overhang is less than a block and a subgrid has at least 9 pixels.
 * Unlike CamX the mesh is anchored at the top left corner, not centred: the hardware interpolates correctly only from a
 * subgrid boundary horizontally (a stripe start inside a subgrid, Bx_d1 != 0, breaks the ramp: there is no horizontal
 * counterpart of the vertical phase register 0x2680), so the frame and every stripe start on one. @step: stripe step
 * (multiple of 8 and of a subgrid pair) that keeps every stripe fetch within isp_maxw.
 */
struct isp_lsc_geo {
	u32 n, sgw, sgh, bw, bh, xdelta, ydelta, step;
};

static bool isp_lsc_geometry(u32 w, u32 h, struct isp_lsc_geo *g)
{
	int wc = w / 2, hc = h / 2, n;

	for (n = 3; n >= 0; n--) {
		int sgw = DIV_ROUND_UP(DIV_ROUND_UP(wc, 16), 1 << n), sgh = DIV_ROUND_UP(DIV_ROUND_UP(hc, 12), 1 << n);
		int bw = sgw << n, bh = sgh << n;
		u32 l = lcm(2 * sgw, 8);

		if (bh * 12 - hc >= bh || bw * 16 - wc >= bw || sgh < 9 || sgw < 9 || bw < 18 || bh < 9)
			continue;
		g->step = (max(isp_maxw - 2 * isp_ov, 64) / l) * l;
		if (!g->step)
			return false;
		g->n = n;
		g->sgw = sgw;
		g->sgh = sgh;
		g->bw = bw;
		g->bh = bh;
		g->xdelta = clamp(0x100000 / sgw, 0x200, 0x1c71c);
		g->ydelta = clamp(0x100000 / sgh, 0x400, 0x1c71c);
		return true;
	}
	return false;
}

/* gain of the user grid at (uq, vq), positions in grid nodes, Q8; linear extrapolation past the last nodes */
static u32 isp_lsc_sample(const u16 *g, int uq, int vq)
{
	int i = clamp(uq >> 8, 0, T545_ISP_LSC_COLS - 2), j = clamp(vq >> 8, 0, T545_ISP_LSC_ROWS - 2);
	s64 fu = uq - (i << 8), fv = vq - (j << 8);
	const u16 *r0 = g + j * T545_ISP_LSC_COLS + i, *r1 = r0 + T545_ISP_LSC_COLS;
	s64 a = r0[0] * 256 + (r0[1] - r0[0]) * fu, b = r1[0] * 256 + (r1[1] - r1[0]) * fu;

	return clamp_t(s64, (a * 256 + (b - a) * fv + (1 << 15)) >> 16, 0, 0x1fff);
}

/*
 * The two LSC LUTs for frame size (w, h): BPS mesh node (i, j) at channel pixel (i * bw, j * bh), resampled from the
 * user grid. Hardware channels 0..3 = R, Gr, Gb, B (0 and 3 measured, the greens are nearly equal anyway).
 */
static void isp_lsc_luts(const struct t545_isp_lsc *l, u32 w, u32 h, const struct isp_lsc_geo *g, u32 *lut)
{
	int i, j, c;

	for (j = 0; j < 13; j++) {
		for (i = 0; i < 17; i++) {
			int uq = i * g->bw * 16 * 256 / (w / 2), vq = j * g->bh * 12 * 256 / (h / 2);
			u32 v[4];

			for (c = 0; c < 4; c++)
				v[c] = isp_lsc_sample(&l->gain[c][0][0], uq, vq);
			lut[j * 17 + i] = v[0] | v[1] << 13;
			lut[LSC_ENTRIES + j * 17 + i] = v[3] | v[2] << 13;
		}
	}
}

/*
 * Black level before the lens shading: linearization per channel (R, Gr, Gb, B) with knee 0 at the black level, 0
 * below it and slope 1.0 (Q12) above. Registers from 0x1868 hold the 8 knees of each channel, two per register.
 */
static void isp_lin_black(struct t545_icp *icp, const s16 *wb_off, u8 *iq, u32 *lut)
{
	int c, k;

	for (c = 0; c < 4; c++) {
		u32 bl = clamp(-(int)wb_off[c == 0 ? 0 : c == 3 ? 2 : 1], 0, 16383);

		for (k = 0; k < 4; k++)
			writel((k ? 16383 : bl) | 16383 << 16, icp->bps_regs + 0x1868 + 4 * (4 * c + k));
	}
	for (k = 0; k < 9; k++)
		for (c = 0; c < 4; c++)
			lut[4 * k + c] = k ? 0x1000 << 14 : 0;
	put32(iq, 0x2c, 1);			/* linearizationParameters.EN */
}

static u32 isp_lsc_stripes(u32 w, const struct isp_lsc_geo *g)
{
	return w > isp_ov + g->step ? 1 + DIV_ROUND_UP(w - isp_ov - g->step, g->step) : 1;
}

/*
 * Registers from 0x2668 (CamX writes them through the CDM, the firmware does not): blocks - 1 per direction, block
 * size - 1, subgrid size - 1 with the 2^20 / size interpolation steps, start pixel offsets (0x2678, the firmware fills
 * it too), 0, initial vertical phase. IQ LensRollOffParameters: the firmware programs 0x2660 / 0x2678 from them. The
 * stripes' Rolloffv34StripingOutputParams (+0xbc) {Lx_start = block, Bx_start = subgrid, Bx_d1 = pixel} x (left,
 * right): measured, the DWARF names suggest another order.
 */
static void isp_lsc_program(struct t545_icp *icp, u8 *iq, u8 *strip, u32 nst, const struct isp_lsc_geo *g)
{
	void __iomem *r = icp->bps_regs;
	u32 k;

	writel(15 | 11 << 4, r + 0x2668);
	writel((g->bw - 1) | (g->bh - 1) << 16, r + 0x266c);
	writel((g->sgw - 1) | g->xdelta << 12, r + 0x2670);
	writel((g->sgh - 1) | g->ydelta << 12, r + 0x2674);
	writel(0, r + 0x2678);
	writel(0, r + 0x267c);
	writel(0, r + 0x2680);
	memset(iq + 0xdc, 0, 0x2c);		/* BpsIQSettings.lensRollOffParameters */
	put32(iq, 0xdc, 1);			/* EN */
	put32(iq, 0xe0, g->n);			/* NUM_SUBBLOCKS (log2) */
	put32(iq, 0xe4, g->sgw - 1);		/* subgridWidth */
	put32(iq, 0xe8, g->bw - 1);		/* meshGridBwidth */
	put32(iq, 0xf8, 15);			/* numHorizontalMeshGains */
	for (k = 0; k < nst; k++) {
		u8 *st = strip + 0x178 + 0x15c * k;
		u32 sub = *(u16 *)st / 2 / g->sgw;	/* fetch start: on a subgrid boundary by construction */

		put16(st, 0xbc, sub >> g->n);
		put16(st, 0xbe, sub & ((1 << g->n) - 1));
		put16(st, 0xc0, 0);
		put16(st, 0xc2, sub >> g->n);
		put16(st, 0xc4, sub & ((1 << g->n) - 1));
		put16(st, 0xc6, 0);
	}
}

/* one DMI program: @n LUTs of @words each from @lut (LUT select 1..n), commands at @cmd; returns the next free word */
static u32 *isp_add_program(struct t545_icp *icp, u32 *prog, u32 *cmd, const u32 *lut, u32 *dst, int n, int words,
			    u32 dmi_cfg, u32 type)
{
	u32 *w8 = icp->work, iova = icp->work_iova;
	int k;

	memcpy(dst, lut, n * words * 4);
	for (k = 0; k < n; k++) {
		/* struct cdm_dmi_cmd: length - 1 | cmd << 24, LUT address, DMI config register | LUT select << 24 */
		cmd[3 * k] = (words * 4 - 1) | CDM_CMD_DMI << 24;
		cmd[3 * k + 1] = iova + (dst - w8) * 4 + words * 4 * k;
		cmd[3 * k + 2] = dmi_cfg | (k + 1) << 24;
	}
	/* struct CdmProgram: BASE, RESERVED:12 LEN:20 (bytes - 1), programType, uID, hasSingleReg, allocated internally */
	prog[0] = iova + (cmd - w8) * 4;
	prog[1] = (n * 12 - 1) << 12;
	prog[2] = type;
	return dst + n * words;
}

/*
 * GLUT entry: base [9:0] = output at the segment start, delta [19:10] = rise over the segment (the hardware
 * interpolates with the low 8 input bits). @curves: T545_ISP_GAMMA_POINTS points per channel, or NULL.
 */
static void isp_build_programs(struct t545_icp *icp, const u16 *curves, const u32 *lin, const u32 *lsc)
{
	u32 *pa = icp->work + WK_CDMPROG / 4, *cmd = icp->work + (WK_CDMPROG + WK_PROG_CMD) / 4;
	u32 *lut = icp->work + (WK_CDMPROG + WK_PROG_LUT) / 4, glut[3 * GLUT_ENTRIES];
	int c, i, n = 0;

	/* struct CDMProgramArray: allocator, numPrograms, CdmProgram[] (6 words each) */
	memset(pa, 0, 0x40);
	if (curves) {
		for (c = 0; c < 3; c++) {
			const u16 *p = curves + c * T545_ISP_GAMMA_POINTS;

			for (i = 0; i < GLUT_ENTRIES; i++)
				glut[c * GLUT_ENTRIES + i] = p[i] | clamp_t(int, p[i + 1] - p[i], 0, 0x3ff) << 10;
		}
		lut = isp_add_program(icp, pa + 2 + 6 * n++, cmd, glut, lut, 3, GLUT_ENTRIES, BPS_GLUT_DMI_CFG,
				      PROG_BPS_GLUT);
		cmd += 3 * 3;
	}
	if (lin) {
		lut = isp_add_program(icp, pa + 2 + 6 * n++, cmd, lin, lut, 1, LIN_ENTRIES, BPS_LIN_DMI_CFG,
				      PROG_BPS_LIN);
		cmd += 3;
	}
	if (lsc) {
		lut = isp_add_program(icp, pa + 2 + 6 * n++, cmd, lsc, lut, 2, LSC_ENTRIES, BPS_LSC_DMI_CFG,
				      PROG_BPS_LSC);
		cmd += 2 * 3;
	}
	pa[1] = n;
}

static void icp_shutdown(struct t545_icp *icp, bool pc_prep);

static int isp_process(struct t545_icp *icp, struct t545_isp_frame *f, const struct t545_isp_lsc *lsc_cfg)
{
	u32 w = f->width, h = f->height, ist = f->in_stride, ost = f->out_stride, iova = icp->work_iova;
	u64 in_bytes, y_bytes, uv_bytes;
	u32 a_in, a_y, a_uv, geo[6];
	struct isp_dbuf ib = {}, ob = {};
	u8 *w8 = (u8 *)icp->work;
	bool gamma = f->flags & T545_ISP_F_GAMMA, lsc, bl;
	u16 curves[3 * T545_ISP_GAMMA_POINTS];
	struct isp_lsc_geo lgeo;
	int n, ret = 0;
	u32 nst, lin_lut[LIN_ENTRIES];
	u32 *d;
	ktime_t t0;

	if (w < 64 || h < 64 || w > 8192 || h > 8192 || ((w | h) & 1) || f->bayer > 3 ||
	    (f->in_format != T545_ISP_FMT_MIPI10 && f->in_format != T545_ISP_FMT_RAW8))
		return -EINVAL;
	if (ist < (f->in_format == T545_ISP_FMT_MIPI10 ? DIV_ROUND_UP(w * 10, 8) : w) || ist > 32768 ||
	    ost < w || ost > 32768)
		return -EINVAL;
	if (gamma) {
		if (copy_from_user(curves, u64_to_user_ptr(f->gamma_ptr), sizeof(curves)))
			return -EFAULT;
		for (n = 0; n < ARRAY_SIZE(curves); n++)
			if (curves[n] > 0x3ff)
				return -EINVAL;
	}
	in_bytes = (u64)ist * h;
	y_bytes = (u64)ost * h;
	uv_bytes = (u64)ost * (h / 2);

	lsc = (lsc_cfg->flags & T545_ISP_LSC_F_ON) && isp_lsc_geometry(w, h, &lgeo);
	bl = lsc && (f->flags & T545_ISP_F_WB_OFF);
	nst = lsc ? isp_lsc_stripes(w, &lgeo) : DIV_ROUND_UP(w, max(isp_maxw - 2 * isp_ov, 64));
	/* WK_CDMPROG - WK_STRIP = 32768 bytes -> 0x178 + 90 * 0x15c = 31696 bytes max */
	if (!nst || nst > 90)
		return -EINVAL;

	if (f->in_fd >= 0) {
		ret = isp_dbuf_get(icp, f->in_fd, DMA_TO_DEVICE, &ib);
		if (ret)
			return ret;
		if ((u64)f->in_offset + in_bytes > ib.len) {
			ret = -EINVAL;
			goto out;
		}
		a_in = ib.iova + f->in_offset;
	} else {
		if (in_bytes > WK_OUT_Y - WK_IN || f->in_len < in_bytes) {
			ret = in_bytes > WK_OUT_Y - WK_IN ? -E2BIG : -EINVAL;
			goto out;
		}
		if (copy_from_user(w8 + WK_IN, u64_to_user_ptr(f->in_ptr), in_bytes)) {
			ret = -EFAULT;
			goto out;
		}
		a_in = iova + WK_IN;
	}
	if (f->out_fd >= 0) {
		ret = isp_dbuf_get(icp, f->out_fd, DMA_FROM_DEVICE, &ob);
		if (ret)
			goto out;
		if ((u64)f->out_y_offset + y_bytes > ob.len || (u64)f->out_uv_offset + uv_bytes > ob.len) {
			ret = -EINVAL;
			goto out;
		}
		a_y = ob.iova + f->out_y_offset;
		a_uv = ob.iova + f->out_uv_offset;
	} else {
		if (y_bytes > WK_OUT_UV - WK_OUT_Y || uv_bytes > WORK_SIZE - WK_OUT_UV) {
			ret = -E2BIG;
			goto out;
		}
		if ((u64)f->out_y_offset + y_bytes > f->out_len || (u64)f->out_uv_offset + uv_bytes > f->out_len) {
			ret = -EINVAL;
			goto out;
		}
		a_y = iova + WK_OUT_Y;
		a_uv = iova + WK_OUT_UV;
	}

	/* CONFIG_IO only when the geometry changes (the handle keeps it between frames) */
	geo[0] = w;
	geo[1] = h;
	geo[2] = f->in_format;
	geo[3] = f->bayer;
	geo[4] = ist;
	geo[5] = ost;
	if (memcmp(geo, icp->cfg, sizeof(geo))) {
		d = icp->work + WK_BPS_IO / 4;
		memset(d, 0, WK_IPE_IO - WK_BPS_IO);
		set_desc(d, f->in_format, w, h, ist, h, 0, 0);
		d[3] = f->bayer;
		set_desc(d + IMG_DESC_WORDS, 20 /* LINEAR_NV12 */, w, h, ost, h, ost, h / 2);
		wmb();
		n = icp_async(icp, icp->bps, 1 /* BPS_CONFIG_IO */, iova + WK_BPS_IO);
		if (n < 8 || icp->msg[7]) {
			memset(icp->cfg, 0, sizeof(icp->cfg));
			f->fw_status = n >= 8 ? icp->msg[7] : 0;
			ret = n <= 0 ? -ETIMEDOUT : -EIO;
			if (n <= 0) {
				/* stop hung A5/BPS before unmapping dma-bufs */
				icp_shutdown(icp, false);
				icp->need_boot = true;
			}
			goto out;
		}
		memcpy(icp->cfg, geo, sizeof(geo));
		dev_info(icp->dev, "ISP: configured %ux%u fmt %u bayer %u stride %u -> NV12 stride %u\n", w, h,
			 f->in_format, f->bayer, ist, ost);
	}

	bps_build_striping(w8 + WK_STRIP, w, h, nst, isp_ov, lsc ? lgeo.step : 0);
	memset(w8 + WK_IQ, 0, WK_STRIP - WK_IQ);
	put32(w8 + WK_IQ, 0x108, 1);	/* demosaic */
	put32(w8 + WK_IQ, 0x110, 1);	/* no directional interpolation */
	put32(w8 + WK_IQ, 0x114, 1);
	put32(w8 + WK_IQ, 0x1a0, 1);	/* colour correction: RGB -> YCbCr, or RGB -> RGB with T545_ISP_F_GAMMA */
	if (gamma) {
		put32(w8 + WK_IQ, 0x1a8, 1);	/* GLUT */
		put32(w8 + WK_IQ, 0x1ac, 1);	/* colour transform (CST) */
	}
	if (lsc) {
		isp_lsc_program(icp, w8 + WK_IQ, w8 + WK_STRIP, nst, &lgeo);
		isp_lsc_luts(lsc_cfg, w, h, &lgeo, icp->lsc_lut);
	}
	if (bl)
		isp_lin_black(icp, f->wb_off, w8 + WK_IQ, lin_lut);
	if (isp_iq[0])
		isp_apply_spec(isp_iq, WK_STRIP - WK_IQ, isp_put_word, w8 + WK_IQ);
	if (isp_st[0])
		isp_apply_spec(isp_st, WK_CDMPROG - WK_STRIP, isp_put_word, w8 + WK_STRIP);
	isp_build_programs(icp, gamma ? curves : NULL, bl ? lin_lut : NULL, lsc ? icp->lsc_lut : NULL);
	d = icp->work + WK_BPS_FRAME / 4;
	memset(d, 0, 0x100);
	d[0] = a_in;
	d[4] = a_y;
	d[5] = a_uv;
	d[36] = 1;			/* max_num_cores */
	d[40] = iova + WK_CDM;
	d[41] = WK_CDM_SIZE;
	d[42] = iova + WK_IQ;
	d[43] = iova + WK_STRIP;
	d[44] = iova + WK_CDMPROG;
	d[45] = ++icp->req_id;
	isp_program_colour(icp, f, bl);
	if (isp_poke[0])
		isp_apply_poke(icp);
	wmb();
	t0 = ktime_get();
	n = icp_async(icp, icp->bps, 2 /* BPS_FRAME_PROCESS */, iova + WK_BPS_FRAME);
	f->hw_us = ktime_us_delta(ktime_get(), t0);
	if (n <= 0) {
		memset(icp->cfg, 0, sizeof(icp->cfg));
		/* stop hung A5/BPS before unmapping dma-buf IOVAs */
		icp_shutdown(icp, false);
		icp->need_boot = true;
		ret = -ETIMEDOUT;
		goto out;
	}
	if (n < 8) {
		memset(icp->cfg, 0, sizeof(icp->cfg));
		ret = -EIO;
		goto out;
	}
	f->fw_status = icp->msg[7];
	if (isp_dump_n == 2)
		isp_dump_regs(icp);
	if (f->fw_status) {
		memset(icp->cfg, 0, sizeof(icp->cfg));
		ret = -EIO;
		goto out;
	}
	if (f->out_fd < 0 &&
	    (copy_to_user(u64_to_user_ptr(f->out_ptr + f->out_y_offset), w8 + WK_OUT_Y, y_bytes) ||
	     copy_to_user(u64_to_user_ptr(f->out_ptr + f->out_uv_offset), w8 + WK_OUT_UV, uv_bytes)))
		ret = -EFAULT;
out:
	isp_dbuf_put(&ob);
	isp_dbuf_put(&ib);
	return ret;
}

static_assert(sizeof(struct t545_isp_frame) == 128 && offsetof(struct t545_isp_frame, gamma_ptr) == 120);

static int icp_boot(struct t545_icp *icp);

/*
 * CAMNOC QoS of the stock cam_cpas (cpastop_v170_110.h): priority LUTs, urgency, danger and safe LUTs of the camera
 * NoC ports. Nobody else programs them on mainline. They are lost whenever the titan top GDSC powers off, so the
 * frame path checks one of them (camnoc_axi and cpas_ahb are on while the BPS works). camnoc_qos=0 only logs them.
 */
static int camnoc_qos;
module_param(camnoc_qos, int, 0600);

static const struct { u32 off, mask, val; } camnoc_qos_regs[] = {
	{ 0x0030, 0, 0x22222222 }, { 0x0034, 0, 0x22222222 }, { 0x0038, 0x07, 0x02 },	/* CDM */
	{ 0x0430, 0, 0x66666543 }, { 0x0434, 0, 0x66666666 }, { 0x0438, 0x70, 0x30 },	/* IFE02 */
	{ 0x0440, 0, 0xffffff00 }, { 0x0448, 0, 0x00000001 },
	{ 0x0830, 0, 0x66666543 }, { 0x0834, 0, 0x66666666 }, { 0x0838, 0x70, 0x30 },	/* IFE13 */
	{ 0x0840, 0, 0xffffff00 }, { 0x0848, 0, 0x00000001 },
	{ 0x0c30, 0, 0x33333333 }, { 0x0c34, 0, 0x33333333 }, { 0x0c38, 0x07, 0x03 },	/* IPE/BPS/LRME read */
	{ 0x1030, 0, 0x33333333 }, { 0x1034, 0, 0x33333333 }, { 0x1038, 0x70, 0x30 },	/* IPE/BPS/LRME write */
	{ 0x1430, 0, 0x22222222 }, { 0x1434, 0, 0x22222222 }, { 0x1438, 0, 0x00000022 },	/* JPEG */
};

static void camnoc_qos_check(struct t545_icp *icp)
{
	/* reset values, read before the first write: camnoc_qos=0 puts them back (A/B tests without a power cycle) */
	static u32 dflt[ARRAY_SIZE(camnoc_qos_regs)];
	static bool have_dflt;
	char s[400];
	int i, n = 0;

	if (!have_dflt) {
		for (i = 0; i < ARRAY_SIZE(camnoc_qos_regs); i++) {
			dflt[i] = readl(icp->camnoc + camnoc_qos_regs[i].off);
			n += scnprintf(s + n, sizeof(s) - n, " %x=%08x", camnoc_qos_regs[i].off, dflt[i]);
		}
		dev_info(icp->dev, "CAMNOC: titan %08x cpas %08x, QoS%s\n", readl(icp->cpas_top),
			 readl(icp->cpas_top + 4), s);
		have_dflt = true;
	}
	/* entry 3 = IFE02 PRIORITYLUT_LOW tells which set the hardware has (both lost at a power cycle) */
	if (readl(icp->camnoc + camnoc_qos_regs[3].off) == (camnoc_qos ? camnoc_qos_regs[3].val : dflt[3]))
		return;
	for (i = 0; i < ARRAY_SIZE(camnoc_qos_regs); i++) {
		void __iomem *r = icp->camnoc + camnoc_qos_regs[i].off;
		u32 m = camnoc_qos_regs[i].mask;

		if (!camnoc_qos)
			writel(dflt[i], r);
		else
			writel(m ? (readl(r) & ~m) | camnoc_qos_regs[i].val : camnoc_qos_regs[i].val, r);
	}
	dev_info(icp->dev, "CAMNOC: %s QoS programmed\n", camnoc_qos ? "stock" : "reset");
}

#define ISP_IDLE_MS	2000

struct isp_ctx {
	struct t545_icp *icp;
	struct t545_isp_lsc lsc;
};

static void icp_idle_work(struct work_struct *work)
{
	struct t545_icp *icp = container_of(work, struct t545_icp, idle_work.work);

	mutex_lock(&icp->lock);
	if (icp->pm_active) {
		if (icp->cpu_on)
			icp_shutdown(icp, true);
		icp->need_boot = true;
		pm_runtime_put_sync(icp->dev);
		icp->pm_active = false;
		dev_info(icp->dev, "ICP idle: A5 and clocks powered down\n");
	}
	mutex_unlock(&icp->lock);
}

static int isp_open(struct inode *inode, struct file *file)
{
	struct t545_icp *icp = container_of(file->private_data, struct t545_icp, misc);
	struct isp_ctx *ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);

	if (!ctx)
		return -ENOMEM;
	ctx->icp = icp;
	file->private_data = ctx;
	return 0;
}

static int isp_release(struct inode *inode, struct file *file)
{
	struct isp_ctx *ctx = file->private_data;
	struct t545_icp *icp = ctx->icp;

	mutex_lock(&icp->lock);
	if (icp->pm_active)
		mod_delayed_work(system_wq, &icp->idle_work, msecs_to_jiffies(ISP_IDLE_MS));
	mutex_unlock(&icp->lock);
	kfree(ctx);
	return 0;
}

static long isp_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct isp_ctx *ctx = file->private_data;
	struct t545_icp *icp = ctx->icp;
	struct t545_isp_frame f;
	long ret;

	if (cmd == T545_ISP_IOC_SET_LSC) {
		struct t545_isp_lsc *l = kmalloc(sizeof(*l), GFP_KERNEL);
		const u16 *g = l ? &l->gain[0][0][0] : NULL;
		int i;

		if (!l)
			return -ENOMEM;
		ret = copy_from_user(l, (void __user *)arg, sizeof(*l)) ? -EFAULT : 0;
		for (i = 0; !ret && i < sizeof(l->gain) / sizeof(*g); i++)
			if (g[i] > 0x1fff)
				ret = -EINVAL;
		if (!ret) {
			mutex_lock(&icp->lock);
			ctx->lsc = *l;
			mutex_unlock(&icp->lock);
		}
		kfree(l);
		return ret;
	}
	if (cmd != T545_ISP_IOC_PROCESS)
		return -ENOTTY;
	if (copy_from_user(&f, (void __user *)arg, sizeof(f)))
		return -EFAULT;
	f.fw_status = 0;
	f.hw_us = 0;
	f.caps = T545_ISP_CAP_GAMMA | T545_ISP_CAP_LSC;
	cancel_delayed_work_sync(&icp->idle_work);
	mutex_lock(&icp->lock);
	if (!icp->pm_active) {
		ret = pm_runtime_resume_and_get(icp->dev);
		if (ret) {
			mutex_unlock(&icp->lock);
			return ret;
		}
		icp->pm_active = true;
		icp->need_boot = true;
	}
	if (icp->need_boot) {
		ktime_t t0 = ktime_get();

		ret = icp_boot(icp);
		icp->need_boot = ret || !icp->bps_ok;
		dev_info(icp->dev, "A5 booted again: %ld, BPS handle %#x, %lld ms\n", ret, icp->bps,
			 ktime_ms_delta(ktime_get(), t0));
	}
	if (icp->bps_ok)
		camnoc_qos_check(icp);
	ret = icp->bps_ok ? isp_process(icp, &f, &ctx->lsc) : -ENODEV;
	mod_delayed_work(system_wq, &icp->idle_work, msecs_to_jiffies(ISP_IDLE_MS));
	mutex_unlock(&icp->lock);
	if (copy_to_user((void __user *)arg, &f, sizeof(f)) && !ret)
		ret = -EFAULT;
	return ret;
}

static const struct file_operations isp_fops = {
	.owner = THIS_MODULE,
	.open = isp_open,
	.release = isp_release,
	.unlocked_ioctl = isp_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.llseek = noop_llseek,
};

static int fwdbg = 0x18, bps_rate = 404000000;
module_param(bps_rate, int, 0444);
MODULE_PARM_DESC(bps_rate, "BPS core clock, Hz (0 = leave as is)");
module_param(fwdbg, int, 0444);
MODULE_PARM_DESC(fwdbg, "firmware debug levels (1 low, 2 medium, 4 high, 8 error, 0x10 fatal)");

static int icp_session(struct t545_icp *icp)
{
	u32 init[2] = { 8, HFI_CMD_SYS_INIT };
	/* hfi_set_debug_level(): debug_config LOW|MEDIUM|HIGH|ERROR|FATAL, debug_mode QUEUE */
	u32 dbg[6] = { 24, HFI_CMD_SYS_SET_PROPERTY, 1, HFI_PROP_SYS_DEBUG_CFG, 0x1f, 1 };
	u32 ping[4] = { 16, HFI_CMD_SYS_PING, 0xcafebabe, 0xdeadbeef };
	u32 handle[7] = { 28, HFI_CMD_IPEBPS_CREATE_HANDLE, 1 /* BPS */, 0x1234, 0, 0, 0 };
	int n, i;

	if (hfi_write(icp, init))
		return -EIO;
	n = hfi_wait(icp, HFI_MSG_SYS_INIT_DONE, 2000);
	if (n < 0)
		return n;
	/* hfi_msg_init_done: size, type, err_type, num_prop, prop data (api_ver, dev_ver, num_icp_hw, dev_hw_ver[]) */
	dev_info(icp->dev, "SYS_INIT_DONE err %#x num_prop %u, data:%*ph\n", icp->msg[2], icp->msg[3],
		 (int)min(n - 4, 12) * 4, &icp->msg[4]);
	dbg[4] = exp ? 0x1f : fwdbg;
	hfi_write(icp, dbg);
	hfi_write(icp, ping);
	n = hfi_wait(icp, HFI_MSG_SYS_PING_ACK, 1000);
	if (n > 0)
		dev_info(icp->dev, "PING_ACK user_data %#x %#x\n", icp->msg[2], icp->msg[3]);
	hfi_write(icp, handle);
	n = hfi_wait(icp, HFI_MSG_IPEBPS_CREATE_HANDLE_ACK, 1000);
	if (n > 0)
		dev_info(icp->dev, "BPS CREATE_HANDLE_ACK err %#x fw_handle %#x\n", icp->msg[2], icp->msg[3]);
	if (n > 0 && !icp->msg[2]) {
		icp->bps = icp->msg[3];
		icp->bps_ok = true;
	}
	if (n > 0 && exp) {
		icp_experiments(icp, icp->msg[3]);
		for (i = 0; i < 20; i++) {
			msleep(10);
			hfi_drain_debug(icp);
		}
	} else {
		hfi_drain_debug(icp);
	}
	if (!icp->bps_ok)
		return n < 0 ? n : -EIO;
	return 0;
}

/* power collapse prep (only when the A5 may still answer), stop the A5, clocks off */
static void icp_shutdown(struct t545_icp *icp, bool pc_prep)
{
	u32 pc[2] = { 8, HFI_CMD_SYS_PC_PREP };

	icp->bps_ok = false;
	memset(icp->cfg, 0, sizeof(icp->cfg));
	if (icp->cpu_on && pc_prep && !hfi_write(icp, pc))
		hfi_wait(icp, HFI_MSG_SYS_PC_PREP_DONE, 500);
	icp_stop_cpu(icp);
	icp_clks_off(icp);
}

/*
 * Clocks, firmware image, A5 out of reset, fresh HFI queues, SYS_INIT + BPS handle. Runs at probe and again on the first
 * ioctl after a system suspend (the camera power domains go down with the system, the A5 loses its state) or after the
 * firmware stopped answering.
 */
static void icp_set_clk_rates(struct t545_icp *icp)
{
	int i, ret;

	for (i = 0; i < icp->nclks; i++) {
		/* stock "svs" levels: ICP 400 MHz, BPS 404 MHz (left alone the BPS runs from the 19.2 MHz XO) */
		long rate = !strcmp(icp->clks[i].id, "icp_src") ? 400000000 : !strcmp(icp->clks[i].id, "bps") ? bps_rate : 0;

		if (rate) {
			ret = clk_set_rate(icp->clks[i].clk, rate);
			if (ret)
				dev_warn(icp->dev, "%s rate: %d\n", icp->clks[i].id, ret);
		}
	}
}

static int icp_boot(struct t545_icp *icp)
{
	int ret;

	if (icp->cpu_on)
		icp_shutdown(icp, false);
	icp_set_clk_rates(icp);
	icp_clks_on(icp);
	ret = icp_load_fw(icp);
	if (ret) {
		dev_err(icp->dev, "firmware: %d\n", ret);
		goto err;
	}
	memset(icp->shmem, 0, SHMEM_SIZE);
	/* cam_hfi_enable_cpu() */
	writel(CTRL_A5_EN, icp->sierra + A5_CONTROL);
	writel(0x10, icp->sierra + A5_NSEC_RESET);
	icp->cpu_on = true;
	ret = icp_hfi_init(icp);
	if (!ret)
		ret = icp_session(icp);
	hfi_drain_debug(icp);
	if (!ret)
		return 0;
err:
	icp_stop_cpu(icp);
	icp_clks_off(icp);
	return ret;
}

static int t545_icp_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct dev_pm_domain_list *pds;
	struct t545_icp *icp;
	struct device_node *np;
	struct resource res;
	int i, ret, irq;

	icp = devm_kzalloc(dev, sizeof(*icp), GFP_KERNEL);
	if (!icp)
		return -ENOMEM;
	icp->dev = dev;
	icp->irq = -1;
	init_waitqueue_head(&icp->wq);
	mutex_init(&icp->lock);
	INIT_DELAYED_WORK(&icp->idle_work, icp_idle_work);
	platform_set_drvdata(pdev, icp);
	icp->sierra = devm_platform_ioremap_resource_byname(pdev, "sierra");
	if (IS_ERR(icp->sierra))
		return PTR_ERR(icp->sierra);
	icp->bps_regs = devm_ioremap(dev, BPS_BASE, BPS_SPAN);
	icp->camnoc = devm_ioremap(dev, 0x0ac42000, 0x5000);
	icp->cpas_top = devm_ioremap(dev, 0x0ac40000, 0x1000);
	if (!icp->bps_regs || !icp->camnoc || !icp->cpas_top)
		return -ENOMEM;

	np = of_parse_phandle(dev->of_node, "memory-region", 0);
	if (!np)
		return -ENODEV;
	ret = of_address_to_resource(np, 0, &res);
	of_node_put(np);
	if (ret)
		return ret;
	icp->fw_phys = res.start;
	icp->fw_size = resource_size(&res);
	icp->fw_va = devm_memremap(dev, res.start, icp->fw_size, MEMREMAP_WC);
	if (IS_ERR(icp->fw_va))
		return PTR_ERR(icp->fw_va);

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;
	icp->domain = iommu_get_domain_for_dev(dev);
	if (!icp->domain)
		return dev_err_probe(dev, -ENODEV, "no iommu domain\n");
	/* the A5 boots from IOVA 0: map camera_mem there (cam_smmu_alloc_firmware does the same, with IOMMU_PRIV) */
	ret = iommu_map(icp->domain, 0, icp->fw_phys, icp->fw_size, IOMMU_READ | IOMMU_WRITE | IOMMU_PRIV, GFP_KERNEL);
	if (ret)
		return dev_err_probe(dev, ret, "iommu_map fw\n");
	ret = devm_add_action_or_reset(dev, icp_unmap_fw, icp);
	if (ret)
		return ret;
	icp->shmem = dmam_alloc_coherent(dev, SHMEM_SIZE, &icp->shmem_iova, GFP_KERNEL);
	if (!icp->shmem || !dmam_alloc_coherent(dev, HEAP_SIZE, &icp->heap_iova, GFP_KERNEL) ||
	    !dmam_alloc_coherent(dev, QDSS_SIZE, &icp->qdss_iova, GFP_KERNEL))
		return -ENOMEM;
	icp->work = dmam_alloc_coherent(dev, WORK_SIZE, &icp->work_iova, GFP_KERNEL);
	if (!icp->work)
		return -ENOMEM;
	if (icp->shmem_iova < SHM_WIN_BASE || icp->work_iova < SHM_WIN_BASE ||
	    icp->heap_iova < SHM_WIN_BASE || icp->qdss_iova < SHM_WIN_BASE)
		return dev_err_probe(dev, -ERANGE, "buffers below the FW shared window\n");

	ret = devm_pm_domain_attach_list(dev, &(struct dev_pm_domain_attach_data){ .pd_flags = PD_FLAG_DEV_LINK_ON },
					 &pds);
	if (ret < 0)
		return dev_err_probe(dev, ret, "power domains\n");
	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;
	ret = pm_runtime_resume_and_get(dev);
	if (ret)
		return ret;
	icp->pm_active = true;

	icp->nclks = devm_clk_bulk_get_all(dev, &icp->clks);
	if (icp->nclks < 0) {
		ret = icp->nclks;
		goto err_pm;
	}
	icp->clk_on = devm_kcalloc(dev, icp->nclks, sizeof(bool), GFP_KERNEL);
	if (!icp->clk_on) {
		ret = -ENOMEM;
		goto err_pm;
	}
	icp_set_clk_rates(icp);
	icp_clks_on(icp);
	for (i = 0; i < icp->nclks; i++)
		if (!strcmp(icp->clks[i].id, "icp") || !strcmp(icp->clks[i].id, "bps"))
			dev_info(dev, "%s clk %lu Hz\n", icp->clks[i].id, clk_get_rate(icp->clks[i].clk));

	dev_info(dev, "A5 HW version %#x, CONTROL %#x, STATUS %#x, shmem %pad heap %pad qdss %pad\n",
		 readl(icp->sierra + A5_HW_VERSION), readl(icp->sierra + A5_CONTROL), readl(icp->sierra + A5_STATUS),
		 &icp->shmem_iova, &icp->heap_iova, &icp->qdss_iova);

	irq = platform_get_irq(pdev, 0);
	if (irq > 0) {
		ret = request_irq(irq, icp_isr, 0, "t545-icp", icp);
		if (ret)
			dev_warn(dev, "irq %d: %d (polling only)\n", irq, ret);
		else
			icp->irq = irq;
	}

	ret = icp_boot(icp);
	if (ret)
		goto err_irq;
	icp->misc.minor = MISC_DYNAMIC_MINOR;
	/* Android's ueventd ignores .mode and names the node after the device: "cvp*" matches the stock vendor rule
	 * "/dev/cvp* 0660 system camera" (Qualcomm CVP, absent on mainline), which lets cameraserver in */
	icp->misc.name = "cvp-t545-isp";
	icp->misc.fops = &isp_fops;
	icp->misc.mode = 0666;
	icp->misc.parent = dev;
	ret = misc_register(&icp->misc);
	if (ret) {
		dev_err(dev, "misc device: %d\n", ret);
		goto err_irq;
	}
	icp->misc_on = true;
	dev_info(dev, "ISP ready: /dev/cvp-t545-isp, BPS handle %#x\n", icp->bps);
	/* power down A5, clocks, and camera GDSCs once idle after boot */
	schedule_delayed_work(&icp->idle_work, msecs_to_jiffies(ISP_IDLE_MS));
	return 0;

err_irq:
	icp_shutdown(icp, false);
	if (icp->irq > 0) {
		free_irq(icp->irq, icp);
		icp->irq = -1;
	}
err_pm:
	icp_clks_off(icp);
	if (icp->pm_active) {
		pm_runtime_put_sync(dev);
		icp->pm_active = false;
	}
	return ret;
}

static void t545_icp_remove(struct platform_device *pdev)
{
	struct t545_icp *icp = platform_get_drvdata(pdev);

	if (icp->misc_on)
		misc_deregister(&icp->misc);
	cancel_delayed_work_sync(&icp->idle_work);
	mutex_lock(&icp->lock);
	icp->need_boot = false;
	if (icp->cpu_on)
		icp_shutdown(icp, true);
	if (icp->irq > 0) {
		free_irq(icp->irq, icp);
		icp->irq = -1;
	}
	if (icp->pm_active) {
		pm_runtime_put_sync(&pdev->dev);
		icp->pm_active = false;
	}
	mutex_unlock(&icp->lock);
}

/*
 * System suspend: stop the A5, drop clocks and runtime PM so camera GDSCs power off cleanly.
 * Resume does nothing; the next ioctl re-acquires runtime PM and boots the A5 from the RAM-cached ELF.
 */
static int t545_icp_suspend(struct device *dev)
{
	struct t545_icp *icp = dev_get_drvdata(dev);

	cancel_delayed_work_sync(&icp->idle_work);
	mutex_lock(&icp->lock);
	if (icp->pm_active) {
		if (icp->cpu_on)
			icp_shutdown(icp, true);
		icp->need_boot = true;
		pm_runtime_put_sync(dev);
		icp->pm_active = false;
	}
	mutex_unlock(&icp->lock);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(t545_icp_pm, t545_icp_suspend, NULL);

static const struct of_device_id t545_icp_of_match[] = {
	{ .compatible = "t545,titan170-icp" },
	{ }
};

static struct platform_driver t545_icp_driver = {
	.probe = t545_icp_probe,
	.remove = t545_icp_remove,
	.driver = {
		.name = "t545-icp",
		.of_match_table = t545_icp_of_match,
		.pm = pm_sleep_ptr(&t545_icp_pm),
	},
};
module_platform_driver(t545_icp_driver);

MODULE_DESCRIPTION("SM-T545 Titan 170 ICP: firmware boot, HFI, BPS frame processing (/dev/t545-isp)");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
