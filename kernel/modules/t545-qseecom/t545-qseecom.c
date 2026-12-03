// SPDX-License-Identifier: GPL-2.0-only
/*
 * Out-of-tree QSEECOM + legacy /dev/ion carveout driver for Samsung SM-T545 (SDM670)
 * on mainline Linux 6.19.10.
 *
 * Uses the existing 20 MiB no-map reserved-memory carveout qseecom@9e400000
 * mapped Write-Combined (Normal Non-Cacheable) and invokes Qualcomm QSEE OS /
 * TA SMC64 calls directly via exported __arm_smccc_smc().
 */

#define pr_fmt(fmt) "t545-qseecom: " fmt

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/list.h>
#include <linux/kref.h>
#include <linux/mm.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/genalloc.h>
#include <linux/anon_inodes.h>
#include <linux/file.h>
#include <linux/delay.h>
#include <linux/arm-smccc.h>
#include <asm/barrier.h>

static bool force_no_whitelist;
module_param(force_no_whitelist, bool, 0644);
MODULE_PARM_DESC(force_no_whitelist, "Use legacy 5-arg SEND_DATA instead of whitelist variant");

/* ==================== UAPI: Legacy Android 4.9 ION ==================== */

typedef int ion_user_handle_t;

struct ion_allocation_data {
	size_t len;
	size_t align;
	unsigned int heap_id_mask;
	unsigned int flags;
	ion_user_handle_t handle;
};

struct ion_fd_data {
	ion_user_handle_t handle;
	int fd;
};

struct ion_handle_data {
	ion_user_handle_t handle;
};

struct ion_custom_data {
	unsigned int cmd;
	unsigned long arg;
};

#define ION_IOC_MAGIC		'I'
#define ION_IOC_ALLOC		_IOWR(ION_IOC_MAGIC, 0, struct ion_allocation_data)
#define ION_IOC_FREE		_IOWR(ION_IOC_MAGIC, 1, struct ion_handle_data)
#define ION_IOC_MAP		_IOWR(ION_IOC_MAGIC, 2, struct ion_fd_data)
#define ION_IOC_SHARE		_IOWR(ION_IOC_MAGIC, 4, struct ion_fd_data)
#define ION_IOC_IMPORT		_IOWR(ION_IOC_MAGIC, 5, struct ion_fd_data)
#define ION_IOC_CUSTOM		_IOWR(ION_IOC_MAGIC, 6, struct ion_custom_data)
#define ION_IOC_SYNC		_IOWR(ION_IOC_MAGIC, 7, struct ion_fd_data)

/* ==================== UAPI: Qualcomm QSEECOM ==================== */

#define MAX_ION_FD		4
#define MAX_APP_NAME_SIZE	64
#define QSEOS_VERSION_14	0x14

struct qseecom_register_listener_req {
	uint32_t listener_id;
	int32_t ifd_data_fd;
	void *virt_sb_base;
	uint32_t sb_size;
};

struct qseecom_send_cmd_req {
	void *cmd_req_buf;
	unsigned int cmd_req_len;
	void *resp_buf;
	unsigned int resp_len;
};

struct qseecom_ion_fd_info {
	int32_t fd;
	uint32_t cmd_buf_offset;
};

struct qseecom_send_modfd_cmd_req {
	void *cmd_req_buf;
	unsigned int cmd_req_len;
	void *resp_buf;
	unsigned int resp_len;
	struct qseecom_ion_fd_info ifd_data[MAX_ION_FD];
};

struct qseecom_load_img_req {
	uint32_t mdt_len;
	uint32_t img_len;
	int32_t ifd_data_fd;
	char img_name[MAX_APP_NAME_SIZE];
	uint32_t app_arch;
	uint32_t app_id;
};

struct qseecom_set_sb_mem_param_req {
	int32_t ifd_data_fd;
	void *virt_sb_base;
	uint32_t sb_len;
};

struct qseecom_qseos_version_req {
	unsigned int qseos_version;
};

struct qseecom_qseos_app_load_query {
	char app_name[MAX_APP_NAME_SIZE];
	uint32_t app_id;
	uint32_t app_arch;
};

#define QSEECOM_IOC_MAGIC	0x97
#define QSEECOM_IOCTL_REGISTER_LISTENER_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 1, struct qseecom_register_listener_req)
#define QSEECOM_IOCTL_UNREGISTER_LISTENER_REQ \
	_IO(QSEECOM_IOC_MAGIC, 2)
#define QSEECOM_IOCTL_SEND_CMD_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 3, struct qseecom_send_cmd_req)
#define QSEECOM_IOCTL_SEND_MODFD_CMD_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 4, struct qseecom_send_modfd_cmd_req)
#define QSEECOM_IOCTL_RECEIVE_REQ \
	_IO(QSEECOM_IOC_MAGIC, 5)
#define QSEECOM_IOCTL_SEND_RESP_REQ \
	_IO(QSEECOM_IOC_MAGIC, 6)
#define QSEECOM_IOCTL_LOAD_APP_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 7, struct qseecom_load_img_req)
#define QSEECOM_IOCTL_SET_MEM_PARAM_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 8, struct qseecom_set_sb_mem_param_req)
#define QSEECOM_IOCTL_UNLOAD_APP_REQ \
	_IO(QSEECOM_IOC_MAGIC, 9)
#define QSEECOM_IOCTL_GET_QSEOS_VERSION_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 10, struct qseecom_qseos_version_req)
#define QSEECOM_IOCTL_PERF_ENABLE_REQ \
	_IO(QSEECOM_IOC_MAGIC, 11)
#define QSEECOM_IOCTL_PERF_DISABLE_REQ \
	_IO(QSEECOM_IOC_MAGIC, 12)
#define QSEECOM_IOCTL_APP_LOADED_QUERY_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 15, struct qseecom_qseos_app_load_query)
#define QSEECOM_IOCTL_SET_BUS_SCALING_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 23, int)
#define QSEECOM_IOCTL_SEND_MODFD_CMD_64_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 35, struct qseecom_send_modfd_cmd_req)

/* ==================== QSEE SMC Constants ==================== */

#define QCOM_SCM_INTERRUPTED		1
#define QCOM_SCM_V2_EBUSY		-12
#define QCOM_SCM_EBUSY_WAIT_MS		30
#define QCOM_SCM_EBUSY_MAX_RETRY	20

#define TZ_OWNER_SIP			2
#define TZ_OWNER_TZ_APPS		48
#define TZ_OWNER_QSEE_OS		50

#define TZ_SVC_APP_ID_PLACEHOLDER	0
#define TZ_SVC_APP_MGR			1
#define TZ_SVC_LISTENER			2
#define TZ_SVC_INFO			6

#define TZ_VAL				0x0
#define TZ_RO				0x1
#define TZ_RW				0x2

#define SCM_ARGINFO(n, t0, t1, t2, t3, t4, t5, t6) \
	(((n) & 0xf) | ((t0) << 4) | ((t1) << 6) | ((t2) << 8) | \
	 ((t3) << 10) | ((t4) << 12) | ((t5) << 14) | ((t6) << 16))

#define QSEOS_RESULT_SUCCESS			0
#define QSEOS_RESULT_INCOMPLETE			1
#define QSEOS_RESULT_BLOCKED_ON_LISTENER	2
#define QSEOS_RESULT_FAILURE			0xFFFFFFFFU

#define QSEOS_APP_ID				0xEE01
#define QSEOS_LISTENER_ID			0xEE02

#define FEATURE_ID_QSEE				10
#define FEATURE_ID_WHITELIST			15
#define MAKE_WHITELIST_VERSION(maj, min, pat) \
	((((maj) & 0x3FF) << 22) | (((min) & 0x3FF) << 12) | ((pat) & 0xFFF))

struct sglist_info {
	uint32_t indexAndFlags;
	uint32_t sizeOrCount;
};
#define SGLISTINFO_TABLE_SIZE	(sizeof(struct sglist_info) * MAX_ION_FD)

/* ==================== Driver State ==================== */

#define SCRATCH_SIZE		0x10000	/* 64 KiB reserved at start of carveout */
#define SCRATCH_EXT_OFF		0x0000
#define SCRATCH_NAME_OFF	0x0100
#define SCRATCH_SGL_OFF		0x0200

struct qsee_scm_resp {
	u64 result;
	u64 resp_type;
	u64 data;
	u32 irq_retries;
};

struct t545_ion_buf {
	struct kref ref;
	void *virt;
	phys_addr_t phys;
	size_t size;
};

struct t545_ion_handle {
	struct list_head list;
	ion_user_handle_t id;
	struct t545_ion_buf *buf;
};

struct t545_ion_client {
	struct mutex lock;
	struct list_head handles;
	int next_id;
};

struct qsee_app_entry {
	struct list_head list;
	u32 app_id;
	u32 app_arch;
	u32 ref_cnt;
	char app_name[MAX_APP_NAME_SIZE];
};

struct qsee_listener_entry {
	struct list_head list;
	u32 id;
	struct t545_ion_buf *sb_buf;
	u32 sb_len;
	wait_queue_head_t rcv_req_wq;
	int rcv_req_flag;
	wait_queue_head_t send_resp_wq;
	int send_resp_flag;
	int aborted;
};

enum qsee_handle_type {
	HANDLE_GENERIC = 0,
	HANDLE_CLIENT_APP,
	HANDLE_LISTENER,
};

struct qsee_file_handle {
	enum qsee_handle_type type;
	struct t545_ion_buf *sb_buf;
	void __user *virt_sb_base;
	u32 sb_len;
	u32 app_id;
	u32 app_arch;
	char app_name[MAX_APP_NAME_SIZE];
	struct qsee_listener_entry *listener;
};

struct t545_qseecom_state {
	phys_addr_t rmem_phys;
	size_t rmem_size;
	void *rmem_virt;
	struct gen_pool *pool;

	u32 qsee_version;
	u32 whitelist_version;
	bool whitelist_support;
	bool smcinvoke_listener;

	struct mutex scm_lock;
	struct mutex app_lock;
	struct list_head app_list;

	struct mutex listener_lock;
	struct list_head listener_list;
};

static struct t545_qseecom_state qstate;

/* ==================== Direct SMCCC64 Transport ==================== */

static noinline u64 qsee_smc_raw(u64 x0, u64 x1, u64 x2, u64 x3, u64 x4, u64 x5,
				 u64 *ret1, u64 *ret2, u64 *ret3, u32 *irq_retries_out)
{
	register u64 r0 asm("x0") = x0;
	register u64 r1 asm("x1") = x1;
	register u64 r2 asm("x2") = x2;
	register u64 r3 asm("x3") = x3;
	register u64 r4 asm("x4") = x4;
	register u64 r5 asm("x5") = x5;
	register u64 r6 asm("x6") = 0;
	u32 irq_retries = 0;

	/*
	 * Exact match to stock SM-T545 4.9 __scm_call_armv8_64(): preserve
	 * x0..x6 across QCOM_SCM_INTERRUPTED (1) retries so TZ session state
	 * in x6 and any returned registers are never clobbered.
	 */
	do {
		asm volatile(
			"smc\t#0\n"
			: "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3),
			  "+r"(r4), "+r"(r5), "+r"(r6)
			:
			: "x7", "x8", "x9", "x10", "x11", "x12", "x13",
			  "x14", "x15", "x16", "x17", "memory");
		if (r0 == QCOM_SCM_INTERRUPTED)
			irq_retries++;
	} while (r0 == QCOM_SCM_INTERRUPTED);

	if (ret1)
		*ret1 = r1;
	if (ret2)
		*ret2 = r2;
	if (ret3)
		*ret3 = r3;
	if (irq_retries_out)
		*irq_retries_out = irq_retries;

	return r0;
}

static int qsee_smc_call(u8 owner, u8 svc, u8 cmd, u32 arginfo,
			 const u64 *args, int nargs,
			 struct qsee_scm_resp *out)
{
	u64 smc_a0;
	u64 in_x2 = 0, in_x3 = 0, in_x4 = 0, in_x5 = 0;
	u64 ret_a0 = 0, ret_a1 = 0, ret_a2 = 0, ret_a3 = 0;
	u32 irq_retries = 0, iter_retries = 0;
	int retry = 0;
	int i;

	smc_a0 = ARM_SMCCC_CALL_VAL(ARM_SMCCC_STD_CALL, ARM_SMCCC_SMC_64,
				    owner, ((u32)svc << 8) | cmd);

	if (nargs > 0)
		in_x2 = args[0];
	if (nargs > 1)
		in_x3 = args[1];
	if (nargs > 2)
		in_x4 = args[2];
	if (nargs == 4)
		in_x5 = args[3];
	else if (nargs > 4)
		in_x5 = (u64)(qstate.rmem_phys + SCRATCH_EXT_OFF);

	mutex_lock(&qstate.scm_lock);

	do {
		/*
		 * Re-populate extended args inside the EBUSY retry loop while
		 * holding scm_lock so a concurrent SMC cannot clobber SCRATCH_EXT_OFF.
		 */
		if (nargs > 4) {
			__le64 *ext = (__le64 *)((u8 *)qstate.rmem_virt + SCRATCH_EXT_OFF);
			for (i = 0; i < nargs - 3 && i < 7; i++)
				ext[i] = cpu_to_le64(args[i + 3]);
		}

		dsb(sy);

		iter_retries = 0;
		ret_a0 = qsee_smc_raw(smc_a0, arginfo, in_x2, in_x3, in_x4, in_x5,
				      &ret_a1, &ret_a2, &ret_a3, &iter_retries);
		irq_retries += iter_retries;

		if ((long)ret_a0 == QCOM_SCM_V2_EBUSY) {
			if (retry++ >= QCOM_SCM_EBUSY_MAX_RETRY)
				break;
			mutex_unlock(&qstate.scm_lock);
			msleep(QCOM_SCM_EBUSY_WAIT_MS);
			mutex_lock(&qstate.scm_lock);
		}
	} while ((long)ret_a0 == QCOM_SCM_V2_EBUSY);

	dsb(sy);

	mutex_unlock(&qstate.scm_lock);

	if (out) {
		out->result = ret_a1;
		out->resp_type = ret_a2;
		out->data = ret_a3;
		out->irq_retries = irq_retries;
	}

	if ((long)ret_a0 != 0) {
		pr_err("SMC failed: owner=%u svc=%u cmd=%u a0=%ld a1=0x%llx a2=0x%llx a3=0x%llx irq_retries=%u\n",
		       owner, svc, cmd, (long)ret_a0, ret_a1, ret_a2, ret_a3, irq_retries);
		return -EIO;
	}
	return 0;
}

static int qsee_get_feature_version(u32 feature, u32 *ver)
{
	u64 args[1] = { feature };
	struct qsee_scm_resp resp = {};
	int ret;

	ret = qsee_smc_call(TZ_OWNER_SIP, TZ_SVC_INFO, 0x03,
			    SCM_ARGINFO(1, TZ_VAL, 0, 0, 0, 0, 0, 0),
			    args, 1, &resp);
	if (ret)
		return ret;
	*ver = (u32)resp.result;
	return 0;
}

/* ==================== ION Carveout Allocator ==================== */

static void t545_ion_buf_release(struct kref *kref)
{
	struct t545_ion_buf *buf = container_of(kref, struct t545_ion_buf, ref);

	if (buf->virt)
		gen_pool_free(qstate.pool, (unsigned long)buf->virt, buf->size);
	kfree(buf);
}

static struct t545_ion_buf *t545_ion_buf_alloc(size_t req_len)
{
	struct t545_ion_buf *buf;
	size_t size = PAGE_ALIGN(req_len ? req_len : PAGE_SIZE);
	unsigned long vaddr;

	buf = kzalloc(sizeof(*buf), GFP_KERNEL);
	if (!buf)
		return NULL;

	vaddr = gen_pool_alloc(qstate.pool, size);
	if (!vaddr) {
		pr_err("ION pool OOM for %zu bytes (avail %zu)\n",
		       size, gen_pool_avail(qstate.pool));
		kfree(buf);
		return NULL;
	}

	kref_init(&buf->ref);
	buf->virt = (void *)vaddr;
	buf->phys = gen_pool_virt_to_phys(qstate.pool, vaddr);
	buf->size = size;
	memset(buf->virt, 0, size);
	dsb(sy);
	return buf;
}

static int t545_ion_buf_mmap(struct file *filp, struct vm_area_struct *vma)
{
	struct t545_ion_buf *buf = filp->private_data;
	unsigned long size = vma->vm_end - vma->vm_start;
	unsigned long off = vma->vm_pgoff << PAGE_SHIFT;

	if (!buf || off >= buf->size || size > buf->size - off)
		return -EINVAL;

	vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
	return remap_pfn_range(vma, vma->vm_start,
			       (buf->phys + off) >> PAGE_SHIFT,
			       size, vma->vm_page_prot);
}

static int t545_ion_buf_frelease(struct inode *inode, struct file *filp)
{
	struct t545_ion_buf *buf = filp->private_data;

	if (buf)
		kref_put(&buf->ref, t545_ion_buf_release);
	return 0;
}

static const struct file_operations t545_ion_buf_fops = {
	.owner = THIS_MODULE,
	.mmap = t545_ion_buf_mmap,
	.release = t545_ion_buf_frelease,
};

static struct t545_ion_buf *t545_ion_buf_from_fd(int fd)
{
	struct file *f;
	struct t545_ion_buf *buf;

	if (fd < 0)
		return NULL;
	f = fget(fd);
	if (!f)
		return NULL;
	if (f->f_op != &t545_ion_buf_fops) {
		fput(f);
		return NULL;
	}
	buf = f->private_data;
	if (buf)
		kref_get(&buf->ref);
	fput(f);
	return buf;
}

static int t545_ion_open(struct inode *inode, struct file *filp)
{
	struct t545_ion_client *clnt;

	clnt = kzalloc(sizeof(*clnt), GFP_KERNEL);
	if (!clnt)
		return -ENOMEM;
	mutex_init(&clnt->lock);
	INIT_LIST_HEAD(&clnt->handles);
	clnt->next_id = 1;
	filp->private_data = clnt;
	return 0;
}

static int t545_ion_release(struct inode *inode, struct file *filp)
{
	struct t545_ion_client *clnt = filp->private_data;
	struct t545_ion_handle *h, *tmp;

	if (!clnt)
		return 0;
	mutex_lock(&clnt->lock);
	list_for_each_entry_safe(h, tmp, &clnt->handles, list) {
		list_del(&h->list);
		kref_put(&h->buf->ref, t545_ion_buf_release);
		kfree(h);
	}
	mutex_unlock(&clnt->lock);
	kfree(clnt);
	return 0;
}

static long t545_ion_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct t545_ion_client *clnt = filp->private_data;
	void __user *argp = (void __user *)arg;

	switch (cmd) {
	case ION_IOC_ALLOC: {
		struct ion_allocation_data data;
		struct t545_ion_buf *buf;
		struct t545_ion_handle *h;

		if (copy_from_user(&data, argp, sizeof(data)))
			return -EFAULT;
		buf = t545_ion_buf_alloc(data.len);
		if (!buf)
			return -ENOMEM;
		h = kzalloc(sizeof(*h), GFP_KERNEL);
		if (!h) {
			kref_put(&buf->ref, t545_ion_buf_release);
			return -ENOMEM;
		}
		mutex_lock(&clnt->lock);
		h->id = clnt->next_id++;
		if (clnt->next_id <= 0)
			clnt->next_id = 1;
		h->buf = buf;
		list_add_tail(&h->list, &clnt->handles);
		mutex_unlock(&clnt->lock);
		data.handle = h->id;
		if (copy_to_user(argp, &data, sizeof(data)))
			return -EFAULT;
		return 0;
	}
	case ION_IOC_FREE: {
		struct ion_handle_data data;
		struct t545_ion_handle *h, *tmp;
		bool found = false;

		if (copy_from_user(&data, argp, sizeof(data)))
			return -EFAULT;
		mutex_lock(&clnt->lock);
		list_for_each_entry_safe(h, tmp, &clnt->handles, list) {
			if (h->id == data.handle) {
				list_del(&h->list);
				kref_put(&h->buf->ref, t545_ion_buf_release);
				kfree(h);
				found = true;
				break;
			}
		}
		mutex_unlock(&clnt->lock);
		return found ? 0 : -EINVAL;
	}
	case ION_IOC_MAP:
	case ION_IOC_SHARE: {
		struct ion_fd_data data;
		struct t545_ion_handle *h;
		struct t545_ion_buf *buf = NULL;
		int fd;

		if (copy_from_user(&data, argp, sizeof(data)))
			return -EFAULT;
		mutex_lock(&clnt->lock);
		list_for_each_entry(h, &clnt->handles, list) {
			if (h->id == data.handle) {
				buf = h->buf;
				kref_get(&buf->ref);
				break;
			}
		}
		mutex_unlock(&clnt->lock);
		if (!buf)
			return -EINVAL;
		fd = anon_inode_getfd("t545-ion-buf", &t545_ion_buf_fops,
				      buf, O_RDWR | O_CLOEXEC);
		if (fd < 0) {
			kref_put(&buf->ref, t545_ion_buf_release);
			return fd;
		}
		data.fd = fd;
		if (copy_to_user(argp, &data, sizeof(data)))
			return -EFAULT;
		return 0;
	}
	case ION_IOC_IMPORT: {
		struct ion_fd_data data;
		struct t545_ion_buf *buf;
		struct t545_ion_handle *h;

		if (copy_from_user(&data, argp, sizeof(data)))
			return -EFAULT;
		buf = t545_ion_buf_from_fd(data.fd);
		if (!buf)
			return -EINVAL;
		h = kzalloc(sizeof(*h), GFP_KERNEL);
		if (!h) {
			kref_put(&buf->ref, t545_ion_buf_release);
			return -ENOMEM;
		}
		mutex_lock(&clnt->lock);
		h->id = clnt->next_id++;
		h->buf = buf;
		list_add_tail(&h->list, &clnt->handles);
		mutex_unlock(&clnt->lock);
		data.handle = h->id;
		if (copy_to_user(argp, &data, sizeof(data)))
			return -EFAULT;
		return 0;
	}
	case ION_IOC_SYNC:
	case ION_IOC_CUSTOM:
		dsb(sy);
		return 0;
	default:
		pr_warn("ION unsupported ioctl 0x%x\n", cmd);
		return -ENOTTY;
	}
}

static const struct file_operations t545_ion_fops = {
	.owner = THIS_MODULE,
	.open = t545_ion_open,
	.release = t545_ion_release,
	.unlocked_ioctl = t545_ion_ioctl,
};

static struct miscdevice t545_ion_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "qio",
	.fops = &t545_ion_fops,
	.mode = 0660,
};

/* ==================== QSEECOM Core Logic ==================== */

static struct qsee_listener_entry *find_listener_locked(u32 id)
{
	struct qsee_listener_entry *l;

	list_for_each_entry(l, &qstate.listener_list, list) {
		if (l->id == id)
			return l;
	}
	return NULL;
}

static int qsee_handle_listener_loop(struct qsee_scm_resp *resp, u32 app_id)
{
	int ret;

	while (resp->result == QSEOS_RESULT_INCOMPLETE ||
	       resp->result == QSEOS_RESULT_BLOCKED_ON_LISTENER) {
		bool was_blocked = (resp->result == QSEOS_RESULT_BLOCKED_ON_LISTENER);
		u32 lstnr_id = (u32)resp->data;
		struct qsee_listener_entry *l;
		u32 status = 0;

		pr_info("TA (app_id=%u) listener loop: res=%llu type=0x%llx data=0x%llx irq_retries=%u\n",
			app_id, resp->result, resp->resp_type, resp->data, resp->irq_retries);

		if (!was_blocked && resp->resp_type != QSEOS_LISTENER_ID) {
			pr_err("TA (app_id=%u) non-listener INCOMPLETE: res=%llu type=0x%llx data=0x%llx irq_retries=%u\n",
			       app_id, resp->result, resp->resp_type, resp->data, resp->irq_retries);
			return -EIO;
		}

		mutex_lock(&qstate.listener_lock);
		l = find_listener_locked(lstnr_id);
		if (!l || l->aborted) {
			mutex_unlock(&qstate.listener_lock);
			pr_warn("listener %u not registered (type=0x%llx data=0x%llx)!\n",
				lstnr_id, resp->resp_type, resp->data);
			status = QSEOS_RESULT_FAILURE;
		} else {
			l->send_resp_flag = 0;
			l->rcv_req_flag = 1;
			wake_up_interruptible(&l->rcv_req_wq);
			mutex_unlock(&qstate.listener_lock);

			ret = wait_event_interruptible_timeout(
				l->send_resp_wq,
				l->send_resp_flag != 0 || l->aborted,
				msecs_to_jiffies(10000));
			if (ret <= 0 || l->aborted) {
				pr_err("listener %u timed out or aborted (ret=%d)\n",
				       lstnr_id, ret);
				status = QSEOS_RESULT_FAILURE;
			}
		}

		/*
		 * Match stock qseecom.c:2018-2022 & 2348-2351: when there is no
		 * SG-list table (including unregistered listeners where l == NULL),
		 * MUST send 2-arg QSEOS_LISTENER_DATA_RSP_COMMAND (cmd 0x03), not
		 * 4-arg whitelist cmd 0x05 which TZ rejects with EINVAL_ARG (-2).
		 */
		{
			u64 args[2] = { lstnr_id, status };
			ret = qsee_smc_call(TZ_OWNER_QSEE_OS, TZ_SVC_LISTENER, 0x03,
					    SCM_ARGINFO(2, TZ_VAL, TZ_VAL, 0, 0, 0, 0, 0),
					    args, 2, resp);
		}
		if (ret)
			return ret;

		if (was_blocked && resp->result == QSEOS_RESULT_SUCCESS && app_id) {
			u64 cargs[1] = { app_id };
			u8 ccmd = qstate.smcinvoke_listener ? 0x07 : 0x04;

			ret = qsee_smc_call(TZ_OWNER_QSEE_OS, TZ_SVC_LISTENER, ccmd,
					    SCM_ARGINFO(1, TZ_VAL, 0, 0, 0, 0, 0, 0),
					    cargs, 1, resp);
			if (ret)
				return ret;
		}
	}

	return 0;
}

static int qsee_lookup_app_tz(const char *name, u32 *app_id_out)
{
	char *nbuf = (char *)qstate.rmem_virt + SCRATCH_NAME_OFF;
	size_t nlen = strnlen(name, MAX_APP_NAME_SIZE - 1);
	u64 args[2];
	struct qsee_scm_resp resp = {};
	int ret;

	*app_id_out = 0;
	memset(nbuf, 0, MAX_APP_NAME_SIZE);
	memcpy(nbuf, name, nlen);
	args[0] = (u64)(qstate.rmem_phys + SCRATCH_NAME_OFF);
	args[1] = nlen;

	ret = qsee_smc_call(TZ_OWNER_QSEE_OS, TZ_SVC_APP_MGR, 0x03,
			    SCM_ARGINFO(2, TZ_RW, TZ_VAL, 0, 0, 0, 0, 0),
			    args, 2, &resp);
	if (ret)
		return ret;

	if (resp.result == QSEOS_RESULT_FAILURE)
		return 0;
	if (resp.result != QSEOS_RESULT_SUCCESS)
		return -EINVAL;
	if (resp.resp_type == QSEOS_APP_ID) {
		*app_id_out = (u32)resp.data;
		return 0;
	}
	return -ENODEV;
}

static struct qsee_app_entry *find_app_by_name_locked(const char *name)
{
	struct qsee_app_entry *e;

	list_for_each_entry(e, &qstate.app_list, list) {
		if (!strcmp(e->app_name, name))
			return e;
	}
	return NULL;
}

static struct qsee_app_entry *find_app_by_id_locked(u32 app_id)
{
	struct qsee_app_entry *e;

	list_for_each_entry(e, &qstate.app_list, list) {
		if (e->app_id == app_id)
			return e;
	}
	return NULL;
}

static int qsee_shutdown_app_tz(u32 app_id)
{
	u64 args[1] = { app_id };
	struct qsee_scm_resp resp = {};
	int ret;

	ret = qsee_smc_call(TZ_OWNER_QSEE_OS, TZ_SVC_APP_MGR, 0x02,
			    SCM_ARGINFO(1, TZ_VAL, 0, 0, 0, 0, 0, 0),
			    args, 1, &resp);
	if (ret)
		return ret;
	if (resp.result == QSEOS_RESULT_INCOMPLETE ||
	    resp.result == QSEOS_RESULT_BLOCKED_ON_LISTENER) {
		ret = qsee_handle_listener_loop(&resp, app_id);
		if (ret)
			return ret;
	}
	if (resp.result != QSEOS_RESULT_SUCCESS) {
		pr_err("unload app %u failed resp.result=0x%llx\n",
		       app_id, resp.result);
		return -EFAULT;
	}
	pr_info("unloaded TA app_id=%u\n", app_id);
	return 0;
}

static int qsee_unload_handle_locked(struct qsee_file_handle *h)
{
	struct qsee_app_entry *e;
	int ret = 0;

	if (!h->app_id)
		return 0;

	e = find_app_by_id_locked(h->app_id);
	if (!e) {
		h->app_id = 0;
		return 0;
	}

	if (e->ref_cnt > 1) {
		e->ref_cnt--;
		h->app_id = 0;
		return 0;
	}

	ret = qsee_shutdown_app_tz(e->app_id);
	list_del(&e->list);
	kfree(e);
	h->app_id = 0;
	return ret;
}

static int qsee_unregister_listener_locked(struct qsee_listener_entry *l)
{
	u64 args[1] = { l->id };
	struct qsee_scm_resp resp = {};
	int ret;

	l->aborted = 1;
	wake_up_all(&l->rcv_req_wq);
	wake_up_all(&l->send_resp_wq);

	ret = qsee_smc_call(TZ_OWNER_QSEE_OS, TZ_SVC_LISTENER, 0x02,
			    SCM_ARGINFO(1, TZ_VAL, 0, 0, 0, 0, 0, 0),
			    args, 1, &resp);
	list_del(&l->list);
	if (l->sb_buf)
		kref_put(&l->sb_buf->ref, t545_ion_buf_release);
	pr_info("unregistered listener %u (ret=%d res=0x%llx)\n",
		l->id, ret, resp.result);
	kfree(l);
	return ret;
}

/* ==================== QSEECOM File Ops ==================== */

static int t545_qseecom_open(struct inode *inode, struct file *filp)
{
	struct qsee_file_handle *h;

	h = kzalloc(sizeof(*h), GFP_KERNEL);
	if (!h)
		return -ENOMEM;
	h->type = HANDLE_GENERIC;
	filp->private_data = h;
	return 0;
}

static int t545_qseecom_release(struct inode *inode, struct file *filp)
{
	struct qsee_file_handle *h = filp->private_data;

	if (!h)
		return 0;

	if (h->type == HANDLE_CLIENT_APP && h->app_id) {
		mutex_lock(&qstate.app_lock);
		qsee_unload_handle_locked(h);
		mutex_unlock(&qstate.app_lock);
	} else if (h->type == HANDLE_LISTENER && h->listener) {
		mutex_lock(&qstate.listener_lock);
		qsee_unregister_listener_locked(h->listener);
		h->listener = NULL;
		mutex_unlock(&qstate.listener_lock);
	}

	if (h->sb_buf) {
		kref_put(&h->sb_buf->ref, t545_ion_buf_release);
		h->sb_buf = NULL;
	}
	kfree(h);
	return 0;
}

static long t545_qseecom_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct qsee_file_handle *h = filp->private_data;
	void __user *argp = (void __user *)arg;
	int ret = 0;

	if (!h)
		return -EINVAL;

	switch (cmd) {
	case QSEECOM_IOCTL_GET_QSEOS_VERSION_REQ: {
		struct qseecom_qseos_version_req req;

		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;
		req.qseos_version = QSEOS_VERSION_14;
		if (copy_to_user(argp, &req, sizeof(req)))
			return -EFAULT;
		return 0;
	}
	case QSEECOM_IOCTL_SET_MEM_PARAM_REQ: {
		struct qseecom_set_sb_mem_param_req req;
		struct t545_ion_buf *buf;

		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;
		if (req.ifd_data_fd < 0 || !req.virt_sb_base || !req.sb_len)
			return -EINVAL;
		buf = t545_ion_buf_from_fd(req.ifd_data_fd);
		if (!buf) {
			pr_err("SET_MEM_PARAM: invalid ion fd %d\n", req.ifd_data_fd);
			return -EINVAL;
		}
		if (buf->size < req.sb_len) {
			kref_put(&buf->ref, t545_ion_buf_release);
			return -EINVAL;
		}
		if (h->sb_buf)
			kref_put(&h->sb_buf->ref, t545_ion_buf_release);
		h->sb_buf = buf;
		h->virt_sb_base = req.virt_sb_base;
		h->sb_len = req.sb_len;
		return 0;
	}
	case QSEECOM_IOCTL_APP_LOADED_QUERY_REQ: {
		struct qseecom_qseos_app_load_query qreq;
		struct qsee_app_entry *e;
		u32 app_id = 0;

		if (copy_from_user(&qreq, argp, sizeof(qreq)))
			return -EFAULT;
		qreq.app_name[MAX_APP_NAME_SIZE - 1] = '\0';

		mutex_lock(&qstate.app_lock);
		e = find_app_by_name_locked(qreq.app_name);
		if (e) {
			app_id = e->app_id;
			e->ref_cnt++;
			h->app_arch = e->app_arch;
		} else {
			ret = qsee_lookup_app_tz(qreq.app_name, &app_id);
			if (ret) {
				mutex_unlock(&qstate.app_lock);
				return ret;
			}
			if (app_id) {
				e = kzalloc(sizeof(*e), GFP_KERNEL);
				if (!e) {
					mutex_unlock(&qstate.app_lock);
					return -ENOMEM;
				}
				e->app_id = app_id;
				e->ref_cnt = 1;
				strscpy(e->app_name, qreq.app_name, MAX_APP_NAME_SIZE);
				list_add_tail(&e->list, &qstate.app_list);
			}
		}
		if (app_id) {
			h->type = HANDLE_CLIENT_APP;
			h->app_id = app_id;
			strscpy(h->app_name, qreq.app_name, MAX_APP_NAME_SIZE);
			qreq.app_id = app_id;
			qreq.app_arch = h->app_arch;
			mutex_unlock(&qstate.app_lock);
			if (copy_to_user(argp, &qreq, sizeof(qreq)))
				return -EFAULT;
			return -EEXIST;
		}
		mutex_unlock(&qstate.app_lock);
		return 0;
	}
	case QSEECOM_IOCTL_LOAD_APP_REQ: {
		struct qseecom_load_img_req lreq;
		struct qsee_app_entry *e;
		u32 app_id = 0;

		if (copy_from_user(&lreq, argp, sizeof(lreq)))
			return -EFAULT;
		lreq.img_name[MAX_APP_NAME_SIZE - 1] = '\0';

		mutex_lock(&qstate.app_lock);
		e = find_app_by_name_locked(lreq.img_name);
		if (e) {
			app_id = e->app_id;
			e->ref_cnt++;
			pr_info("TA %s already loaded (app_id=%u, ref=%u)\n",
				lreq.img_name, app_id, e->ref_cnt);
		} else {
			ret = qsee_lookup_app_tz(lreq.img_name, &app_id);
			if (ret) {
				mutex_unlock(&qstate.app_lock);
				return ret;
			}
			if (app_id) {
				e = kzalloc(sizeof(*e), GFP_KERNEL);
				if (!e) {
					mutex_unlock(&qstate.app_lock);
					return -ENOMEM;
				}
				e->app_id = app_id;
				e->app_arch = lreq.app_arch;
				e->ref_cnt = 1;
				strscpy(e->app_name, lreq.img_name, MAX_APP_NAME_SIZE);
				list_add_tail(&e->list, &qstate.app_list);
				pr_info("TA %s already present in TZ (app_id=%u)\n",
					lreq.img_name, app_id);
			} else {
				struct t545_ion_buf *img_buf;
				struct qsee_scm_resp resp = {};
				u64 args[3];

				img_buf = t545_ion_buf_from_fd(lreq.ifd_data_fd);
				if (!img_buf) {
					mutex_unlock(&qstate.app_lock);
					pr_err("LOAD_APP %s: invalid ion fd %d\n",
					       lreq.img_name, lreq.ifd_data_fd);
					return -EINVAL;
				}
				if (lreq.mdt_len > img_buf->size ||
				    lreq.img_len > img_buf->size) {
					kref_put(&img_buf->ref, t545_ion_buf_release);
					mutex_unlock(&qstate.app_lock);
					return -EINVAL;
				}

				args[0] = lreq.mdt_len;
				args[1] = lreq.img_len;
				args[2] = (u64)img_buf->phys;

				pr_info("loading TA %s: mdt=%u img=%u phys=0x%llx arch=%u\n",
					lreq.img_name, lreq.mdt_len, lreq.img_len,
					(u64)img_buf->phys, lreq.app_arch);

				ret = qsee_smc_call(TZ_OWNER_QSEE_OS, TZ_SVC_APP_MGR, 0x01,
						    SCM_ARGINFO(3, TZ_VAL, TZ_VAL, TZ_VAL,
								0, 0, 0, 0),
						    args, 3, &resp);
				if (!ret && (resp.result == QSEOS_RESULT_INCOMPLETE ||
					     resp.result == QSEOS_RESULT_BLOCKED_ON_LISTENER)) {
					ret = qsee_handle_listener_loop(&resp, 0);
				}

				kref_put(&img_buf->ref, t545_ion_buf_release);

				if (ret || resp.result != QSEOS_RESULT_SUCCESS) {
					pr_err("LOAD_APP %s failed: ret=%d res=0x%llx type=0x%llx data=0x%llx\n",
					       lreq.img_name, ret, resp.result,
					       resp.resp_type, resp.data);
					mutex_unlock(&qstate.app_lock);
					return ret ? ret : -EFAULT;
				}

				app_id = (u32)resp.data;
				e = kzalloc(sizeof(*e), GFP_KERNEL);
				if (!e) {
					qsee_shutdown_app_tz(app_id);
					mutex_unlock(&qstate.app_lock);
					return -ENOMEM;
				}
				e->app_id = app_id;
				e->app_arch = lreq.app_arch;
				e->ref_cnt = 1;
				strscpy(e->app_name, lreq.img_name, MAX_APP_NAME_SIZE);
				list_add_tail(&e->list, &qstate.app_list);
				pr_info("TA %s loaded OK: app_id=%u\n",
					lreq.img_name, app_id);
			}
		}

		h->type = HANDLE_CLIENT_APP;
		h->app_id = app_id;
		h->app_arch = lreq.app_arch;
		strscpy(h->app_name, lreq.img_name, MAX_APP_NAME_SIZE);
		lreq.app_id = app_id;
		mutex_unlock(&qstate.app_lock);

		if (copy_to_user(argp, &lreq, sizeof(lreq)))
			return -EFAULT;
		return 0;
	}
	case QSEECOM_IOCTL_UNLOAD_APP_REQ: {
		if (h->type != HANDLE_CLIENT_APP || !h->app_id)
			return -EINVAL;
		mutex_lock(&qstate.app_lock);
		ret = qsee_unload_handle_locked(h);
		mutex_unlock(&qstate.app_lock);
		return ret;
	}
	case QSEECOM_IOCTL_SEND_CMD_REQ: {
		struct qseecom_send_cmd_req sreq;
		struct qsee_scm_resp resp = {};
		uintptr_t base, rva, pva;
		u64 req_phys, rsp_phys;

		if (h->type != HANDLE_CLIENT_APP || !h->app_id || !h->sb_buf)
			return -EINVAL;
		if (copy_from_user(&sreq, argp, sizeof(sreq)))
			return -EFAULT;

		base = (uintptr_t)h->virt_sb_base;
		rva = (uintptr_t)sreq.cmd_req_buf;
		pva = (uintptr_t)sreq.resp_buf;
		if (rva < base || pva < base ||
		    (rva - base) + sreq.cmd_req_len > h->sb_len ||
		    (pva - base) + sreq.resp_len > h->sb_len) {
			pr_err("SEND_CMD %s: out of bounds req=%u rsp=%u sb=%u\n",
			       h->app_name, sreq.cmd_req_len, sreq.resp_len, h->sb_len);
			return -EINVAL;
		}
		req_phys = (u64)h->sb_buf->phys + (rva - base);
		rsp_phys = (u64)h->sb_buf->phys + (pva - base);

		mutex_lock(&qstate.app_lock);
		if (qstate.whitelist_support && !force_no_whitelist) {
			u64 args[7] = {
				h->app_id,
				req_phys, sreq.cmd_req_len,
				rsp_phys, sreq.resp_len,
				(u64)(qstate.rmem_phys + SCRATCH_SGL_OFF),
				SGLISTINFO_TABLE_SIZE,
			};
			memset((u8 *)qstate.rmem_virt + SCRATCH_SGL_OFF, 0,
			       SGLISTINFO_TABLE_SIZE);
			ret = qsee_smc_call(TZ_OWNER_TZ_APPS, TZ_SVC_APP_ID_PLACEHOLDER, 0x06,
					    SCM_ARGINFO(7, TZ_VAL, TZ_RW, TZ_VAL, TZ_RW,
							TZ_VAL, TZ_RW, TZ_VAL),
					    args, 7, &resp);
		} else {
			u64 args[5] = {
				h->app_id,
				req_phys, sreq.cmd_req_len,
				rsp_phys, sreq.resp_len,
			};
			ret = qsee_smc_call(TZ_OWNER_TZ_APPS, TZ_SVC_APP_ID_PLACEHOLDER, 0x01,
					    SCM_ARGINFO(5, TZ_VAL, TZ_RW, TZ_VAL, TZ_RW,
							TZ_VAL, 0, 0),
					    args, 5, &resp);
		}

		if (!ret && (resp.result == QSEOS_RESULT_INCOMPLETE ||
			     resp.result == QSEOS_RESULT_BLOCKED_ON_LISTENER)) {
			ret = qsee_handle_listener_loop(&resp, h->app_id);
		}
		mutex_unlock(&qstate.app_lock);

		if (ret)
			return ret;
		if (resp.result != QSEOS_RESULT_SUCCESS) {
			pr_err("SEND_CMD %s (id=%u) failed: res=0x%llx type=0x%llx data=0x%llx irq_retries=%u\n",
			       h->app_name, h->app_id, resp.result, resp.resp_type, resp.data, resp.irq_retries);
			return -EINVAL;
		}
		return 0;
	}
	case QSEECOM_IOCTL_REGISTER_LISTENER_REQ: {
		struct qseecom_register_listener_req lreq;
		struct qsee_listener_entry *l;
		struct t545_ion_buf *buf;
		struct qsee_scm_resp resp = {};
		u64 args[3];

		if (h->type != HANDLE_GENERIC)
			return -EINVAL;
		if (copy_from_user(&lreq, argp, sizeof(lreq)))
			return -EFAULT;
		buf = t545_ion_buf_from_fd(lreq.ifd_data_fd);
		if (!buf || buf->size < lreq.sb_size) {
			if (buf)
				kref_put(&buf->ref, t545_ion_buf_release);
			return -EINVAL;
		}
		l = kzalloc(sizeof(*l), GFP_KERNEL);
		if (!l) {
			kref_put(&buf->ref, t545_ion_buf_release);
			return -ENOMEM;
		}
		l->id = lreq.listener_id;
		l->sb_buf = buf;
		l->sb_len = lreq.sb_size;
		init_waitqueue_head(&l->rcv_req_wq);
		init_waitqueue_head(&l->send_resp_wq);

		args[0] = l->id;
		args[1] = (u64)buf->phys;
		args[2] = l->sb_len;

		mutex_lock(&qstate.listener_lock);
		if (find_listener_locked(l->id)) {
			mutex_unlock(&qstate.listener_lock);
			kref_put(&buf->ref, t545_ion_buf_release);
			kfree(l);
			return -EBUSY;
		}

		ret = qsee_smc_call(TZ_OWNER_QSEE_OS, TZ_SVC_LISTENER, 0x06,
				    SCM_ARGINFO(3, TZ_VAL, TZ_RW, TZ_VAL, 0, 0, 0, 0),
				    args, 3, &resp);
		if (ret == -EIO) {
			qstate.smcinvoke_listener = false;
			ret = qsee_smc_call(TZ_OWNER_QSEE_OS, TZ_SVC_LISTENER, 0x01,
					    SCM_ARGINFO(3, TZ_VAL, TZ_RW, TZ_VAL, 0, 0, 0, 0),
					    args, 3, &resp);
		} else if (!ret) {
			qstate.smcinvoke_listener = true;
		}

		if (ret || resp.result != QSEOS_RESULT_SUCCESS) {
			mutex_unlock(&qstate.listener_lock);
			pr_err("REGISTER_LISTENER %u failed: ret=%d res=0x%llx\n",
			       l->id, ret, resp.result);
			kref_put(&buf->ref, t545_ion_buf_release);
			kfree(l);
			return -EINVAL;
		}

		list_add_tail(&l->list, &qstate.listener_list);
		h->type = HANDLE_LISTENER;
		h->listener = l;
		mutex_unlock(&qstate.listener_lock);
		pr_info("registered listener %u (sb=0x%x phys=0x%llx smcinvoke=%d)\n",
			l->id, l->sb_len, (u64)buf->phys, qstate.smcinvoke_listener);
		return 0;
	}
	case QSEECOM_IOCTL_UNREGISTER_LISTENER_REQ: {
		if (h->type != HANDLE_LISTENER || !h->listener)
			return -EINVAL;
		mutex_lock(&qstate.listener_lock);
		ret = qsee_unregister_listener_locked(h->listener);
		h->listener = NULL;
		h->type = HANDLE_GENERIC;
		mutex_unlock(&qstate.listener_lock);
		return ret;
	}
	case QSEECOM_IOCTL_RECEIVE_REQ: {
		struct qsee_listener_entry *l;

		if (h->type != HANDLE_LISTENER || !h->listener)
			return -EINVAL;
		l = h->listener;
		ret = wait_event_interruptible(l->rcv_req_wq,
					       l->rcv_req_flag != 0 || l->aborted);
		if (ret)
			return ret;
		if (l->aborted)
			return -ENODEV;
		l->rcv_req_flag = 0;
		return 0;
	}
	case QSEECOM_IOCTL_SEND_RESP_REQ: {
		struct qsee_listener_entry *l;

		if (h->type != HANDLE_LISTENER || !h->listener)
			return -EINVAL;
		l = h->listener;
		dsb(sy);
		l->send_resp_flag = 1;
		wake_up_interruptible(&l->send_resp_wq);
		return 0;
	}
	case QSEECOM_IOCTL_PERF_ENABLE_REQ:
	case QSEECOM_IOCTL_PERF_DISABLE_REQ:
	case QSEECOM_IOCTL_SET_BUS_SCALING_REQ:
		return 0;
	default:
		pr_warn("QSEECOM unsupported ioctl 0x%x\n", cmd);
		return -ENOTTY;
	}
}

static const struct file_operations t545_qseecom_fops = {
	.owner = THIS_MODULE,
	.open = t545_qseecom_open,
	.release = t545_qseecom_release,
	.unlocked_ioctl = t545_qseecom_ioctl,
};

static struct miscdevice t545_qseecom_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "qseecom",
	.fops = &t545_qseecom_fops,
	.mode = 0660,
};

/* ==================== Init / Exit ==================== */

static int __init t545_qseecom_init(void)
{
	struct device_node *np;
	struct reserved_mem *rmem = NULL;
	int ret;

	mutex_init(&qstate.scm_lock);
	mutex_init(&qstate.app_lock);
	mutex_init(&qstate.listener_lock);
	INIT_LIST_HEAD(&qstate.app_list);
	INIT_LIST_HEAD(&qstate.listener_list);

	np = of_find_node_by_path("/reserved-memory/qseecom@9e400000");
	if (np) {
		rmem = of_reserved_mem_lookup(np);
		of_node_put(np);
	}
	if (rmem && rmem->base && rmem->size >= 0x200000) {
		qstate.rmem_phys = rmem->base;
		qstate.rmem_size = rmem->size;
	} else {
		qstate.rmem_phys = 0x9e400000ULL;
		qstate.rmem_size = 0x1400000ULL;
	}

	qstate.rmem_virt = memremap(qstate.rmem_phys, qstate.rmem_size, MEMREMAP_WC);
	if (!qstate.rmem_virt) {
		pr_err("memremap(0x%llx, 0x%zx) failed\n",
		       (u64)qstate.rmem_phys, qstate.rmem_size);
		return -ENOMEM;
	}
	memset(qstate.rmem_virt, 0, SCRATCH_SIZE);

	qstate.pool = gen_pool_create(PAGE_SHIFT, -1);
	if (!qstate.pool) {
		ret = -ENOMEM;
		goto err_unmap;
	}
	ret = gen_pool_add_virt(qstate.pool,
				(unsigned long)((u8 *)qstate.rmem_virt + SCRATCH_SIZE),
				qstate.rmem_phys + SCRATCH_SIZE,
				qstate.rmem_size - SCRATCH_SIZE, -1);
	if (ret)
		goto err_pool;

	ret = qsee_get_feature_version(FEATURE_ID_QSEE, &qstate.qsee_version);
	if (ret) {
		pr_err("failed to query QSEE version: %d\n", ret);
		goto err_pool;
	}
	if (qsee_get_feature_version(FEATURE_ID_WHITELIST, &qstate.whitelist_version) == 0) {
		qstate.whitelist_support =
			(qstate.whitelist_version >= MAKE_WHITELIST_VERSION(1, 0, 0));
	}

	pr_info("QSEE version=0x%x whitelist_ver=0x%x whitelist=%d pool=0x%llx+0x%zx\n",
		qstate.qsee_version, qstate.whitelist_version,
		qstate.whitelist_support, (u64)qstate.rmem_phys, qstate.rmem_size);

	ret = misc_register(&t545_ion_misc);
	if (ret) {
		pr_err("misc_register(ion) failed: %d\n", ret);
		goto err_pool;
	}
	ret = misc_register(&t545_qseecom_misc);
	if (ret) {
		pr_err("misc_register(qseecom) failed: %d\n", ret);
		misc_deregister(&t545_ion_misc);
		goto err_pool;
	}

	pr_info("registered /dev/qseecom and /dev/qio\n");
	return 0;

err_pool:
	gen_pool_destroy(qstate.pool);
err_unmap:
	memunmap(qstate.rmem_virt);
	return ret;
}

static void __exit t545_qseecom_exit(void)
{
	struct qsee_app_entry *e, *etmp;
	struct qsee_listener_entry *l, *ltmp;

	misc_deregister(&t545_qseecom_misc);
	misc_deregister(&t545_ion_misc);

	mutex_lock(&qstate.app_lock);
	list_for_each_entry_safe(e, etmp, &qstate.app_list, list) {
		qsee_shutdown_app_tz(e->app_id);
		list_del(&e->list);
		kfree(e);
	}
	mutex_unlock(&qstate.app_lock);

	mutex_lock(&qstate.listener_lock);
	list_for_each_entry_safe(l, ltmp, &qstate.listener_list, list) {
		qsee_unregister_listener_locked(l);
	}
	mutex_unlock(&qstate.listener_lock);

	gen_pool_destroy(qstate.pool);
	memunmap(qstate.rmem_virt);
	pr_info("unloaded\n");
}

module_init(t545_qseecom_init);
module_exit(t545_qseecom_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("SM-T545 out-of-tree QSEECOM and legacy ION carveout driver");
