// SPDX-License-Identifier: GPL-2.0-only
/*
 * VDUSE: vDPA Device in Userspace
 *
 * Copyright (C) 2020-2021 Bytedance Inc. and/or its affiliates. All rights reserved.
 *
 * Author: Xie Yongji <xieyongji@bytedance.com>
 *
 */

#include "linux/virtio_net.h"
#include <linux/cleanup.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/eventfd.h>
#include <linux/slab.h>
#include <linux/wait.h>
#include <linux/dma-map-ops.h>
#include <linux/poll.h>
#include <linux/file.h>
#include <linux/uio.h>
#include <linux/vdpa.h>
#include <linux/nospec.h>
#include <linux/virtio.h>
#include <linux/vmalloc.h>
#include <linux/sched/mm.h>
#include <linux/maple_tree.h>
#include <linux/dma-buf.h>
#include <linux/dma-resv.h>
#include <linux/vfio_pci_core.h>
#include <linux/memfd.h>
#include <linux/mm.h>
#include <linux/shmem_fs.h>
#include <linux/hugetlb.h>
#include <linux/ratelimit.h>
#include <uapi/linux/vduse.h>
#include <uapi/linux/vdpa.h>
#include <uapi/linux/virtio_config.h>
#include <uapi/linux/virtio_ids.h>
#include <uapi/linux/virtio_blk.h>
#include <uapi/linux/virtio_ring.h>

#include "iova_domain.h"

#define DRV_AUTHOR   "Yongji Xie <xieyongji@bytedance.com>"
#define DRV_DESC     "vDPA Device in Userspace"
#define DRV_LICENSE  "GPL v2"

#define VDUSE_DEV_MAX (1U << MINORBITS)
#define VDUSE_DEV_MAX_GROUPS 0xffff
#define VDUSE_DEV_MAX_AS 0xffff
#define VDUSE_MAX_BOUNCE_SIZE (1024 * 1024 * 1024)
#define VDUSE_MIN_BOUNCE_SIZE (1024 * 1024)
#define VDUSE_BOUNCE_SIZE (64 * 1024 * 1024)
/* 128 MB reserved for virtqueue creation */
#define VDUSE_IOVA_SIZE (VDUSE_MAX_BOUNCE_SIZE + 128 * 1024 * 1024)
#define VDUSE_MSG_DEFAULT_TIMEOUT 30
#define VDUSE_EPHEMERAL_MSG_TIMEOUT 5
/*
 * The configuration interrupts that an ephemeral device may raise each
 * second, each of which a driver such as virtio_blk answers with a uevent.
 */
#define VDUSE_EPHEMERAL_CONFIG_IRQS 10
/* The feature bits that belong to the device type rather than the transport. */
#define VDUSE_DEVICE_FEATURES (GENMASK_ULL(23, 0) | GENMASK_ULL(63, 50))
/*
 * The host driver allocates each ring at its largest size, and the queues
 * of an input, a USB disk or its file system need few entries. A disk's
 * request without an indirect table takes at least three, and a file
 * system's request, without one, a descriptor for each of the 32 pages that
 * FUSE sends by default and a few for its headers.
 */
#define VDUSE_EPHEMERAL_MIN_VQ_SIZE 4
#define VDUSE_EPHEMERAL_FS_MIN_VQ_SIZE 64
#define VDUSE_EPHEMERAL_MAX_VQ_SIZE 256
#define VDUSE_MAX_SHM 8
#define VDUSE_MAX_SHM_SIZE (1ULL << 40)
#define VDUSE_MAX_SHM_FILES 16
#define VDUSE_MAX_SHM_RANGES (1U << 16)
#define VDUSE_MAX_SHM_RANGE_SIZE (1ULL << 32)
#define VDUSE_SHM_FAULT_TRIES 8

#define IRQ_UNBOUND -1

/*
 * VDUSE instance have not asked the vduse API version, so assume 0.
 *
 * Old devices may not ask for the device version and assume it is 0.  Keep
 * this value for these.  From the moment the VDUSE instance ask for the
 * version, convert to the latests supported one and continue regular flow
 */
#define VDUSE_API_VERSION_NOT_ASKED U64_MAX

struct vduse_virtqueue {
	u16 index;
	u16 num_max;
	u32 num;
	u64 desc_addr;
	u64 driver_addr;
	u64 device_addr;
	struct vdpa_vq_state state;
	bool ready;
	bool kicked;
	u32 group;
	spinlock_t kick_lock;
	spinlock_t irq_lock;
	struct eventfd_ctx *kickfd;
	struct vdpa_callback cb;
	struct work_struct inject;
	struct work_struct kick;
	int irq_effective_cpu;
	struct cpumask irq_affinity;
	struct kobject kobj;
};

struct vduse_dev;

struct vduse_vdpa {
	struct vdpa_device vdpa;
	struct vduse_dev *dev;
	/*
	 * Registered is set under vduse_lock once vdpa_dev_add() has put the
	 * device on the bus. Unregistered is set under vduse_lock by whichever
	 * of vdpa_dev_del() and the reaper of ephemeral devices takes it off,
	 * so that only one does.
	 */
	bool registered;
	bool unregistered;
};

struct vduse_umem {
	unsigned long iova;
	unsigned long npages;
	struct page **pages;
	struct mm_struct *mm;
};

struct vduse_as {
	struct vduse_iova_domain *domain;
	struct vduse_umem *umem;
	struct mutex mem_lock;
};

/*
 * A mapped range of region id. For a memory file, the folios behind its file
 * range stay pinned until it is unmapped, and pos holds the file position at
 * which each folio starts. For a VFIO dma-buf, mmio is set and the range
 * maps the MMIO from pfn.
 */
struct vduse_shm_entry {
	u64 offset;
	u64 size;
	u64 file_offset;
	u32 file;
	u8 id;
	bool mmio;
	unsigned long pfn;
	unsigned int nr_folios;
	struct folio **folios;
	loff_t *pos;
	struct list_head list;
};

/*
 * A registered VFIO dma-buf, which VDUSE imports with attach, and the
 * physical range of the BAR that it exports. VFIO revokes it through the
 * attachment while the device's memory is disabled, and the range is read
 * again when a map finds it revoked. The shm_lock mutex protects index,
 * published, revoked and the range.
 */
struct vduse_shm_dmabuf {
	struct vduse_dev *dev;
	struct dma_buf_attachment *attach;
	u32 index;
	bool published;
	bool revoked;
	phys_addr_t phys;
	u64 size;
};

/*
 * A backing file, with the entries that map its ranges keyed by the page
 * index in the file, and dmabuf for a VFIO dma-buf.
 */
struct vduse_shm_backing {
	struct file *file;
	struct vduse_shm_dmabuf *dmabuf;
	struct maple_tree ranges;
};

/* A shared memory region, whose mapped ranges are keyed by page index. */
struct vduse_shm {
	u8 id;
	u64 size;
	struct maple_tree entries;
};

struct vduse_vq_group {
	rwlock_t as_lock;
	struct vduse_as *as; /* Protected by as_lock */
	struct vduse_dev *dev;
};

struct vduse_dev {
	struct vduse_vdpa *vdev;
	struct device *dev;
	struct vduse_virtqueue **vqs;
	struct vduse_as *as;
	char *name;
	struct mutex lock;
	spinlock_t msg_lock;
	u64 msg_unique;
	u32 msg_timeout;
	wait_queue_head_t waitq;
	struct list_head send_list;
	struct list_head recv_list;
	struct vdpa_callback config_cb;
	struct work_struct inject;
	spinlock_t irq_lock;
	struct rw_semaphore rwsem;
	int minor;
	bool broken;
	bool connected;
	/*
	 * Flags holds VDUSE_DEV_F_*. An ephemeral device is dead once its
	 * file is released, under vduse_lock and dev->lock, and the reaper
	 * then removes it.
	 */
	u32 flags;
	bool dead;
	/*
	 * The control file that created the device, until it is released,
	 * and whether the device's file was ever opened, under vduse_lock.
	 * An ephemeral device that its creator never opened is dead once the
	 * creator's control file is released.
	 */
	struct vduse_control *creator;
	bool opened;
	/*
	 * The time that relayed configuration writes have waited since the
	 * last reset. For an ephemeral device, once it passes the message
	 * timeout, or one write times out, config_writes_failed is set and
	 * later writes are dropped without waiting, so that a device that
	 * answers each write just in time cannot hold up the driver's probe,
	 * and the vDPA bus with it, for many timeouts.
	 */
	unsigned long config_write_wait;
	bool config_writes_failed;
	/*
	 * For an ephemeral device, the time that synchronous messages have
	 * waited, under msg_lock, until the driver's DRIVER_OK is answered.
	 * A reset before then, such as the one that starts the probe, keeps
	 * the time. A device that answers each message just in time would
	 * otherwise hold up the driver's probe, and the vDPA bus with it, for
	 * many timeouts. Past one message timeout in all, the device is
	 * broken.
	 */
	unsigned long sync_wait;
	bool sync_settled;
	/* The ready uevent goes out once. */
	bool ready_announced;
	/* The device holds one of the nr_ephemeral slots, under vduse_lock. */
	bool counted;
	/* Bounds the configuration interrupts of an ephemeral device. */
	struct ratelimit_state config_irq_rs;
	u64 api_version;
	u64 device_features;
	u64 driver_features;
	u32 device_id;
	u32 vendor_id;
	u32 generation;
	u32 config_size;
	void *config;
	u8 status;
	u32 vq_num;
	u32 vq_align;
	u32 ngroups;
	u32 nas;
	struct vduse_vq_group *groups;
	unsigned int bounce_size;
	struct mutex domain_lock;
	/*
	 * The shared memory regions are declared before the device is
	 * attached. The shm_lock mutex protects their entries, the backing
	 * files and shm_revoked, which is set when the device's file is
	 * closed. The shm_map_lock mutex serializes mapping, unmapping,
	 * revoking and publishing files, and protects the files' range
	 * trees. The shm_cb_sem semaphore protects shm_cb, and msg_lock
	 * shm_faults_failed.
	 */
	struct vduse_shm shm[VDUSE_MAX_SHM];
	u32 shm_num;
	struct mutex shm_map_lock;
	struct mutex shm_lock;
	struct vduse_shm_backing shm_files[VDUSE_MAX_SHM_FILES];
	u32 shm_nr_files;
	bool shm_revoked;
	bool shm_faults_failed;
	struct rw_semaphore shm_cb_sem;
	struct vdpa_shm_callback shm_cb;
};

struct vduse_dev_msg {
	struct vduse_dev_request req;
	struct vduse_dev_response resp;
	struct list_head list;
	wait_queue_head_t waitq;
	bool completed;
	bool timed_out;
};

struct vduse_control {
	u64 api_version;
};

static DEFINE_MUTEX(vduse_lock);
static DEFINE_IDR(vduse_idr);

static dev_t vduse_major;
static struct cdev vduse_ctrl_cdev;
static struct cdev vduse_cdev;
static struct workqueue_struct *vduse_irq_wq;
static struct workqueue_struct *vduse_irq_bound_wq;

static bool inline_irq = true;
module_param(inline_irq, bool, 0644);
MODULE_PARM_DESC(inline_irq,
	"Run a virtqueue's callback in the injecting thread when the thread runs on one of the queue's affinity CPUs (default: true)");

static unsigned int max_ephemeral = 64;
module_param(max_ephemeral, uint, 0644);
MODULE_PARM_DESC(max_ephemeral,
	"The largest number of ephemeral devices that may exist at once (default: 64)");

/*
 * The live ephemeral devices, and the dead ones that are not destroyed yet,
 * which a process that keeps the host's driver of them open can delay, under
 * vduse_lock.
 */
static unsigned int nr_ephemeral;
static unsigned int nr_dead;

static void vduse_reap(struct work_struct *work);
static DECLARE_DELAYED_WORK(vduse_reap_work, vduse_reap);

static u32 allowed_device_id[] = {
	VIRTIO_ID_BLOCK,
	VIRTIO_ID_NET,
	VIRTIO_ID_FS,
	VIRTIO_ID_GPU,
	VIRTIO_ID_MAC80211_WLAN,
	VIRTIO_ID_INPUT,
};

static inline struct vduse_dev *vdpa_to_vduse(struct vdpa_device *vdpa)
{
	struct vduse_vdpa *vdev = container_of(vdpa, struct vduse_vdpa, vdpa);

	return vdev->dev;
}

static inline struct vduse_dev *dev_to_vduse(struct device *dev)
{
	struct vdpa_device *vdpa = dev_to_vdpa(dev);

	return vdpa_to_vduse(vdpa);
}

static struct vduse_dev_msg *vduse_find_msg(struct list_head *head,
					    uint32_t request_id)
{
	struct vduse_dev_msg *msg;

	list_for_each_entry(msg, head, list) {
		if (msg->req.request_id == request_id) {
			list_del(&msg->list);
			return msg;
		}
	}

	return NULL;
}

static struct vduse_dev_msg *vduse_dequeue_msg(struct list_head *head)
{
	struct vduse_dev_msg *msg = NULL;

	if (!list_empty(head)) {
		msg = list_first_entry(head, struct vduse_dev_msg, list);
		list_del(&msg->list);
	}

	return msg;
}

static void vduse_enqueue_msg(struct list_head *head,
			      struct vduse_dev_msg *msg)
{
	list_add_tail(&msg->list, head);
}

static void vduse_enqueue_msg_head(struct list_head *head,
				   struct vduse_dev_msg *msg)
{
	list_add(&msg->list, head);
}

static void vduse_dev_broken(struct vduse_dev *dev)
{
	struct vduse_dev_msg *msg, *tmp;

	if (unlikely(dev->broken))
		return;

	list_splice_init(&dev->recv_list, &dev->send_list);
	list_for_each_entry_safe(msg, tmp, &dev->send_list, list) {
		list_del(&msg->list);
		msg->completed = 1;
		msg->resp.result = VDUSE_REQ_RESULT_FAILED;
		wake_up(&msg->waitq);
	}
	dev->broken = true;
	wake_up(&dev->waitq);
}

/*
 * Mark an ephemeral device dead, so that it cannot be opened or attached
 * again and the reaper removes it. Its slot is free at once, since a
 * process that keeps the host's driver of it open can delay the removal
 * indefinitely. Called with vduse_lock and dev->lock held.
 */
static void vduse_dev_kill(struct vduse_dev *dev)
{
	if (!dev->dead)
		nr_dead++;
	dev->dead = true;
	if (dev->counted) {
		nr_ephemeral--;
		dev->counted = false;
	}
}

/*
 * Send a message and wait for its response. A timeout marks the device
 * broken only with break_on_timeout, and an ephemeral device that uses up
 * its budget before DRIVER_OK is broken either way.
 */
static int __vduse_dev_msg_sync(struct vduse_dev *dev,
				struct vduse_dev_msg *msg,
				bool break_on_timeout)
{
	unsigned long start, budget = 0, left = 0;
	int ret;

	if (unlikely(dev->broken))
		return -EIO;

	init_waitqueue_head(&msg->waitq);
	spin_lock(&dev->msg_lock);
	if (unlikely(dev->broken ||
		     (msg->req.type == VDUSE_SHM_FAULT &&
		      dev->shm_faults_failed))) {
		spin_unlock(&dev->msg_lock);
		return -EIO;
	}
	msg->req.request_id = dev->msg_unique++;
	vduse_enqueue_msg(&dev->send_list, msg);
	wake_up(&dev->waitq);
	/*
	 * The messages to an ephemeral device until DRIVER_OK is answered
	 * share one budget, and each waits only for what is left of it.
	 */
	if ((dev->flags & VDUSE_DEV_F_EPHEMERAL) && !dev->sync_settled) {
		budget = (unsigned long)(dev->msg_timeout ?:
					 VDUSE_MSG_DEFAULT_TIMEOUT) * HZ;
		left = budget > dev->sync_wait ? budget - dev->sync_wait : 1;
	}
	spin_unlock(&dev->msg_lock);
	start = jiffies;
	if (left)
		ret = wait_event_killable_timeout(msg->waitq, msg->completed,
						  left);
	else if (dev->msg_timeout)
		ret = wait_event_killable_timeout(msg->waitq, msg->completed,
						  (long)dev->msg_timeout * HZ);
	else
		ret = wait_event_killable(msg->waitq, msg->completed);

	spin_lock(&dev->msg_lock);
	if (!msg->completed) {
		list_del(&msg->list);
		msg->resp.result = VDUSE_REQ_RESULT_FAILED;
		msg->timed_out = !ret;
		/* Mark the device as malfunction when there is a timeout */
		if (!ret && break_on_timeout)
			vduse_dev_broken(dev);
	}
	ret = (msg->resp.result == VDUSE_REQ_RESULT_OK) ? 0 : -EIO;
	if (budget && !dev->sync_settled) {
		dev->sync_wait += jiffies - start;
		if (dev->sync_wait >= budget)
			vduse_dev_broken(dev);
		else if (!ret && msg->req.type == VDUSE_SET_STATUS &&
			 (msg->req.s.status & VIRTIO_CONFIG_S_DRIVER_OK))
			dev->sync_settled = true;
	}
	spin_unlock(&dev->msg_lock);

	return ret;
}

static int vduse_dev_msg_sync(struct vduse_dev *dev,
			      struct vduse_dev_msg *msg)
{
	return __vduse_dev_msg_sync(dev, msg, true);
}

static int vduse_dev_get_vq_state_packed(struct vduse_dev *dev,
					 struct vduse_virtqueue *vq,
					 struct vdpa_vq_state_packed *packed)
{
	struct vduse_dev_msg msg = { 0 };
	int ret;

	msg.req.type = VDUSE_GET_VQ_STATE;
	msg.req.vq_state.index = vq->index;

	ret = vduse_dev_msg_sync(dev, &msg);
	if (ret)
		return ret;

	packed->last_avail_counter =
			msg.resp.vq_state.packed.last_avail_counter & 0x0001;
	packed->last_avail_idx =
			msg.resp.vq_state.packed.last_avail_idx & 0x7FFF;
	packed->last_used_counter =
			msg.resp.vq_state.packed.last_used_counter & 0x0001;
	packed->last_used_idx =
			msg.resp.vq_state.packed.last_used_idx & 0x7FFF;

	return 0;
}

static int vduse_dev_get_vq_state_split(struct vduse_dev *dev,
					struct vduse_virtqueue *vq,
					struct vdpa_vq_state_split *split)
{
	struct vduse_dev_msg msg = { 0 };
	int ret;

	msg.req.type = VDUSE_GET_VQ_STATE;
	msg.req.vq_state.index = vq->index;

	ret = vduse_dev_msg_sync(dev, &msg);
	if (ret)
		return ret;

	split->avail_index = msg.resp.vq_state.split.avail_index;

	return 0;
}

static int vduse_dev_set_status(struct vduse_dev *dev, u8 status)
{
	struct vduse_dev_msg msg = { 0 };

	msg.req.type = VDUSE_SET_STATUS;
	msg.req.s.status = status;

	return vduse_dev_msg_sync(dev, &msg);
}

static int vduse_dev_update_iotlb(struct vduse_dev *dev, u32 asid,
				  u64 start, u64 last)
{
	struct vduse_dev_msg msg = { 0 };

	if (last < start)
		return -EINVAL;

	msg.req.type = VDUSE_UPDATE_IOTLB;
	if (dev->api_version < VDUSE_API_VERSION_1) {
		msg.req.iova.start = start;
		msg.req.iova.last = last;
	} else {
		msg.req.iova_v2.start = start;
		msg.req.iova_v2.last = last;
		msg.req.iova_v2.asid = asid;
	}

	return vduse_dev_msg_sync(dev, &msg);
}

static ssize_t vduse_dev_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct file *file = iocb->ki_filp;
	struct vduse_dev *dev = file->private_data;
	struct vduse_dev_msg *msg;
	struct vduse_dev_request req;
	int size = sizeof(struct vduse_dev_request);
	ssize_t ret;

	if (iov_iter_count(to) < size)
		return -EINVAL;

	spin_lock(&dev->msg_lock);
	while (1) {
		msg = vduse_dequeue_msg(&dev->send_list);
		if (msg)
			break;
		spin_unlock(&dev->msg_lock);

		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;

		ret = wait_event_interruptible_exclusive(dev->waitq,
					!list_empty(&dev->send_list));
		if (ret)
			return ret;

		spin_lock(&dev->msg_lock);
	}

	memcpy(&req, &msg->req, sizeof(req));
	/*
	 * We must ensure vduse_msg is on send_list or recv_list before unlock
	 * dev->msg_lock. Because vduse_dev_msg_sync() may be timeout when we
	 * copy data to userspace, and will call list_del() for this msg.
	 */
	vduse_enqueue_msg(&dev->recv_list, msg);
	spin_unlock(&dev->msg_lock);

	ret = copy_to_iter(&req, size, to);
	if (ret != size) {
		/*
		 * Roll back: move msg back to send_list if still pending.
		 *
		 * NOTE:
		 * vduse_find_msg() must use req.request_id instead of `msg`.
		 * A malicious userspace may reply to this request, and wake up
		 * the caller, after which `msg` will have already been freed.
		 * And here vduse_find_msg() will return NULL then do nothing.
		 */
		spin_lock(&dev->msg_lock);
		msg = vduse_find_msg(&dev->recv_list, req.request_id);
		if (msg)
			vduse_enqueue_msg_head(&dev->send_list, msg);
		spin_unlock(&dev->msg_lock);
		ret = -EFAULT;
	}

	return ret;
}

static bool is_mem_zero(const char *ptr, int size)
{
	int i;

	for (i = 0; i < size; i++) {
		if (ptr[i])
			return false;
	}
	return true;
}

static ssize_t vduse_dev_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	struct file *file = iocb->ki_filp;
	struct vduse_dev *dev = file->private_data;
	struct vduse_dev_response resp;
	struct vduse_dev_msg *msg;
	size_t ret;

	ret = copy_from_iter(&resp, sizeof(resp), from);
	if (ret != sizeof(resp))
		return -EINVAL;

	if (!is_mem_zero((const char *)resp.reserved, sizeof(resp.reserved)))
		return -EINVAL;

	spin_lock(&dev->msg_lock);
	msg = vduse_find_msg(&dev->recv_list, resp.request_id);
	if (!msg) {
		ret = -ENOENT;
		goto unlock;
	}

	memcpy(&msg->resp, &resp, sizeof(resp));
	msg->completed = 1;
	wake_up(&msg->waitq);
unlock:
	spin_unlock(&dev->msg_lock);

	return ret;
}

static __poll_t vduse_dev_poll(struct file *file, poll_table *wait)
{
	struct vduse_dev *dev = file->private_data;
	__poll_t mask = 0;

	poll_wait(file, &dev->waitq, wait);

	spin_lock(&dev->msg_lock);

	if (unlikely(dev->broken))
		mask |= EPOLLERR;
	if (!list_empty(&dev->send_list))
		mask |= EPOLLIN | EPOLLRDNORM;
	if (!list_empty(&dev->recv_list))
		mask |= EPOLLOUT | EPOLLWRNORM;

	spin_unlock(&dev->msg_lock);

	return mask;
}

static void vduse_dev_reset(struct vduse_dev *dev)
{
	int i;

	WRITE_ONCE(dev->config_writes_failed, false);
	dev->config_write_wait = 0;
	spin_lock(&dev->msg_lock);
	if (dev->sync_settled)
		dev->sync_wait = 0;
	dev->sync_settled = false;
	spin_unlock(&dev->msg_lock);

	/* The coherent mappings are handled in vduse_dev_free_coherent() */
	for (i = 0; i < dev->nas; i++) {
		struct vduse_iova_domain *domain = dev->as[i].domain;

		if (domain && domain->bounce_map)
			vduse_domain_reset_bounce_map(domain);
	}

	down_write(&dev->rwsem);

	dev->status = 0;
	dev->driver_features = 0;
	dev->generation++;
	spin_lock(&dev->irq_lock);
	dev->config_cb.callback = NULL;
	dev->config_cb.private = NULL;
	spin_unlock(&dev->irq_lock);
	flush_work(&dev->inject);

	for (i = 0; i < dev->vq_num; i++) {
		struct vduse_virtqueue *vq = dev->vqs[i];

		vq->ready = false;
		vq->desc_addr = 0;
		vq->driver_addr = 0;
		vq->device_addr = 0;
		vq->num = 0;
		memset(&vq->state, 0, sizeof(vq->state));

		spin_lock_irq(&vq->kick_lock);
		vq->kicked = false;
		if (vq->kickfd)
			eventfd_ctx_put(vq->kickfd);
		vq->kickfd = NULL;
		spin_unlock_irq(&vq->kick_lock);

		spin_lock(&vq->irq_lock);
		vq->cb.callback = NULL;
		vq->cb.private = NULL;
		vq->cb.trigger = NULL;
		spin_unlock(&vq->irq_lock);
		flush_work(&vq->inject);
		flush_work(&vq->kick);
	}

	up_write(&dev->rwsem);
}

static int vduse_vdpa_set_vq_address(struct vdpa_device *vdpa, u16 idx,
				u64 desc_area, u64 driver_area,
				u64 device_area)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);
	struct vduse_virtqueue *vq = dev->vqs[idx];

	vq->desc_addr = desc_area;
	vq->driver_addr = driver_area;
	vq->device_addr = device_area;

	return 0;
}

/*
 * Drivers kick from process context, from softirqs, and with interrupts
 * disabled, so kick_lock is taken with interrupts disabled.
 */
static void vduse_vq_kick(struct vduse_virtqueue *vq)
{
	unsigned long flags;

	spin_lock_irqsave(&vq->kick_lock, flags);
	if (!vq->ready)
		goto unlock;

	if (vq->kickfd)
		eventfd_signal(vq->kickfd);
	else
		vq->kicked = true;
unlock:
	spin_unlock_irqrestore(&vq->kick_lock, flags);
}

static void vduse_vq_kick_work(struct work_struct *work)
{
	struct vduse_virtqueue *vq = container_of(work,
					struct vduse_virtqueue, kick);

	vduse_vq_kick(vq);
}

static void vduse_vdpa_kick_vq(struct vdpa_device *vdpa, u16 idx)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);
	struct vduse_virtqueue *vq = dev->vqs[idx];

	if (!eventfd_signal_allowed()) {
		schedule_work(&vq->kick);
		return;
	}
	vduse_vq_kick(vq);
}

static void vduse_vdpa_set_vq_cb(struct vdpa_device *vdpa, u16 idx,
			      struct vdpa_callback *cb)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);
	struct vduse_virtqueue *vq = dev->vqs[idx];

	spin_lock(&vq->irq_lock);
	vq->cb.callback = cb->callback;
	vq->cb.private = cb->private;
	vq->cb.trigger = cb->trigger;
	spin_unlock(&vq->irq_lock);
}

static void vduse_vdpa_set_vq_num(struct vdpa_device *vdpa, u16 idx, u32 num)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);
	struct vduse_virtqueue *vq = dev->vqs[idx];

	vq->num = num;
}

static u16 vduse_vdpa_get_vq_size(struct vdpa_device *vdpa, u16 idx)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);
	struct vduse_virtqueue *vq = dev->vqs[idx];

	if (vq->num)
		return vq->num;
	else
		return vq->num_max;
}

static void vduse_vdpa_set_vq_ready(struct vdpa_device *vdpa,
					u16 idx, bool ready)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);
	struct vduse_virtqueue *vq = dev->vqs[idx];

	vq->ready = ready;
}

static bool vduse_vdpa_get_vq_ready(struct vdpa_device *vdpa, u16 idx)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);
	struct vduse_virtqueue *vq = dev->vqs[idx];

	return vq->ready;
}

static int vduse_vdpa_set_vq_state(struct vdpa_device *vdpa, u16 idx,
				const struct vdpa_vq_state *state)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);
	struct vduse_virtqueue *vq = dev->vqs[idx];

	if (dev->driver_features & BIT_ULL(VIRTIO_F_RING_PACKED)) {
		vq->state.packed.last_avail_counter =
				state->packed.last_avail_counter;
		vq->state.packed.last_avail_idx = state->packed.last_avail_idx;
		vq->state.packed.last_used_counter =
				state->packed.last_used_counter;
		vq->state.packed.last_used_idx = state->packed.last_used_idx;
	} else
		vq->state.split.avail_index = state->split.avail_index;

	return 0;
}

static u32 vduse_get_vq_group(struct vdpa_device *vdpa, u16 idx)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);

	if (dev->api_version < VDUSE_API_VERSION_1)
		return 0;

	return dev->vqs[idx]->group;
}

static union virtio_map vduse_get_vq_map(struct vdpa_device *vdpa, u16 idx)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);
	u32 vq_group = vduse_get_vq_group(vdpa, idx);
	union virtio_map ret = {
		.group = &dev->groups[vq_group],
	};

	return ret;
}

DEFINE_GUARD(vq_group_as_read_lock, struct vduse_vq_group *,
	if (_T->dev->nas > 1)
		read_lock(&_T->as_lock),
	if (_T->dev->nas > 1)
		read_unlock(&_T->as_lock))

DEFINE_GUARD(vq_group_as_write_lock, struct vduse_vq_group *,
	if (_T->dev->nas > 1)
		write_lock_bh(&_T->as_lock),
	if (_T->dev->nas > 1)
		write_unlock_bh(&_T->as_lock))

static int vduse_set_group_asid(struct vdpa_device *vdpa, unsigned int group,
				unsigned int asid)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);
	struct vduse_dev_msg msg = { 0 };
	int r;

	if (dev->api_version < VDUSE_API_VERSION_1)
		return -EINVAL;

	msg.req.type = VDUSE_SET_VQ_GROUP_ASID;
	msg.req.vq_group_asid.group = group;
	msg.req.vq_group_asid.asid = asid;

	r = vduse_dev_msg_sync(dev, &msg);
	if (r < 0)
		return r;

	guard(vq_group_as_write_lock)(&dev->groups[group]);
	dev->groups[group].as = &dev->as[asid];

	return 0;
}

static int vduse_vdpa_get_vq_state(struct vdpa_device *vdpa, u16 idx,
				struct vdpa_vq_state *state)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);
	struct vduse_virtqueue *vq = dev->vqs[idx];

	if (dev->driver_features & BIT_ULL(VIRTIO_F_RING_PACKED))
		return vduse_dev_get_vq_state_packed(dev, vq, &state->packed);

	return vduse_dev_get_vq_state_split(dev, vq, &state->split);
}

static u32 vduse_vdpa_get_vq_align(struct vdpa_device *vdpa)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);

	return dev->vq_align;
}

static u64 vduse_vdpa_get_device_features(struct vdpa_device *vdpa)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);

	return dev->device_features;
}

static int vduse_vdpa_set_driver_features(struct vdpa_device *vdpa, u64 features)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);

	dev->driver_features = features;
	return 0;
}

static u64 vduse_vdpa_get_driver_features(struct vdpa_device *vdpa)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);

	return dev->driver_features;
}

static void vduse_vdpa_set_config_cb(struct vdpa_device *vdpa,
				  struct vdpa_callback *cb)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);

	spin_lock(&dev->irq_lock);
	dev->config_cb.callback = cb->callback;
	dev->config_cb.private = cb->private;
	spin_unlock(&dev->irq_lock);
}

static u16 vduse_vdpa_get_vq_num_max(struct vdpa_device *vdpa)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);
	u16 num_max = 0;
	int i;

	for (i = 0; i < dev->vq_num; i++)
		if (num_max < dev->vqs[i]->num_max)
			num_max = dev->vqs[i]->num_max;

	return num_max;
}

static u32 vduse_vdpa_get_device_id(struct vdpa_device *vdpa)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);

	return dev->device_id;
}

static u32 vduse_vdpa_get_vendor_id(struct vdpa_device *vdpa)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);

	return dev->vendor_id;
}

/*
 * A broken device, whose messages fail, such as an ephemeral one whose file
 * is released, needs a reset until the driver has reset it, which tells a
 * driver such as virtio_blk to stop waiting for its requests. A reset
 * device reports 0, as virtio_dev_remove() expects.
 */
static u8 vduse_vdpa_get_status(struct vdpa_device *vdpa)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);
	u8 status = dev->status;

	if (status && READ_ONCE(dev->broken))
		status |= VIRTIO_CONFIG_S_NEEDS_RESET;
	return status;
}

static void vduse_vdpa_set_status(struct vdpa_device *vdpa, u8 status)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);

	if (vduse_dev_set_status(dev, status))
		return;

	dev->status = status;
}

static size_t vduse_vdpa_get_config_size(struct vdpa_device *vdpa)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);

	return dev->config_size;
}

static void vduse_vdpa_get_config(struct vdpa_device *vdpa, unsigned int offset,
				  void *buf, unsigned int len)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);

	/* Initialize the buffer in case of partial copy. */
	memset(buf, 0, len);

	if (offset > dev->config_size)
		return;

	if (len > dev->config_size - offset)
		len = dev->config_size - offset;

	memcpy(buf, dev->config + offset, len);
}

/*
 * A device of API version 2 gets the driver's writes to its configuration
 * space, and updates the space itself. The configuration space of older
 * devices is read-only.
 */
static void vduse_vdpa_set_config(struct vdpa_device *vdpa, unsigned int offset,
			const void *buf, unsigned int len)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);
	unsigned long start, budget;
	struct vduse_dev_msg msg;
	unsigned int n;
	int err;

	budget = (unsigned long)(dev->msg_timeout ?: VDUSE_MSG_DEFAULT_TIMEOUT) * HZ;
	if (dev->api_version < VDUSE_API_VERSION_2 ||
	    READ_ONCE(dev->config_writes_failed) ||
	    offset > dev->config_size || len > dev->config_size - offset)
		return;

	for (; len; offset += n, buf += n, len -= n) {
		n = min_t(unsigned int, len, VDUSE_CONFIG_WRITE_MAX);
		memset(&msg, 0, sizeof(msg));
		msg.req.type = VDUSE_SET_CONFIG;
		msg.req.config_write.offset = offset;
		msg.req.config_write.length = n;
		memcpy(msg.req.config_write.data, buf, n);
		start = jiffies;
		err = __vduse_dev_msg_sync(dev, &msg, false);
		/*
		 * vdpa_set_config() holds the vDPA device's cf_lock for
		 * writing, which serializes the writes, so the sum needs no
		 * lock of its own. A failed write counts too, since a device
		 * can fail each write just before its timeout.
		 */
		dev->config_write_wait += jiffies - start;
		/*
		 * A device that lets one write time out would make every later
		 * write wait as long, which for a driver that writes in a
		 * loop, such as virtio_input's probe, adds up to many minutes.
		 */
		if ((dev->flags & VDUSE_DEV_F_EPHEMERAL) &&
		    (msg.timed_out || dev->config_write_wait > budget)) {
			WRITE_ONCE(dev->config_writes_failed, true);
			return;
		}
		if (err)
			return;
	}
}

static int vduse_vdpa_reset(struct vdpa_device *vdpa)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);
	int ret = vduse_dev_set_status(dev, 0);

	vduse_dev_reset(dev);

	return ret;
}

static u32 vduse_vdpa_get_generation(struct vdpa_device *vdpa)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);

	return dev->generation;
}

static int vduse_vdpa_set_vq_affinity(struct vdpa_device *vdpa, u16 idx,
				      const struct cpumask *cpu_mask)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);

	if (cpu_mask)
		cpumask_copy(&dev->vqs[idx]->irq_affinity, cpu_mask);
	else
		cpumask_setall(&dev->vqs[idx]->irq_affinity);

	return 0;
}

static const struct cpumask *
vduse_vdpa_get_vq_affinity(struct vdpa_device *vdpa, u16 idx)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);

	return &dev->vqs[idx]->irq_affinity;
}

static int vduse_vdpa_set_map(struct vdpa_device *vdpa,
				unsigned int asid,
				struct vhost_iotlb *iotlb)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);
	int ret;

	ret = vduse_domain_set_map(dev->as[asid].domain, iotlb);
	if (ret)
		return ret;

	ret = vduse_dev_update_iotlb(dev, asid, 0ULL, ULLONG_MAX);
	if (ret) {
		vduse_domain_clear_map(dev->as[asid].domain, iotlb);
		return ret;
	}

	return 0;
}

static struct vduse_shm *vduse_find_shm(struct vduse_dev *dev, u8 id)
{
	/* Pairs with the release that publishes a region in setup. */
	u32 i, num = smp_load_acquire(&dev->shm_num);

	for (i = 0; i < num; i++) {
		if (dev->shm[i].id == id)
			return &dev->shm[i];
	}
	return NULL;
}

/*
 * Applications write to the folios through PFN mappings, which set no dirty
 * bit, so each folio is marked dirty when it is unpinned.
 */
static void vduse_shm_entry_free(struct vduse_shm_entry *e)
{
	unsigned int i;

	for (i = 0; i < e->nr_folios; i++)
		folio_mark_dirty_lock(e->folios[i]);
	unpin_folios(e->folios, e->nr_folios);
	kvfree(e->folios);
	kvfree(e->pos);
	kfree(e);
}

/* Pin the folios behind an entry's file range, which allocates any hole. */
static int vduse_shm_entry_pin(struct vduse_shm_entry *e, struct file *file)
{
	unsigned int i, max = e->size >> PAGE_SHIFT;
	pgoff_t first;
	loff_t pos;
	long n;

	if (e->file_offset + e->size > i_size_read(file_inode(file)))
		return -EINVAL;

	e->folios = kvmalloc_array(max, sizeof(*e->folios), GFP_KERNEL_ACCOUNT);
	e->pos = kvmalloc_array(max, sizeof(*e->pos), GFP_KERNEL_ACCOUNT);
	if (!e->folios || !e->pos)
		return -ENOMEM;

	n = memfd_pin_folios(file, e->file_offset,
			     e->file_offset + e->size - 1, e->folios, max,
			     &first);
	if (n < 0)
		return n;
	e->nr_folios = n;

	pos = e->file_offset - first;
	for (i = 0; i < e->nr_folios; i++) {
		e->pos[i] = pos;
		pos += folio_size(e->folios[i]);
	}
	if (pos < e->file_offset + e->size)
		return -EINVAL;
	return 0;
}

/* Return the PFN behind an offset of the region that the entry maps. */
static unsigned long vduse_shm_entry_pfn(const struct vduse_shm_entry *e,
					 u64 offset)
{
	loff_t pos = e->file_offset + (offset - e->offset);
	unsigned int lo = 0, hi = e->nr_folios;

	if (e->mmio)
		return e->pfn + ((offset - e->offset) >> PAGE_SHIFT);

	while (hi - lo > 1) {
		unsigned int mid = lo + (hi - lo) / 2;

		if (e->pos[mid] <= pos)
			lo = mid;
		else
			hi = mid;
	}
	return folio_pfn(e->folios[lo]) + ((pos - e->pos[lo]) >> PAGE_SHIFT);
}

static void vduse_shm_invalidate(struct vduse_dev *dev, u8 id, u64 offset,
				 u64 size)
{
	down_read(&dev->shm_cb_sem);
	if (dev->shm_cb.invalidate)
		dev->shm_cb.invalidate(dev->shm_cb.private, id, offset, size);
	up_read(&dev->shm_cb_sem);
}

static bool vduse_shm_range_valid(struct vduse_shm *shm, u64 offset, u64 size)
{
	return size && PAGE_ALIGNED(offset) && PAGE_ALIGNED(size) &&
	       offset <= shm->size && size <= shm->size - offset;
}

/* Return whether the file has no seal that forbids writes. */
static bool vduse_shm_file_writable(struct file *file)
{
	int seals = memfd_get_seals(file);

	return seals >= 0 && !(seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE));
}

static int vduse_shm_setup(struct vduse_dev *dev,
			   const struct vduse_shm_config *config)
{
	struct vduse_shm *shm;
	int ret;

	if (!is_mem_zero((const char *)config->padding,
			 sizeof(config->padding)) ||
	    !is_mem_zero((const char *)config->reserved,
			 sizeof(config->reserved)) ||
	    !config->size || !PAGE_ALIGNED(config->size) ||
	    config->size > VDUSE_MAX_SHM_SIZE)
		return -EINVAL;

	mutex_lock(&vduse_lock);
	ret = -EBUSY;
	if (dev->vdev)
		goto unlock;
	ret = -EEXIST;
	if (vduse_find_shm(dev, config->id))
		goto unlock;
	ret = -ENOSPC;
	if (dev->shm_num == VDUSE_MAX_SHM)
		goto unlock;

	shm = &dev->shm[dev->shm_num];
	shm->id = config->id;
	shm->size = config->size;
	mt_init(&shm->entries);
	/* Pairs with the acquire in vduse_find_shm(). */
	smp_store_release(&dev->shm_num, dev->shm_num + 1);
	ret = 0;
unlock:
	mutex_unlock(&vduse_lock);
	return ret;
}

/*
 * A file is registered once, so that its range tree covers every mapping of
 * its pages.
 */
static bool vduse_shm_file_registered(struct vduse_dev *dev,
				      struct file *file)
{
	u32 i;

	for (i = 0; i < dev->shm_nr_files; i++) {
		if (dev->shm_files[i].file->f_mapping == file->f_mapping)
			return true;
	}
	return false;
}

/*
 * Reserve an entry's file range, unless a mapped or reserved range of the
 * file overlaps it. A file range is mapped at most once, and is reserved
 * before it is pinned, so that a folio is pinned a bounded number of times.
 * Faults do not read the file's tree, and shm_map_lock serializes its
 * writers.
 */
static int vduse_shm_reserve(struct vduse_shm_backing *b,
			     struct vduse_shm_entry *e)
{
	unsigned long first = e->file_offset >> PAGE_SHIFT;
	unsigned long last = first + (e->size >> PAGE_SHIFT) - 1;
	unsigned long index = first;

	if (mt_find(&b->ranges, &index, last))
		return -EEXIST;
	return mtree_store_range(&b->ranges, first, last, e,
				 GFP_KERNEL_ACCOUNT);
}

static void vduse_shm_unreserve(struct vduse_dev *dev,
				struct vduse_shm_entry *e)
{
	mtree_erase(&dev->shm_files[e->file].ranges,
		    e->file_offset >> PAGE_SHIFT);
}

/*
 * Publish a backing file at the next index. The index is written to the
 * caller before the file is published, and the write is repeated if another
 * registration took that index meanwhile.
 */
static int vduse_shm_publish(struct vduse_dev *dev, struct file *file,
			     struct vduse_shm_dmabuf *d, u32 __user *uindex)
{
	struct vduse_shm_backing *b;
	u32 index;
	int ret = 0;

	for (;;) {
		mutex_lock(&dev->shm_lock);
		index = dev->shm_nr_files;
		if (dev->shm_revoked)
			ret = -ENODEV;
		else if (index == VDUSE_MAX_SHM_FILES)
			ret = -ENOSPC;
		else if (vduse_shm_file_registered(dev, file))
			ret = -EEXIST;
		mutex_unlock(&dev->shm_lock);
		if (ret)
			return ret;

		if (put_user(index, uindex))
			return -EFAULT;

		mutex_lock(&dev->shm_map_lock);
		mutex_lock(&dev->shm_lock);
		if (!dev->shm_revoked && dev->shm_nr_files == index &&
		    !vduse_shm_file_registered(dev, file)) {
			b = &dev->shm_files[index];
			b->file = file;
			b->dmabuf = d;
			mt_init(&b->ranges);
			if (d) {
				d->index = index;
				d->published = true;
			}
			dev->shm_nr_files++;
			mutex_unlock(&dev->shm_lock);
			mutex_unlock(&dev->shm_map_lock);
			return 0;
		}
		mutex_unlock(&dev->shm_lock);
		mutex_unlock(&dev->shm_map_lock);
	}
}

/*
 * Read a dma-buf's physical range from VFIO, with the dma-buf's reservation
 * held. VFIO gives it only for a dma-buf of one range that is not revoked.
 */
static int vduse_shm_dmabuf_read(struct vduse_shm_dmabuf *d)
{
	typeof(&vfio_pci_dma_buf_iommufd_map) fn;
	struct phys_vec phys;
	int ret;

	dma_resv_assert_held(d->attach->dmabuf->resv);
	if (!IS_ENABLED(CONFIG_VFIO_PCI_DMABUF))
		return -EOPNOTSUPP;
	fn = symbol_get(vfio_pci_dma_buf_iommufd_map);
	if (!fn)
		return -EOPNOTSUPP;
	ret = fn(d->attach, &phys);
	symbol_put(vfio_pci_dma_buf_iommufd_map);
	if (ret)
		return ret;
	if (!PAGE_ALIGNED(phys.paddr) || !PAGE_ALIGNED(phys.len) || !phys.len)
		return -EINVAL;

	mutex_lock(&d->dev->shm_lock);
	d->phys = phys.paddr;
	d->size = phys.len;
	d->revoked = false;
	mutex_unlock(&d->dev->shm_lock);
	return 0;
}

/*
 * Called by VFIO with the dma-buf's reservation held when it revokes the
 * dma-buf or makes it usable again. Every range of the dma-buf is unmapped as
 * vduse_shm_unmap() unmaps one, and faults on the ranges go to the device,
 * which maps them again once the dma-buf is usable. The reservation is taken
 * before shm_map_lock, and nothing that holds shm_map_lock takes it.
 */
static void vduse_shm_dmabuf_invalidate(struct dma_buf_attachment *attach)
{
	struct vduse_shm_dmabuf *d = attach->importer_priv;
	struct vduse_dev *dev = d->dev;
	struct vduse_shm_entry *e, *tmp;
	unsigned long index = 0;
	LIST_HEAD(entries);

	mutex_lock(&dev->shm_map_lock);
	mutex_lock(&dev->shm_lock);
	d->revoked = true;
	if (d->published && !dev->shm_revoked) {
		mt_for_each(&dev->shm_files[d->index].ranges, e, index,
			    ULONG_MAX) {
			list_add_tail(&e->list, &entries);
			cond_resched();
		}
		list_for_each_entry(e, &entries, list)
			mtree_erase(&vduse_find_shm(dev, e->id)->entries,
				    e->offset >> PAGE_SHIFT);
	}
	mutex_unlock(&dev->shm_lock);

	list_for_each_entry(e, &entries, list)
		vduse_shm_invalidate(dev, e->id, e->offset, e->size);
	list_for_each_entry_safe(e, tmp, &entries, list) {
		vduse_shm_unreserve(dev, e);
		vduse_shm_entry_free(e);
		cond_resched();
	}
	mutex_unlock(&dev->shm_map_lock);
}

static const struct dma_buf_attach_ops vduse_shm_dmabuf_ops = {
	.allow_peer2peer = true,
	.invalidate_mappings = vduse_shm_dmabuf_invalidate,
};

/*
 * Register a VFIO dma-buf, open for writing, as an importer that VFIO can
 * revoke, with its physical range.
 */
static int vduse_shm_reg_dmabuf(struct vduse_dev *dev, struct dma_buf *dmabuf,
				u32 __user *uindex)
{
	struct vduse_shm_dmabuf *d;
	int ret = -EINVAL;

	if (!(dmabuf->file->f_mode & FMODE_WRITE))
		goto put;
	ret = -ENOMEM;
	d = kzalloc_obj(*d, GFP_KERNEL_ACCOUNT);
	if (!d)
		goto put;
	d->dev = dev;
	d->revoked = true;
	d->attach = dma_buf_dynamic_attach(dmabuf, dev->dev,
					   &vduse_shm_dmabuf_ops, d);
	if (IS_ERR(d->attach)) {
		ret = PTR_ERR(d->attach);
		goto free;
	}

	dma_resv_lock(dmabuf->resv, NULL);
	ret = vduse_shm_dmabuf_read(d);
	dma_resv_unlock(dmabuf->resv);
	if (!ret)
		ret = vduse_shm_publish(dev, dmabuf->file, d, uindex);
	if (!ret)
		return 0;

	dma_buf_detach(dmabuf, d->attach);
free:
	kfree(d);
put:
	dma_buf_put(dmabuf);
	return ret;
}

/*
 * Register a backing file. Applications map a memory file's pages writable,
 * so it must be open for writing and have no seal that forbids writes, and it
 * counts as a writable mapping until it is dropped, so that no such seal can
 * be added.
 */
static int vduse_shm_reg_file(struct vduse_dev *dev, int fd,
			      u32 __user *uindex)
{
	struct dma_buf *dmabuf;
	struct file *file;
	int ret;

	dmabuf = dma_buf_get(fd);
	if (!IS_ERR(dmabuf))
		return vduse_shm_reg_dmabuf(dev, dmabuf, uindex);

	file = fget(fd);
	if (!file)
		return -EBADF;

	ret = -EINVAL;
	if (!(file->f_mode & FMODE_WRITE) ||
	    (!shmem_file(file) && !is_file_hugepages(file)) ||
	    !vduse_shm_file_writable(file))
		goto put;
	ret = mapping_map_writable(file->f_mapping);
	if (ret)
		goto put;
	if (!vduse_shm_file_writable(file)) {
		ret = -EINVAL;
		goto unmap;
	}

	ret = vduse_shm_publish(dev, file, NULL, uindex);
	if (!ret)
		return 0;
unmap:
	mapping_unmap_writable(file->f_mapping);
put:
	fput(file);
	return ret;
}

/* Insert an entry into its region, unless it overlaps a mapped range. */
static int vduse_shm_insert(struct vduse_shm *shm, struct vduse_shm_entry *e)
{
	unsigned long first = e->offset >> PAGE_SHIFT;
	unsigned long last = first + (e->size >> PAGE_SHIFT) - 1;
	unsigned long index = first;

	if (mt_find(&shm->entries, &index, last))
		return -EEXIST;
	return mtree_store_range(&shm->entries, first, last, e,
				 GFP_KERNEL_ACCOUNT);
}

/* Point an entry of a VFIO dma-buf at the MMIO behind its file range. */
static int vduse_shm_entry_mmio(struct vduse_dev *dev,
				struct vduse_shm_entry *e,
				struct vduse_shm_dmabuf *d)
{
	int ret = 0;

	e->mmio = true;
	mutex_lock(&dev->shm_lock);
	if (d->revoked)
		ret = -ENODEV;
	else if (e->file_offset + e->size > d->size)
		ret = -EINVAL;
	else
		e->pfn = PHYS_PFN(d->phys + e->file_offset);
	mutex_unlock(&dev->shm_lock);
	return ret;
}

/*
 * Read the range of each revoked dma-buf again, which VFIO gives once the
 * device's memory is enabled. This takes the reservations before
 * shm_map_lock.
 */
static void vduse_shm_dmabuf_refresh(struct vduse_dev *dev)
{
	struct vduse_shm_dmabuf *d;
	u32 i;

	for (i = 0; i < VDUSE_MAX_SHM_FILES; i++) {
		mutex_lock(&dev->shm_lock);
		d = i < dev->shm_nr_files ? dev->shm_files[i].dmabuf : NULL;
		if (d && !d->revoked)
			d = NULL;
		mutex_unlock(&dev->shm_lock);
		if (!d)
			continue;
		dma_resv_lock(d->attach->dmabuf->resv, NULL);
		vduse_shm_dmabuf_read(d);
		dma_resv_unlock(d->attach->dmabuf->resv);
	}
}

/*
 * Reserve and pin every range of the request, then insert them all into
 * the region or none, under shm_lock so that faults see all or none. The
 * files stay registered while an ioctl runs, since only closing the
 * device's file drops them. VFIO cannot revoke a dma-buf meanwhile, since
 * its revocation waits for shm_map_lock. The ranges are copied in first, so
 * that no fault on user memory, which may take VFIO's memory_lock, happens
 * under shm_map_lock.
 */
static int vduse_shm_map(struct vduse_dev *dev,
			 const struct vduse_shm_map *map)
{
	struct vduse_shm_range __user *uranges = u64_to_user_ptr(map->ranges);
	struct vduse_shm *shm = vduse_find_shm(dev, map->id);
	struct vduse_shm_range *ranges;
	struct vduse_shm_entry *e, *tmp;
	unsigned int i, inserted = 0;
	LIST_HEAD(entries);
	int ret = 0;

	if (!shm || !is_mem_zero((const char *)map->padding,
				 sizeof(map->padding)) ||
	    !is_mem_zero((const char *)map->reserved, sizeof(map->reserved)) ||
	    !map->nr_ranges || map->nr_ranges > VDUSE_MAX_SHM_RANGES)
		return -EINVAL;

	ranges = vmemdup_array_user(uranges, map->nr_ranges, sizeof(*ranges));
	if (IS_ERR(ranges))
		return PTR_ERR(ranges);

	vduse_shm_dmabuf_refresh(dev);
	mutex_lock(&dev->shm_map_lock);
	for (i = 0; i < map->nr_ranges; i++) {
		struct vduse_shm_backing *b = NULL;
		struct vduse_shm_range r = ranges[i];

		ret = -EINVAL;
		if (!is_mem_zero((const char *)r.reserved, sizeof(r.reserved)) ||
		    !vduse_shm_range_valid(shm, r.offset, r.size) ||
		    r.size > VDUSE_MAX_SHM_RANGE_SIZE ||
		    !PAGE_ALIGNED(r.file_offset) ||
		    r.file_offset + r.size < r.file_offset)
			goto free;

		mutex_lock(&dev->shm_lock);
		if (r.file < dev->shm_nr_files)
			b = &dev->shm_files[r.file];
		mutex_unlock(&dev->shm_lock);
		if (!b || (!b->dmabuf && !vduse_shm_file_writable(b->file)))
			goto free;

		ret = -ENOMEM;
		e = kzalloc_obj(*e, GFP_KERNEL_ACCOUNT);
		if (!e)
			goto free;
		e->offset = r.offset;
		e->size = r.size;
		e->file_offset = r.file_offset;
		e->file = r.file;
		e->id = map->id;

		ret = vduse_shm_reserve(b, e);
		if (ret) {
			kfree(e);
			goto free;
		}
		list_add_tail(&e->list, &entries);

		if (b->dmabuf)
			ret = vduse_shm_entry_mmio(dev, e, b->dmabuf);
		else
			ret = vduse_shm_entry_pin(e, b->file);
		if (ret)
			goto free;
		cond_resched();
	}

	mutex_lock(&dev->shm_lock);
	ret = dev->shm_revoked ? -ENODEV : 0;
	list_for_each_entry(e, &entries, list) {
		if (ret)
			break;
		ret = vduse_shm_insert(shm, e);
		if (!ret)
			inserted++;
	}
	if (ret) {
		list_for_each_entry(e, &entries, list) {
			if (!inserted--)
				break;
			mtree_erase(&shm->entries, e->offset >> PAGE_SHIFT);
		}
	}
	mutex_unlock(&dev->shm_lock);
	if (!ret)
		goto unlock;
free:
	list_for_each_entry_safe(e, tmp, &entries, list) {
		vduse_shm_unreserve(dev, e);
		vduse_shm_entry_free(e);
		cond_resched();
	}
unlock:
	mutex_unlock(&dev->shm_map_lock);
	kvfree(ranges);
	return ret;
}

/*
 * Remove the entries, zap the driver's mappings of the range, and only then
 * release the folios. A fault that found an entry inserted its page before
 * the entry was removed, so the zap removes that page too. Holding
 * shm_map_lock throughout keeps another unmap of the range from returning
 * before the zap, and the file ranges from being mapped again before the
 * folios are released.
 */
static int vduse_shm_unmap(struct vduse_dev *dev,
			   const struct vduse_shm_unmap *unmap)
{
	struct vduse_shm *shm = vduse_find_shm(dev, unmap->id);
	unsigned long first, last, index;
	struct vduse_shm_entry *e, *tmp;
	LIST_HEAD(entries);
	int ret = 0;

	if (!shm || !is_mem_zero((const char *)unmap->padding,
				 sizeof(unmap->padding)) ||
	    !is_mem_zero((const char *)unmap->reserved,
			 sizeof(unmap->reserved)) ||
	    !vduse_shm_range_valid(shm, unmap->offset, unmap->size))
		return -EINVAL;

	first = unmap->offset >> PAGE_SHIFT;
	last = first + (unmap->size >> PAGE_SHIFT) - 1;

	mutex_lock(&dev->shm_map_lock);
	mutex_lock(&dev->shm_lock);
	index = first;
	mt_for_each(&shm->entries, e, index, last) {
		if (e->offset < unmap->offset ||
		    e->offset + e->size > unmap->offset + unmap->size) {
			ret = -EINVAL;
			break;
		}
		cond_resched();
	}
	if (!ret) {
		index = first;
		mt_for_each(&shm->entries, e, index, last) {
			list_add_tail(&e->list, &entries);
			cond_resched();
		}
		list_for_each_entry(e, &entries, list) {
			mtree_erase(&shm->entries, e->offset >> PAGE_SHIFT);
			cond_resched();
		}
	}
	mutex_unlock(&dev->shm_lock);

	if (!list_empty(&entries))
		vduse_shm_invalidate(dev, unmap->id, unmap->offset,
				     unmap->size);
	list_for_each_entry_safe(e, tmp, &entries, list) {
		vduse_shm_unreserve(dev, e);
		vduse_shm_entry_free(e);
		cond_resched();
	}
	mutex_unlock(&dev->shm_map_lock);
	return ret;
}

/*
 * Fail the fault requests that wait, which no device will answer, and make
 * later ones fail before they are queued.
 */
static void vduse_shm_fail_faults(struct vduse_dev *dev)
{
	struct vduse_dev_msg *msg, *tmp;
	struct list_head *lists[] = { &dev->send_list, &dev->recv_list };
	int i;

	spin_lock(&dev->msg_lock);
	dev->shm_faults_failed = true;
	for (i = 0; i < ARRAY_SIZE(lists); i++) {
		list_for_each_entry_safe(msg, tmp, lists[i], list) {
			if (msg->req.type != VDUSE_SHM_FAULT)
				continue;
			list_del(&msg->list);
			msg->resp.result = VDUSE_REQ_RESULT_FAILED;
			msg->completed = 1;
			wake_up(&msg->waitq);
		}
	}
	spin_unlock(&dev->msg_lock);
}

/*
 * Unmap every region and drop the backing files when the device's file is
 * closed. Later faults fail without a request.
 */
static void vduse_shm_revoke(struct vduse_dev *dev)
{
	struct vduse_shm_dmabuf *dmabufs[VDUSE_MAX_SHM_FILES];
	struct file *files[VDUSE_MAX_SHM_FILES];
	struct vduse_shm_entry *e, *tmp;
	unsigned long index;
	LIST_HEAD(entries);
	u32 i, nr_files;

	vduse_shm_fail_faults(dev);

	mutex_lock(&dev->shm_map_lock);
	mutex_lock(&dev->shm_lock);
	dev->shm_revoked = true;
	for (i = 0; i < dev->shm_num; i++) {
		index = 0;
		mt_for_each(&dev->shm[i].entries, e, index, ULONG_MAX) {
			list_add_tail(&e->list, &entries);
			cond_resched();
		}
		mtree_destroy(&dev->shm[i].entries);
	}
	nr_files = dev->shm_nr_files;
	for (i = 0; i < nr_files; i++) {
		files[i] = dev->shm_files[i].file;
		dmabufs[i] = dev->shm_files[i].dmabuf;
		mtree_destroy(&dev->shm_files[i].ranges);
	}
	dev->shm_nr_files = 0;
	mutex_unlock(&dev->shm_lock);

	for (i = 0; i < dev->shm_num; i++)
		vduse_shm_invalidate(dev, dev->shm[i].id, 0, dev->shm[i].size);
	list_for_each_entry_safe(e, tmp, &entries, list) {
		vduse_shm_entry_free(e);
		cond_resched();
	}
	mutex_unlock(&dev->shm_map_lock);

	/*
	 * Detaching takes a dma-buf's reservation, which VFIO holds while it
	 * waits for shm_map_lock.
	 */
	for (i = 0; i < nr_files; i++) {
		if (dmabufs[i]) {
			dma_buf_detach(dmabufs[i]->attach->dmabuf,
				       dmabufs[i]->attach);
			kfree(dmabufs[i]);
		} else {
			mapping_unmap_writable(files[i]->f_mapping);
		}
		fput(files[i]);
	}
}

static bool vduse_vdpa_get_shm_region(struct vdpa_device *vdpa, u8 id,
				      struct virtio_shm_region *region)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);
	struct vduse_shm *shm = vduse_find_shm(dev, id);

	if (!shm)
		return false;
	region->addr = 0;
	region->len = shm->size;
	region->no_phys = true;
	return true;
}

/*
 * Insert the page behind a mapped offset, under shm_lock, and return
 * whether it was mapped.
 */
static bool vduse_shm_insert_page(struct vduse_dev *dev, struct vduse_shm *shm,
				  u64 offset, struct vm_fault *vmf,
				  vm_fault_t *ret, bool *revoked)
{
	struct vduse_shm_entry *e;

	mutex_lock(&dev->shm_lock);
	e = mtree_load(&shm->entries, offset >> PAGE_SHIFT);
	if (e) {
		pgprot_t prot = vm_get_page_prot(vmf->vma->vm_flags);

		if (e->mmio)
			prot = pgprot_writecombine(prot);
		*ret = vmf_insert_pfn_prot(vmf->vma, vmf->address,
					   vduse_shm_entry_pfn(e, offset), prot);
	}
	*revoked = dev->shm_revoked;
	mutex_unlock(&dev->shm_lock);
	return e;
}

/*
 * Insert the page behind a mapped offset. An unmapped offset sends the
 * device a request while the fault's lock is dropped, and the fault is
 * retried. A retried fault that still finds the offset unmapped, as when
 * the device's memory moved again meanwhile, asks again while it holds its
 * lock, so that it sees the answer, at most VDUSE_SHM_FAULT_TRIES times. It
 * fails when the device refuses. A fault that cannot be retried fails on an
 * unmapped offset without a request. A fault under the VMA lock is retried
 * under mmap_lock first.
 */
static vm_fault_t vduse_vdpa_shm_fault(struct vdpa_device *vdpa, u8 id,
				       u64 offset, struct vm_fault *vmf)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);
	struct vduse_shm *shm = vduse_find_shm(dev, id);
	struct vm_area_struct *vma = vmf->vma;
	struct vduse_dev_msg msg = { 0 };
	vm_fault_t ret = VM_FAULT_SIGBUS;
	unsigned int tries;
	bool revoked;

	/*
	 * A private mapping could copy the pages, and a mapping that is not
	 * only VM_PFNMAP could pin them past an unmap.
	 */
	if (!shm || !PAGE_ALIGNED(offset) || offset >= shm->size ||
	    !(vma->vm_flags & VM_PFNMAP) || (vma->vm_flags & VM_MIXEDMAP) ||
	    is_cow_mapping(vma->vm_flags))
		return VM_FAULT_SIGBUS;

	if (vduse_shm_insert_page(dev, shm, offset, vmf, &ret, &revoked))
		return ret;

	if (revoked || !(vmf->flags & FAULT_FLAG_ALLOW_RETRY))
		return VM_FAULT_SIGBUS;
	if (vmf->flags & FAULT_FLAG_RETRY_NOWAIT)
		return VM_FAULT_RETRY;

	if (vmf->flags & FAULT_FLAG_VMA_LOCK) {
		release_fault_lock(vmf);
		return VM_FAULT_RETRY;
	}

	msg.req.type = VDUSE_SHM_FAULT;
	msg.req.shm_fault.id = id;
	msg.req.shm_fault.offset = offset;

	if (!(vmf->flags & FAULT_FLAG_TRIED)) {
		release_fault_lock(vmf);
		__vduse_dev_msg_sync(dev, &msg, false);
		return VM_FAULT_RETRY;
	}

	for (tries = 0; tries < VDUSE_SHM_FAULT_TRIES; tries++) {
		memset(&msg.resp, 0, sizeof(msg.resp));
		msg.completed = false;
		if (__vduse_dev_msg_sync(dev, &msg, false))
			return VM_FAULT_SIGBUS;
		if (vduse_shm_insert_page(dev, shm, offset, vmf, &ret,
					  &revoked))
			return ret;
		if (revoked)
			return VM_FAULT_SIGBUS;
	}
	return VM_FAULT_SIGBUS;
}

static void vduse_vdpa_set_shm_cb(struct vdpa_device *vdpa,
				  const struct vdpa_shm_callback *cb)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);

	down_write(&dev->shm_cb_sem);
	if (cb)
		dev->shm_cb = *cb;
	else
		memset(&dev->shm_cb, 0, sizeof(dev->shm_cb));
	up_write(&dev->shm_cb_sem);
}

/*
 * The reaper looks at dev->vdev under vduse_lock. No reference to the vDPA
 * device is dropped with vduse_lock held, so taking it here cannot deadlock.
 */
static void vduse_vdpa_free(struct vdpa_device *vdpa)
{
	struct vduse_dev *dev = vdpa_to_vduse(vdpa);

	mutex_lock(&vduse_lock);
	dev->vdev = NULL;
	/* The last reference to a dead device's vDPA device is gone. */
	if (dev->dead)
		mod_delayed_work(system_dfl_wq, &vduse_reap_work, 0);
	mutex_unlock(&vduse_lock);
}

static const struct vdpa_config_ops vduse_vdpa_config_ops = {
	.set_vq_address		= vduse_vdpa_set_vq_address,
	.kick_vq		= vduse_vdpa_kick_vq,
	.set_vq_cb		= vduse_vdpa_set_vq_cb,
	.set_vq_num             = vduse_vdpa_set_vq_num,
	.get_vq_size		= vduse_vdpa_get_vq_size,
	.get_vq_group		= vduse_get_vq_group,
	.set_vq_ready		= vduse_vdpa_set_vq_ready,
	.get_vq_ready		= vduse_vdpa_get_vq_ready,
	.set_vq_state		= vduse_vdpa_set_vq_state,
	.get_vq_state		= vduse_vdpa_get_vq_state,
	.get_vq_align		= vduse_vdpa_get_vq_align,
	.get_device_features	= vduse_vdpa_get_device_features,
	.set_driver_features	= vduse_vdpa_set_driver_features,
	.get_driver_features	= vduse_vdpa_get_driver_features,
	.set_config_cb		= vduse_vdpa_set_config_cb,
	.get_vq_num_max		= vduse_vdpa_get_vq_num_max,
	.get_device_id		= vduse_vdpa_get_device_id,
	.get_vendor_id		= vduse_vdpa_get_vendor_id,
	.get_status		= vduse_vdpa_get_status,
	.set_status		= vduse_vdpa_set_status,
	.get_config_size	= vduse_vdpa_get_config_size,
	.get_config		= vduse_vdpa_get_config,
	.set_config		= vduse_vdpa_set_config,
	.get_generation		= vduse_vdpa_get_generation,
	.set_vq_affinity	= vduse_vdpa_set_vq_affinity,
	.get_vq_affinity	= vduse_vdpa_get_vq_affinity,
	.reset			= vduse_vdpa_reset,
	.set_map		= vduse_vdpa_set_map,
	.set_group_asid		= vduse_set_group_asid,
	.get_vq_map		= vduse_get_vq_map,
	.get_shm_region		= vduse_vdpa_get_shm_region,
	.shm_fault		= vduse_vdpa_shm_fault,
	.set_shm_cb		= vduse_vdpa_set_shm_cb,
	.free			= vduse_vdpa_free,
};

static void vduse_dev_sync_single_for_device(union virtio_map token,
					     dma_addr_t dma_addr, size_t size,
					     enum dma_data_direction dir)
{
	struct vduse_iova_domain *domain;

	if (!token.group)
		return;

	guard(vq_group_as_read_lock)(token.group);
	domain = token.group->as->domain;
	vduse_domain_sync_single_for_device(domain, dma_addr, size, dir);
}

static void vduse_dev_sync_single_for_cpu(union virtio_map token,
					     dma_addr_t dma_addr, size_t size,
					     enum dma_data_direction dir)
{
	struct vduse_iova_domain *domain;

	if (!token.group)
		return;

	guard(vq_group_as_read_lock)(token.group);
	domain = token.group->as->domain;
	vduse_domain_sync_single_for_cpu(domain, dma_addr, size, dir);
}

static dma_addr_t vduse_dev_map_page(union virtio_map token, struct page *page,
				     unsigned long offset, size_t size,
				     enum dma_data_direction dir,
				     unsigned long attrs)
{
	struct vduse_iova_domain *domain;

	if (!token.group)
		return DMA_MAPPING_ERROR;

	guard(vq_group_as_read_lock)(token.group);
	domain = token.group->as->domain;
	return vduse_domain_map_page(domain, page, offset, size, dir, attrs);
}

static void vduse_dev_unmap_page(union virtio_map token, dma_addr_t dma_addr,
				 size_t size, enum dma_data_direction dir,
				 unsigned long attrs)
{
	struct vduse_iova_domain *domain;

	if (!token.group)
		return;

	guard(vq_group_as_read_lock)(token.group);
	domain = token.group->as->domain;
	vduse_domain_unmap_page(domain, dma_addr, size, dir, attrs);
}

static void *vduse_dev_alloc_coherent(union virtio_map token, size_t size,
				      dma_addr_t *dma_addr, gfp_t flag)
{
	void *addr;

	*dma_addr = DMA_MAPPING_ERROR;
	if (!token.group)
		return NULL;

	addr = alloc_pages_exact(size, flag | __GFP_ZERO);
	if (!addr)
		return NULL;

	{
		struct vduse_iova_domain *domain;

		guard(vq_group_as_read_lock)(token.group);
		domain = token.group->as->domain;
		*dma_addr = vduse_domain_alloc_coherent(domain, size, addr);
		if (*dma_addr == DMA_MAPPING_ERROR)
			goto err;
	}

	return addr;

err:
	free_pages_exact(addr, size);
	return NULL;
}

static void vduse_dev_free_coherent(union virtio_map token, size_t size,
				    void *vaddr, dma_addr_t dma_addr,
				    unsigned long attrs)
{
	if (!token.group)
		return;

	{
		struct vduse_iova_domain *domain;

		guard(vq_group_as_read_lock)(token.group);
		domain = token.group->as->domain;
		vduse_domain_free_coherent(domain, size, dma_addr, attrs);
	}

	free_pages_exact(vaddr, size);
}

static bool vduse_dev_need_sync(union virtio_map token, dma_addr_t dma_addr)
{
	if (!token.group)
		return false;

	guard(vq_group_as_read_lock)(token.group);
	return dma_addr < token.group->as->domain->bounce_size;
}

static int vduse_dev_mapping_error(union virtio_map token, dma_addr_t dma_addr)
{
	if (unlikely(dma_addr == DMA_MAPPING_ERROR))
		return -ENOMEM;
	return 0;
}

static size_t vduse_dev_max_mapping_size(union virtio_map token)
{
	if (!token.group)
		return 0;

	guard(vq_group_as_read_lock)(token.group);
	return token.group->as->domain->bounce_size;
}

static const struct virtio_map_ops vduse_map_ops = {
	.sync_single_for_device = vduse_dev_sync_single_for_device,
	.sync_single_for_cpu = vduse_dev_sync_single_for_cpu,
	.map_page = vduse_dev_map_page,
	.unmap_page = vduse_dev_unmap_page,
	.alloc = vduse_dev_alloc_coherent,
	.free = vduse_dev_free_coherent,
	.need_sync = vduse_dev_need_sync,
	.mapping_error = vduse_dev_mapping_error,
	.max_mapping_size = vduse_dev_max_mapping_size,
};

static unsigned int perm_to_file_flags(u8 perm)
{
	unsigned int flags = 0;

	switch (perm) {
	case VDUSE_ACCESS_WO:
		flags |= O_WRONLY;
		break;
	case VDUSE_ACCESS_RO:
		flags |= O_RDONLY;
		break;
	case VDUSE_ACCESS_RW:
		flags |= O_RDWR;
		break;
	default:
		WARN(1, "invalidate vhost IOTLB permission\n");
		break;
	}

	return flags;
}

static int vduse_kickfd_setup(struct vduse_dev *dev,
			struct vduse_vq_eventfd *eventfd)
{
	struct eventfd_ctx *ctx = NULL;
	struct vduse_virtqueue *vq;
	u32 index;

	if (eventfd->index >= dev->vq_num)
		return -EINVAL;

	index = array_index_nospec(eventfd->index, dev->vq_num);
	vq = dev->vqs[index];
	if (eventfd->fd >= 0) {
		ctx = eventfd_ctx_fdget(eventfd->fd);
		if (IS_ERR(ctx))
			return PTR_ERR(ctx);
	} else if (eventfd->fd != VDUSE_EVENTFD_DEASSIGN)
		return 0;

	spin_lock_irq(&vq->kick_lock);
	if (vq->kickfd)
		eventfd_ctx_put(vq->kickfd);
	vq->kickfd = ctx;
	if (vq->ready && vq->kicked && vq->kickfd) {
		eventfd_signal(vq->kickfd);
		vq->kicked = false;
	}
	spin_unlock_irq(&vq->kick_lock);

	return 0;
}

static bool vduse_dev_is_ready(struct vduse_dev *dev)
{
	int i;

	for (i = 0; i < dev->vq_num; i++)
		if (!dev->vqs[i]->num_max)
			return false;

	return true;
}

static void vduse_dev_irq_inject(struct work_struct *work)
{
	struct vduse_dev *dev = container_of(work, struct vduse_dev, inject);

	spin_lock_bh(&dev->irq_lock);
	if (dev->config_cb.callback)
		dev->config_cb.callback(dev->config_cb.private);
	spin_unlock_bh(&dev->irq_lock);
}

static void vduse_vq_irq_inject(struct work_struct *work)
{
	struct vduse_virtqueue *vq = container_of(work,
					struct vduse_virtqueue, inject);

	spin_lock_bh(&vq->irq_lock);
	if (vq->ready && vq->cb.callback)
		vq->cb.callback(vq->cb.private);
	spin_unlock_bh(&vq->irq_lock);
}

static bool vduse_vq_signal_irqfd(struct vduse_virtqueue *vq)
{
	bool signal = false;

	if (!vq->cb.trigger)
		return false;

	spin_lock_irq(&vq->irq_lock);
	if (vq->ready && vq->cb.trigger) {
		eventfd_signal(vq->cb.trigger);
		signal = true;
	}
	spin_unlock_irq(&vq->irq_lock);

	return signal;
}

static int vduse_dev_queue_irq_work(struct vduse_dev *dev,
				    struct work_struct *irq_work,
				    int irq_effective_cpu)
{
	int ret = -EINVAL;

	down_read(&dev->rwsem);
	if (!(dev->status & VIRTIO_CONFIG_S_DRIVER_OK))
		goto unlock;

	ret = 0;
	if (irq_effective_cpu == IRQ_UNBOUND)
		queue_work(vduse_irq_wq, irq_work);
	else
		queue_work_on(irq_effective_cpu,
			      vduse_irq_bound_wq, irq_work);
unlock:
	up_read(&dev->rwsem);

	return ret;
}

static int vduse_dev_dereg_umem(struct vduse_dev *dev, u32 asid,
				u64 iova, u64 size)
{
	int ret;

	mutex_lock(&dev->as[asid].mem_lock);
	ret = -ENOENT;
	if (!dev->as[asid].umem)
		goto unlock;

	ret = -EINVAL;
	if (!dev->as[asid].domain)
		goto unlock;

	if (dev->as[asid].umem->iova != iova ||
	    size != dev->as[asid].domain->bounce_size)
		goto unlock;

	vduse_domain_remove_user_bounce_pages(dev->as[asid].domain);
	unpin_user_pages_dirty_lock(dev->as[asid].umem->pages,
				    dev->as[asid].umem->npages, true);
	atomic64_sub(dev->as[asid].umem->npages, &dev->as[asid].umem->mm->pinned_vm);
	mmdrop(dev->as[asid].umem->mm);
	vfree(dev->as[asid].umem->pages);
	kfree(dev->as[asid].umem);
	dev->as[asid].umem = NULL;
	ret = 0;
unlock:
	mutex_unlock(&dev->as[asid].mem_lock);
	return ret;
}

static int vduse_dev_reg_umem(struct vduse_dev *dev,
			      u32 asid, u64 iova, u64 uaddr, u64 size)
{
	struct page **page_list = NULL;
	struct vduse_umem *umem = NULL;
	long pinned = 0;
	unsigned long npages, lock_limit;
	int ret;

	if (!dev->as[asid].domain || !dev->as[asid].domain->bounce_map ||
	    size != dev->as[asid].domain->bounce_size ||
	    iova != 0 || uaddr & ~PAGE_MASK)
		return -EINVAL;

	mutex_lock(&dev->as[asid].mem_lock);
	ret = -EEXIST;
	if (dev->as[asid].umem)
		goto unlock;

	ret = -ENOMEM;
	npages = size >> PAGE_SHIFT;
	page_list = __vmalloc(array_size(npages, sizeof(struct page *)),
			      GFP_KERNEL_ACCOUNT);
	umem = kzalloc_obj(*umem);
	if (!page_list || !umem)
		goto unlock;

	mmap_read_lock(current->mm);

	lock_limit = PFN_DOWN(rlimit(RLIMIT_MEMLOCK));
	if (npages + atomic64_read(&current->mm->pinned_vm) > lock_limit)
		goto out;

	pinned = pin_user_pages(uaddr, npages, FOLL_LONGTERM | FOLL_WRITE,
				page_list);
	if (pinned != npages) {
		ret = pinned < 0 ? pinned : -ENOMEM;
		goto out;
	}

	ret = vduse_domain_add_user_bounce_pages(dev->as[asid].domain,
						 page_list, pinned);
	if (ret)
		goto out;

	atomic64_add(npages, &current->mm->pinned_vm);

	umem->pages = page_list;
	umem->npages = pinned;
	umem->iova = iova;
	umem->mm = current->mm;
	mmgrab(current->mm);

	dev->as[asid].umem = umem;
out:
	if (ret && pinned > 0)
		unpin_user_pages(page_list, pinned);

	mmap_read_unlock(current->mm);
unlock:
	if (ret) {
		vfree(page_list);
		kfree(umem);
	}
	mutex_unlock(&dev->as[asid].mem_lock);
	return ret;
}

static void vduse_vq_update_effective_cpu(struct vduse_virtqueue *vq)
{
	unsigned int cpu;

	cpu = cpumask_next_and_wrap(vq->irq_effective_cpu, &vq->irq_affinity,
				    cpu_online_mask);
	if (cpu >= nr_cpu_ids)
		vq->irq_effective_cpu = IRQ_UNBOUND;
	else
		vq->irq_effective_cpu = cpu;
}

/*
 * Runs the queue's callback in the injecting thread if the thread is on one
 * of the queue's affinity CPUs when it injects, and otherwise queues the
 * injection work. The callback runs under irq_lock with bottom halves
 * disabled, as in the work. The softirqs it raises, such as the driver's
 * NAPI poll, run in the thread when it enables bottom halves after releasing
 * rwsem.
 */
static int vduse_vq_deliver_irq(struct vduse_dev *dev,
				struct vduse_virtqueue *vq)
{
	if (!inline_irq ||
	    !cpumask_test_cpu(raw_smp_processor_id(), &vq->irq_affinity)) {
		vduse_vq_update_effective_cpu(vq);
		return vduse_dev_queue_irq_work(dev, &vq->inject,
						vq->irq_effective_cpu);
	}

	down_read(&dev->rwsem);
	if (!(dev->status & VIRTIO_CONFIG_S_DRIVER_OK)) {
		up_read(&dev->rwsem);
		return -EINVAL;
	}
	local_bh_disable();
	spin_lock(&vq->irq_lock);
	if (vq->ready && vq->cb.callback)
		vq->cb.callback(vq->cb.private);
	spin_unlock(&vq->irq_lock);
	up_read(&dev->rwsem);
	local_bh_enable();

	return 0;
}

static int vduse_dev_iotlb_entry(struct vduse_dev *dev,
				 struct vduse_iotlb_entry_v2 *entry,
				 struct file **f, uint64_t *capability)
{
	u32 asid;
	int r = -EINVAL;
	struct vhost_iotlb_map *map;

	if (entry->start > entry->last || entry->asid >= dev->nas)
		return -EINVAL;

	asid = array_index_nospec(entry->asid, dev->nas);
	mutex_lock(&dev->domain_lock);

	if (!dev->as[asid].domain)
		goto out;

	spin_lock_bh(&dev->as[asid].domain->iotlb_lock);
	map = vhost_iotlb_itree_first(dev->as[asid].domain->iotlb,
				      entry->start, entry->last);
	if (map) {
		if (f) {
			const struct vdpa_map_file *map_file;

			map_file = (struct vdpa_map_file *)map->opaque;
			entry->offset = map_file->offset;
			*f = get_file(map_file->file);
		}
		entry->start = map->start;
		entry->last = map->last;
		entry->perm = map->perm;
		if (capability) {
			*capability = 0;

			if (dev->as[asid].domain->bounce_map && map->start == 0 &&
			    map->last == dev->as[asid].domain->bounce_size - 1)
				*capability |= VDUSE_IOVA_CAP_UMEM;
		}

		r = 0;
	}
	spin_unlock_bh(&dev->as[asid].domain->iotlb_lock);

out:
	mutex_unlock(&dev->domain_lock);
	return r;
}

static long vduse_dev_ioctl(struct file *file, unsigned int cmd,
			    unsigned long arg)
{
	struct vduse_dev *dev = file->private_data;
	void __user *argp = (void __user *)arg;
	int ret;

	if (unlikely(dev->broken))
		return -EPERM;

	switch (cmd) {
	case VDUSE_IOTLB_GET_FD:
	case VDUSE_IOTLB_GET_FD2: {
		struct vduse_iotlb_entry_v2 entry = {0};
		struct file *f = NULL;

		ret = -ENOIOCTLCMD;
		if (dev->api_version < VDUSE_API_VERSION_1 &&
		    cmd == VDUSE_IOTLB_GET_FD2)
			break;

		ret = -EFAULT;
		if (copy_from_user(&entry, argp, _IOC_SIZE(cmd)))
			break;

		ret = -EINVAL;
		if (!is_mem_zero((const char *)entry.reserved,
				 sizeof(entry.reserved)))
			break;

		ret = vduse_dev_iotlb_entry(dev, &entry, &f, NULL);
		if (ret)
			break;

		ret = -EINVAL;
		if (!f)
			break;

		ret = copy_to_user(argp, &entry, _IOC_SIZE(cmd));
		if (ret) {
			ret = -EFAULT;
			fput(f);
			break;
		}
		ret = receive_fd(f, NULL, perm_to_file_flags(entry.perm));
		fput(f);
		break;
	}
	case VDUSE_DEV_GET_FEATURES:
		/*
		 * Just mirror what driver wrote here.
		 * The driver is expected to check FEATURE_OK later.
		 */
		ret = put_user(dev->driver_features, (u64 __user *)argp);
		break;
	case VDUSE_DEV_SET_CONFIG: {
		struct vduse_config_data config;
		unsigned long size = offsetof(struct vduse_config_data,
					      buffer);

		/*
		 * The host mounts an ephemeral virtio-fs device by its tag,
		 * which its creator checked, and which must not change.
		 */
		ret = -EPERM;
		if ((dev->flags & VDUSE_DEV_F_EPHEMERAL) &&
		    dev->device_id == VIRTIO_ID_FS)
			break;

		ret = -EFAULT;
		if (copy_from_user(&config, argp, size))
			break;

		ret = -EINVAL;
		if (config.offset > dev->config_size ||
		    config.length == 0 ||
		    config.length > dev->config_size - config.offset)
			break;

		ret = -EFAULT;
		if (copy_from_user(dev->config + config.offset, argp + size,
				   config.length))
			break;

		ret = 0;
		break;
	}
	case VDUSE_DEV_INJECT_CONFIG_IRQ:
		ret = -EBUSY;
		if ((dev->flags & VDUSE_DEV_F_EPHEMERAL) &&
		    !__ratelimit(&dev->config_irq_rs))
			break;
		ret = vduse_dev_queue_irq_work(dev, &dev->inject, IRQ_UNBOUND);
		break;
	case VDUSE_VQ_SETUP: {
		struct vduse_vq_config config;
		bool was_ready;
		u32 index;

		ret = -EFAULT;
		if (copy_from_user(&config, argp, sizeof(config)))
			break;

		ret = -EINVAL;
		if (config.index >= dev->vq_num)
			break;

		if (dev->api_version < VDUSE_API_VERSION_1) {
			if (config.group)
				break;
		} else {
			if (config.group >= dev->ngroups)
				break;
			if (dev->status & VIRTIO_CONFIG_S_DRIVER_OK)
				break;
		}

		if (config.reserved1 ||
		    !is_mem_zero((const char *)config.reserved2,
				 sizeof(config.reserved2)))
			break;

		if ((dev->flags & VDUSE_DEV_F_EPHEMERAL) &&
		    (config.max_size < (dev->device_id == VIRTIO_ID_FS ?
					VDUSE_EPHEMERAL_FS_MIN_VQ_SIZE :
					VDUSE_EPHEMERAL_MIN_VQ_SIZE) ||
		     config.max_size > VDUSE_EPHEMERAL_MAX_VQ_SIZE))
			break;

		index = array_index_nospec(config.index, dev->vq_num);
		was_ready = vduse_dev_is_ready(dev);
		dev->vqs[index]->num_max = config.max_size;
		dev->vqs[index]->group = config.group;
		ret = 0;

		/*
		 * The add uevent comes before the device can be attached,
		 * which needs every queue set up, so a change uevent tells
		 * udev when it can.
		 */
		if (!was_ready && vduse_dev_is_ready(dev) &&
		    !xchg(&dev->ready_announced, true)) {
			char *envp[] = { "VDUSE_READY=1", NULL };

			kobject_uevent_env(&dev->dev->kobj, KOBJ_CHANGE, envp);
		}
		break;
	}
	case VDUSE_VQ_GET_INFO: {
		struct vduse_vq_info vq_info;
		struct vduse_virtqueue *vq;
		u32 index;

		ret = -EFAULT;
		if (copy_from_user(&vq_info, argp, sizeof(vq_info)))
			break;

		ret = -EINVAL;
		if (vq_info.index >= dev->vq_num)
			break;

		index = array_index_nospec(vq_info.index, dev->vq_num);
		vq = dev->vqs[index];
		vq_info.desc_addr = vq->desc_addr;
		vq_info.driver_addr = vq->driver_addr;
		vq_info.device_addr = vq->device_addr;
		vq_info.num = vq->num;

		if (dev->driver_features & BIT_ULL(VIRTIO_F_RING_PACKED)) {
			vq_info.packed.last_avail_counter =
				vq->state.packed.last_avail_counter;
			vq_info.packed.last_avail_idx =
				vq->state.packed.last_avail_idx;
			vq_info.packed.last_used_counter =
				vq->state.packed.last_used_counter;
			vq_info.packed.last_used_idx =
				vq->state.packed.last_used_idx;
		} else
			vq_info.split.avail_index =
				vq->state.split.avail_index;

		vq_info.ready = vq->ready;

		ret = -EFAULT;
		if (copy_to_user(argp, &vq_info, sizeof(vq_info)))
			break;

		ret = 0;
		break;
	}
	case VDUSE_VQ_SETUP_KICKFD: {
		struct vduse_vq_eventfd eventfd;

		ret = -EFAULT;
		if (copy_from_user(&eventfd, argp, sizeof(eventfd)))
			break;

		ret = vduse_kickfd_setup(dev, &eventfd);
		break;
	}
	case VDUSE_VQ_INJECT_IRQ: {
		u32 index;

		ret = -EFAULT;
		if (get_user(index, (u32 __user *)argp))
			break;

		ret = -EINVAL;
		if (index >= dev->vq_num)
			break;

		ret = 0;
		index = array_index_nospec(index, dev->vq_num);
		if (!vduse_vq_signal_irqfd(dev->vqs[index]))
			ret = vduse_vq_deliver_irq(dev, dev->vqs[index]);
		break;
	}
	case VDUSE_IOTLB_REG_UMEM: {
		struct vduse_iova_umem umem;
		u32 asid;

		ret = -EFAULT;
		if (copy_from_user(&umem, argp, sizeof(umem)))
			break;

		ret = -EINVAL;
		if (!is_mem_zero((const char *)umem.reserved,
				 sizeof(umem.reserved)) ||
		    (dev->api_version < VDUSE_API_VERSION_1 &&
		     umem.asid != 0) || umem.asid >= dev->nas)
			break;

		mutex_lock(&dev->domain_lock);
		asid = array_index_nospec(umem.asid, dev->nas);
		ret = vduse_dev_reg_umem(dev, asid, umem.iova,
					 umem.uaddr, umem.size);
		mutex_unlock(&dev->domain_lock);
		break;
	}
	case VDUSE_IOTLB_DEREG_UMEM: {
		struct vduse_iova_umem umem;
		u32 asid;

		ret = -EFAULT;
		if (copy_from_user(&umem, argp, sizeof(umem)))
			break;

		ret = -EINVAL;
		if (!is_mem_zero((const char *)umem.reserved,
				 sizeof(umem.reserved)) ||
		    (dev->api_version < VDUSE_API_VERSION_1 &&
		     umem.asid != 0) ||
		     umem.asid >= dev->nas)
			break;

		mutex_lock(&dev->domain_lock);
		asid = array_index_nospec(umem.asid, dev->nas);
		ret = vduse_dev_dereg_umem(dev, asid, umem.iova,
					   umem.size);
		mutex_unlock(&dev->domain_lock);
		break;
	}
	case VDUSE_IOTLB_GET_INFO: {
		struct vduse_iova_info info;
		struct vduse_iotlb_entry_v2 entry;

		ret = -EFAULT;
		if (copy_from_user(&info, argp, sizeof(info)))
			break;

		if (!is_mem_zero((const char *)info.reserved,
				 sizeof(info.reserved)))
			break;

		if (dev->api_version < VDUSE_API_VERSION_1) {
			if (info.asid)
				break;
		} else if (info.asid >= dev->nas)
			break;

		entry.start = info.start;
		entry.last = info.last;
		entry.asid = info.asid;
		ret = vduse_dev_iotlb_entry(dev, &entry, NULL,
					    &info.capability);
		if (ret < 0)
			break;

		info.start = entry.start;
		info.last = entry.last;
		info.asid = entry.asid;

		ret = -EFAULT;
		if (copy_to_user(argp, &info, sizeof(info)))
			break;

		ret = 0;
		break;
	}
	case VDUSE_SHM_SETUP: {
		struct vduse_shm_config config;

		ret = -ENOIOCTLCMD;
		if (dev->api_version < VDUSE_API_VERSION_2)
			break;
		ret = -EFAULT;
		if (copy_from_user(&config, argp, sizeof(config)))
			break;
		ret = vduse_shm_setup(dev, &config);
		break;
	}
	case VDUSE_SHM_REG_FILE: {
		struct vduse_shm_file sf;

		ret = -ENOIOCTLCMD;
		if (dev->api_version < VDUSE_API_VERSION_2)
			break;
		ret = -EFAULT;
		if (copy_from_user(&sf, argp, sizeof(sf)))
			break;
		ret = -EINVAL;
		if (!is_mem_zero((const char *)sf.reserved,
				 sizeof(sf.reserved)))
			break;
		ret = vduse_shm_reg_file(dev, sf.fd,
					 &((struct vduse_shm_file __user *)argp)->index);
		break;
	}
	case VDUSE_SHM_MAP: {
		struct vduse_shm_map map;

		ret = -ENOIOCTLCMD;
		if (dev->api_version < VDUSE_API_VERSION_2)
			break;
		ret = -EFAULT;
		if (copy_from_user(&map, argp, sizeof(map)))
			break;
		ret = vduse_shm_map(dev, &map);
		break;
	}
	case VDUSE_SHM_UNMAP: {
		struct vduse_shm_unmap unmap;

		ret = -ENOIOCTLCMD;
		if (dev->api_version < VDUSE_API_VERSION_2)
			break;
		ret = -EFAULT;
		if (copy_from_user(&unmap, argp, sizeof(unmap)))
			break;
		ret = vduse_shm_unmap(dev, &unmap);
		break;
	}
	default:
		ret = -ENOIOCTLCMD;
		break;
	}

	return ret;
}

#ifdef CONFIG_COMPAT_FOR_U64_ALIGNMENT
/*
 * i386 has different alignment constraints than x86_64,
 * so there are only 3 bytes of padding instead of 7.
 */
struct compat_vduse_iotlb_entry {
	compat_u64 offset;
	compat_u64 start;
	compat_u64 last;
	__u8 perm;
	__u8 padding[3];
};
#define COMPAT_VDUSE_IOTLB_GET_FD	_IOWR(VDUSE_BASE, 0x10, struct compat_vduse_iotlb_entry)

struct compat_vduse_vq_info {
	__u32 index;
	__u32 num;
	compat_u64 desc_addr;
	compat_u64 driver_addr;
	compat_u64 device_addr;
	union {
		struct vduse_vq_state_split split;
		struct vduse_vq_state_packed packed;
	};
	__u8 ready;
	__u8 padding[3];
};
#define COMPAT_VDUSE_VQ_GET_INFO	_IOWR(VDUSE_BASE, 0x15, struct compat_vduse_vq_info)

static long vduse_dev_compat_ioctl(struct file *file, unsigned int cmd,
				   unsigned long arg)
{
	struct vduse_dev *dev = file->private_data;
	void __user *argp = (void __user *)arg;
	int ret;

	if (unlikely(dev->broken))
		return -EPERM;

	switch (cmd) {
	case COMPAT_VDUSE_IOTLB_GET_FD: {
		struct vduse_iotlb_entry_v2 entry = {0};
		struct file *f = NULL;

		ret = -EFAULT;
		if (copy_from_user(&entry, argp, _IOC_SIZE(cmd)))
			break;

		ret = vduse_dev_iotlb_entry(dev, &entry, &f, NULL);
		if (ret)
			break;

		ret = -EINVAL;
		if (!f)
			break;

		ret = copy_to_user(argp, &entry, _IOC_SIZE(cmd));
		if (ret) {
			ret = -EFAULT;
			fput(f);
			break;
		}
		ret = receive_fd(f, NULL, perm_to_file_flags(entry.perm));
		fput(f);
		break;
	}
	case COMPAT_VDUSE_VQ_GET_INFO: {
		struct vduse_vq_info vq_info = {};
		struct vduse_virtqueue *vq;
		u32 index;

		ret = -EFAULT;
		if (copy_from_user(&vq_info, argp,
				   sizeof(struct compat_vduse_vq_info)))
			break;

		ret = -EINVAL;
		if (vq_info.index >= dev->vq_num)
			break;

		index = array_index_nospec(vq_info.index, dev->vq_num);
		vq = dev->vqs[index];
		vq_info.desc_addr = vq->desc_addr;
		vq_info.driver_addr = vq->driver_addr;
		vq_info.device_addr = vq->device_addr;
		vq_info.num = vq->num;

		if (dev->driver_features & BIT_ULL(VIRTIO_F_RING_PACKED)) {
			vq_info.packed.last_avail_counter =
				vq->state.packed.last_avail_counter;
			vq_info.packed.last_avail_idx =
				vq->state.packed.last_avail_idx;
			vq_info.packed.last_used_counter =
				vq->state.packed.last_used_counter;
			vq_info.packed.last_used_idx =
				vq->state.packed.last_used_idx;
		} else
			vq_info.split.avail_index =
				vq->state.split.avail_index;

		vq_info.ready = vq->ready;

		ret = -EFAULT;
		if (copy_to_user(argp, &vq_info,
		    sizeof(struct compat_vduse_vq_info)))
			break;

		ret = 0;
		break;
	}
	default:
		ret = -ENOIOCTLCMD;
		break;
	}

	return vduse_dev_ioctl(file, cmd, (unsigned long)compat_ptr(arg));
}
#else
#define vduse_dev_compat_ioctl compat_ptr_ioctl
#endif

static int vduse_dev_release(struct inode *inode, struct file *file)
{
	struct vduse_dev *dev = file->private_data;
	/* Once dev is unlocked below, the reaper or a destroy may free it. */
	bool ephemeral = dev->flags & VDUSE_DEV_F_EPHEMERAL;

	vduse_shm_revoke(dev);

	mutex_lock(&dev->domain_lock);
	for (int i = 0; i < dev->nas; i++)
		if (dev->as[i].domain)
			vduse_dev_dereg_umem(dev, i, 0,
					     dev->as[i].domain->bounce_size);
	mutex_unlock(&dev->domain_lock);
	spin_lock(&dev->msg_lock);
	if (ephemeral) {
		/* Nobody can answer the messages any more. */
		vduse_dev_broken(dev);
	} else {
		/* Make sure the inflight messages can be processed after reconnection. */
		list_splice_init(&dev->recv_list, &dev->send_list);
	}
	spin_unlock(&dev->msg_lock);

	/* The reaper and vdpa_dev_add() check dead under vduse_lock. */
	mutex_lock(&vduse_lock);
	mutex_lock(&dev->lock);
	dev->connected = false;
	if (ephemeral)
		vduse_dev_kill(dev);
	mutex_unlock(&dev->lock);
	mutex_unlock(&vduse_lock);

	if (ephemeral)
		mod_delayed_work(system_dfl_wq, &vduse_reap_work, 0);

	return 0;
}

static int vduse_dev_open(struct inode *inode, struct file *file)
{
	int ret = -EBUSY;
	struct vduse_dev *dev;

	mutex_lock(&vduse_lock);
	dev = idr_find(&vduse_idr, iminor(inode));
	if (!dev) {
		mutex_unlock(&vduse_lock);
		return -ENODEV;
	}

	mutex_lock(&dev->lock);
	if (dev->dead) {
		ret = -ENODEV;
		goto unlock;
	}
	if (dev->connected)
		goto unlock;

	ret = 0;
	dev->connected = true;
	dev->opened = true;
	file->private_data = dev;
unlock:
	mutex_unlock(&dev->lock);
	mutex_unlock(&vduse_lock);

	return ret;
}

static const struct file_operations vduse_dev_fops = {
	.owner		= THIS_MODULE,
	.open		= vduse_dev_open,
	.release	= vduse_dev_release,
	.read_iter	= vduse_dev_read_iter,
	.write_iter	= vduse_dev_write_iter,
	.poll		= vduse_dev_poll,
	.unlocked_ioctl	= vduse_dev_ioctl,
	.compat_ioctl	= vduse_dev_compat_ioctl,
	.llseek		= noop_llseek,
};

static ssize_t irq_cb_affinity_show(struct vduse_virtqueue *vq, char *buf)
{
	return sprintf(buf, "%*pb\n", cpumask_pr_args(&vq->irq_affinity));
}

static ssize_t irq_cb_affinity_store(struct vduse_virtqueue *vq,
				     const char *buf, size_t count)
{
	cpumask_var_t new_value;
	int ret;

	if (!zalloc_cpumask_var(&new_value, GFP_KERNEL))
		return -ENOMEM;

	ret = cpumask_parse(buf, new_value);
	if (ret)
		goto free_mask;

	ret = -EINVAL;
	if (!cpumask_intersects(new_value, cpu_online_mask))
		goto free_mask;

	cpumask_copy(&vq->irq_affinity, new_value);
	ret = count;
free_mask:
	free_cpumask_var(new_value);
	return ret;
}

struct vq_sysfs_entry {
	struct attribute attr;
	ssize_t (*show)(struct vduse_virtqueue *vq, char *buf);
	ssize_t (*store)(struct vduse_virtqueue *vq, const char *buf,
			 size_t count);
};

static struct vq_sysfs_entry irq_cb_affinity_attr = __ATTR_RW(irq_cb_affinity);

static struct attribute *vq_attrs[] = {
	&irq_cb_affinity_attr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(vq);

static ssize_t vq_attr_show(struct kobject *kobj, struct attribute *attr,
			    char *buf)
{
	struct vduse_virtqueue *vq = container_of(kobj,
					struct vduse_virtqueue, kobj);
	struct vq_sysfs_entry *entry = container_of(attr,
					struct vq_sysfs_entry, attr);

	if (!entry->show)
		return -EIO;

	return entry->show(vq, buf);
}

static ssize_t vq_attr_store(struct kobject *kobj, struct attribute *attr,
			     const char *buf, size_t count)
{
	struct vduse_virtqueue *vq = container_of(kobj,
					struct vduse_virtqueue, kobj);
	struct vq_sysfs_entry *entry = container_of(attr,
					struct vq_sysfs_entry, attr);

	if (!entry->store)
		return -EIO;

	return entry->store(vq, buf, count);
}

static const struct sysfs_ops vq_sysfs_ops = {
	.show = vq_attr_show,
	.store = vq_attr_store,
};

static void vq_release(struct kobject *kobj)
{
	struct vduse_virtqueue *vq = container_of(kobj,
					struct vduse_virtqueue, kobj);
	kfree(vq);
}

static const struct kobj_type vq_type = {
	.release	= vq_release,
	.sysfs_ops	= &vq_sysfs_ops,
	.default_groups	= vq_groups,
};

static char *vduse_devnode(const struct device *dev, umode_t *mode)
{
	return kasprintf(GFP_KERNEL, "vduse/%s", dev_name(dev));
}

static const struct class vduse_class = {
	.name = "vduse",
	.devnode = vduse_devnode,
};

static void vduse_dev_deinit_vqs(struct vduse_dev *dev)
{
	int i;

	if (!dev->vqs)
		return;

	for (i = 0; i < dev->vq_num; i++)
		kobject_put(&dev->vqs[i]->kobj);
	kfree(dev->vqs);
}

static int vduse_dev_init_vqs(struct vduse_dev *dev, u32 vq_align, u32 vq_num)
{
	int ret, i;

	dev->vq_align = vq_align;
	dev->vq_num = vq_num;
	dev->vqs = kzalloc_objs(*dev->vqs, dev->vq_num);
	if (!dev->vqs)
		return -ENOMEM;

	for (i = 0; i < vq_num; i++) {
		dev->vqs[i] = kzalloc_obj(*dev->vqs[i]);
		if (!dev->vqs[i]) {
			ret = -ENOMEM;
			goto err;
		}

		dev->vqs[i]->index = i;
		dev->vqs[i]->irq_effective_cpu = IRQ_UNBOUND;
		INIT_WORK(&dev->vqs[i]->inject, vduse_vq_irq_inject);
		INIT_WORK(&dev->vqs[i]->kick, vduse_vq_kick_work);
		spin_lock_init(&dev->vqs[i]->kick_lock);
		spin_lock_init(&dev->vqs[i]->irq_lock);
		cpumask_setall(&dev->vqs[i]->irq_affinity);

		kobject_init(&dev->vqs[i]->kobj, &vq_type);
		ret = kobject_add(&dev->vqs[i]->kobj,
				  &dev->dev->kobj, "vq%d", i);
		if (ret) {
			kfree(dev->vqs[i]);
			goto err;
		}
	}

	return 0;
err:
	while (i--)
		kobject_put(&dev->vqs[i]->kobj);
	kfree(dev->vqs);
	dev->vqs = NULL;
	return ret;
}

static struct vduse_dev *vduse_dev_create(void)
{
	struct vduse_dev *dev = kzalloc_obj(*dev);

	if (!dev)
		return NULL;

	mutex_init(&dev->lock);
	mutex_init(&dev->domain_lock);
	spin_lock_init(&dev->msg_lock);
	INIT_LIST_HEAD(&dev->send_list);
	INIT_LIST_HEAD(&dev->recv_list);
	spin_lock_init(&dev->irq_lock);
	init_rwsem(&dev->rwsem);
	mutex_init(&dev->shm_map_lock);
	mutex_init(&dev->shm_lock);
	init_rwsem(&dev->shm_cb_sem);

	INIT_WORK(&dev->inject, vduse_dev_irq_inject);
	init_waitqueue_head(&dev->waitq);

	return dev;
}

static void vduse_dev_destroy(struct vduse_dev *dev)
{
	kfree(dev);
}

static struct vduse_dev *vduse_find_dev(const char *name)
{
	struct vduse_dev *dev;
	int id;

	idr_for_each_entry(&vduse_idr, dev, id)
		if (!strcmp(dev->name, name))
			return dev;

	return NULL;
}

static int vduse_destroy_dev(char *name)
{
	struct vduse_dev *dev = vduse_find_dev(name);

	if (!dev)
		return -EINVAL;

	mutex_lock(&dev->lock);
	if (dev->vdev || dev->connected) {
		mutex_unlock(&dev->lock);
		return -EBUSY;
	}
	dev->connected = true;
	mutex_unlock(&dev->lock);

	vduse_dev_reset(dev);
	device_destroy(&vduse_class, MKDEV(MAJOR(vduse_major), dev->minor));
	idr_remove(&vduse_idr, dev->minor);
	if (dev->counted)
		nr_ephemeral--;
	if (dev->dead)
		nr_dead--;
	kvfree(dev->config);
	vduse_dev_deinit_vqs(dev);
	for (int i = 0; i < dev->nas; i++) {
		if (dev->as[i].domain)
			vduse_domain_destroy(dev->as[i].domain);
	}
	kfree(dev->as);
	kfree(dev->name);
	kfree(dev->groups);
	for (int i = 0; i < dev->shm_num; i++)
		mtree_destroy(&dev->shm[i].entries);
	vduse_dev_destroy(dev);
	module_put(THIS_MODULE);

	return 0;
}

static bool device_is_allowed(u32 device_id)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(allowed_device_id); i++)
		if (allowed_device_id[i] == device_id)
			return true;

	return false;
}

static bool features_is_valid(struct vduse_dev_config *config)
{
	if (!(config->features & BIT_ULL(VIRTIO_F_ACCESS_PLATFORM)))
		return false;

	/* Now we only support read-only configuration space */
	if ((config->device_id == VIRTIO_ID_BLOCK) &&
			(config->features & BIT_ULL(VIRTIO_BLK_F_CONFIG_WCE)))
		return false;
	else if ((config->device_id == VIRTIO_ID_NET) &&
			(config->features & BIT_ULL(VIRTIO_NET_F_CTRL_VQ)))
		return false;

	if ((config->device_id == VIRTIO_ID_NET) &&
			!(config->features & BIT_ULL(VIRTIO_F_VERSION_1)))
		return false;

	return true;
}

/*
 * An ephemeral device offers only the device features whose configuration
 * its host driver parses the least of. A block device leaves out the
 * geometry, topology, discard, zoned and multiqueue features, and the
 * segment size limit, which the block layer warns about when it is too
 * small, and a file system device leaves out the notification queue.
 */
static bool ephemeral_features_valid(struct vduse_dev_config *config)
{
	u64 allowed;

	switch (config->device_id) {
	case VIRTIO_ID_INPUT:
	case VIRTIO_ID_FS:
		allowed = 0;
		break;
	case VIRTIO_ID_BLOCK:
		allowed = BIT_ULL(VIRTIO_BLK_F_SEG_MAX) |
			  BIT_ULL(VIRTIO_BLK_F_RO) |
			  BIT_ULL(VIRTIO_BLK_F_BLK_SIZE) |
			  BIT_ULL(VIRTIO_BLK_F_FLUSH);
		break;
	default:
		return false;
	}
	return !(config->features & VDUSE_DEVICE_FEATURES & ~allowed);
}

static bool vduse_validate_config(struct vduse_dev_config *config,
				  u64 api_version)
{
	if (!is_mem_zero((const char *)config->reserved,
			 sizeof(config->reserved)))
		return false;

	if (api_version < VDUSE_API_VERSION_1 &&
	    (config->ngroups || config->nas))
		return false;

	if (config->flags & ~VDUSE_DEV_F_EPHEMERAL ||
	    (api_version < VDUSE_API_VERSION_2 && config->flags))
		return false;

	/*
	 * An input device must disappear with its creator, so that a key it
	 * holds down is released. Only an input, block or file system device
	 * may be ephemeral, and its creator needs CAP_SYS_ADMIN, so that
	 * unprivileged creators cannot take the max_ephemeral slots.
	 */
	if (config->device_id == VIRTIO_ID_INPUT &&
	    !(config->flags & VDUSE_DEV_F_EPHEMERAL))
		return false;
	if ((config->flags & VDUSE_DEV_F_EPHEMERAL) &&
	    !ephemeral_features_valid(config))
		return false;

	if (api_version >= VDUSE_API_VERSION_1) {
		if (!config->ngroups || config->ngroups > VDUSE_DEV_MAX_GROUPS)
			return false;

		if (!config->nas || config->nas > VDUSE_DEV_MAX_AS)
			return false;
	}

	if (config->vq_align > PAGE_SIZE)
		return false;

	if (config->config_size > PAGE_SIZE)
		return false;

	if (config->vq_num > 0xffff)
		return false;

	if (!config->name[0])
		return false;

	if (!device_is_allowed(config->device_id))
		return false;

	if (!features_is_valid(config))
		return false;

	return true;
}

static ssize_t msg_timeout_show(struct device *device,
				struct device_attribute *attr, char *buf)
{
	struct vduse_dev *dev = dev_get_drvdata(device);

	return sysfs_emit(buf, "%u\n", dev->msg_timeout);
}

static ssize_t msg_timeout_store(struct device *device,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct vduse_dev *dev = dev_get_drvdata(device);
	int ret;

	ret = kstrtouint(buf, 10, &dev->msg_timeout);
	if (ret < 0)
		return ret;

	return count;
}

static DEVICE_ATTR_RW(msg_timeout);

static ssize_t bounce_size_show(struct device *device,
				struct device_attribute *attr, char *buf)
{
	struct vduse_dev *dev = dev_get_drvdata(device);

	return sysfs_emit(buf, "%u\n", dev->bounce_size);
}

static ssize_t bounce_size_store(struct device *device,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct vduse_dev *dev = dev_get_drvdata(device);
	unsigned int bounce_size;
	int ret;

	ret = -EPERM;
	mutex_lock(&dev->domain_lock);
	/* Assuming that if the first domain is allocated, all are allocated */
	if (dev->as[0].domain)
		goto unlock;

	ret = kstrtouint(buf, 10, &bounce_size);
	if (ret < 0)
		goto unlock;

	ret = -EINVAL;
	if (bounce_size > VDUSE_MAX_BOUNCE_SIZE ||
	    bounce_size < VDUSE_MIN_BOUNCE_SIZE)
		goto unlock;

	dev->bounce_size = bounce_size & PAGE_MASK;
	ret = count;
unlock:
	mutex_unlock(&dev->domain_lock);
	return ret;
}

static DEVICE_ATTR_RW(bounce_size);

/*
 * The device type and whether the device is ephemeral, so that a udev rule
 * can check what it attaches. The name says nothing reliable, since the
 * creator chooses it.
 */
static ssize_t device_id_show(struct device *device,
			      struct device_attribute *attr, char *buf)
{
	struct vduse_dev *dev = dev_get_drvdata(device);

	return sysfs_emit(buf, "%u\n", dev->device_id);
}

static DEVICE_ATTR_RO(device_id);

static ssize_t ephemeral_show(struct device *device,
			      struct device_attribute *attr, char *buf)
{
	struct vduse_dev *dev = dev_get_drvdata(device);

	return sysfs_emit(buf, "%d\n", !!(dev->flags & VDUSE_DEV_F_EPHEMERAL));
}

static DEVICE_ATTR_RO(ephemeral);

static struct attribute *vduse_dev_attrs[] = {
	&dev_attr_msg_timeout.attr,
	&dev_attr_bounce_size.attr,
	&dev_attr_device_id.attr,
	&dev_attr_ephemeral.attr,
	NULL
};

ATTRIBUTE_GROUPS(vduse_dev);

static int vduse_create_dev(struct file *file, struct vduse_dev_config *config,
			    void *config_buf, u64 api_version)
{
	int ret;
	struct vduse_dev *dev;

	ret = -EPERM;
	/*
	 * An input device types into the host's session, as /dev/uinput
	 * does, which only root may open, and an ephemeral device takes one
	 * of the max_ephemeral slots. The creator is the process that opened
	 * the control device, so that a launcher that opens it as root can
	 * hand it to an unprivileged creator.
	 */
	if ((config->device_id == VIRTIO_ID_INPUT ||
	     (config->flags & VDUSE_DEV_F_EPHEMERAL)) &&
	    !file_ns_capable(file, &init_user_ns, CAP_SYS_ADMIN))
		goto err;
	if ((config->device_id == VIRTIO_ID_NET ||
	     config->device_id == VIRTIO_ID_MAC80211_WLAN) &&
	    !capable(CAP_NET_ADMIN))
		goto err;
	if ((config->device_id == VIRTIO_ID_GPU) && !capable(CAP_SYS_ADMIN))
		goto err;

	ret = -EEXIST;
	if (vduse_find_dev(config->name))
		goto err;

	ret = -ENOSPC;
	if ((config->flags & VDUSE_DEV_F_EPHEMERAL) &&
	    (nr_ephemeral >= max_ephemeral || nr_dead >= 4 * max_ephemeral))
		goto err;

	ret = -ENOMEM;
	dev = vduse_dev_create();
	if (!dev)
		goto err;

	dev->api_version = api_version;
	dev->flags = config->flags;
	dev->creator = file->private_data;
	dev->device_features = config->features;
	dev->device_id = config->device_id;
	dev->vendor_id = config->vendor_id;

	dev->nas = (dev->api_version < VDUSE_API_VERSION_1) ? 1 : config->nas;
	dev->as = kzalloc_objs(dev->as[0], dev->nas);
	if (!dev->as)
		goto err_as;
	for (int i = 0; i < dev->nas; i++)
		mutex_init(&dev->as[i].mem_lock);

	dev->ngroups = (dev->api_version < VDUSE_API_VERSION_1)
		       ? 1
		       : config->ngroups;
	dev->groups = kzalloc_objs(dev->groups[0], dev->ngroups);
	if (!dev->groups)
		goto err_vq_groups;
	for (u32 i = 0; i < dev->ngroups; ++i) {
		dev->groups[i].dev = dev;
		rwlock_init(&dev->groups[i].as_lock);
		dev->groups[i].as = &dev->as[0];
	}

	dev->name = kstrdup(config->name, GFP_KERNEL);
	if (!dev->name)
		goto err_str;

	dev->bounce_size = VDUSE_BOUNCE_SIZE;
	dev->config = config_buf;
	dev->config_size = config->config_size;

	ret = idr_alloc(&vduse_idr, dev, 1, VDUSE_DEV_MAX, GFP_KERNEL);
	if (ret < 0)
		goto err_idr;

	dev->minor = ret;
	/*
	 * An ephemeral device serves a driver that a user waits on, such as
	 * a keyboard's, and its creator can always make it again.
	 */
	dev->msg_timeout = (config->flags & VDUSE_DEV_F_EPHEMERAL) ?
			   VDUSE_EPHEMERAL_MSG_TIMEOUT : VDUSE_MSG_DEFAULT_TIMEOUT;
	ratelimit_state_init(&dev->config_irq_rs, HZ,
			     VDUSE_EPHEMERAL_CONFIG_IRQS);
	ratelimit_set_flags(&dev->config_irq_rs, RATELIMIT_MSG_ON_RELEASE);
	dev->dev = device_create_with_groups(&vduse_class, NULL,
				MKDEV(MAJOR(vduse_major), dev->minor),
				dev, vduse_dev_groups, "%s", config->name);
	if (IS_ERR(dev->dev)) {
		ret = PTR_ERR(dev->dev);
		goto err_dev;
	}

	ret = vduse_dev_init_vqs(dev, config->vq_align, config->vq_num);
	if (ret)
		goto err_vqs;

	if (dev->flags & VDUSE_DEV_F_EPHEMERAL) {
		nr_ephemeral++;
		dev->counted = true;
	}
	__module_get(THIS_MODULE);

	return 0;
err_vqs:
	device_destroy(&vduse_class, MKDEV(MAJOR(vduse_major), dev->minor));
err_dev:
	idr_remove(&vduse_idr, dev->minor);
err_idr:
	kfree(dev->name);
err_str:
	kfree(dev->groups);
err_vq_groups:
	kfree(dev->as);
err_as:
	vduse_dev_destroy(dev);
err:
	return ret;
}

static long vduse_ioctl(struct file *file, unsigned int cmd,
			unsigned long arg)
{
	int ret;
	void __user *argp = (void __user *)arg;
	struct vduse_control *control = file->private_data;

	mutex_lock(&vduse_lock);
	switch (cmd) {
	case VDUSE_GET_API_VERSION:
		if (control->api_version == VDUSE_API_VERSION_NOT_ASKED)
			control->api_version = VDUSE_API_VERSION_2;
		ret = put_user(control->api_version, (u64 __user *)argp);
		break;
	case VDUSE_SET_API_VERSION: {
		u64 api_version;

		ret = -EFAULT;
		if (get_user(api_version, (u64 __user *)argp))
			break;

		ret = -EINVAL;
		if (api_version > VDUSE_API_VERSION_2)
			break;

		ret = 0;
		control->api_version = api_version;
		break;
	}
	case VDUSE_CREATE_DEV: {
		struct vduse_dev_config config;
		unsigned long size = offsetof(struct vduse_dev_config, config);
		void *buf;

		ret = -EFAULT;
		if (copy_from_user(&config, argp, size))
			break;

		ret = -EINVAL;
		if (control->api_version == VDUSE_API_VERSION_NOT_ASKED)
			control->api_version = VDUSE_API_VERSION;
		if (!vduse_validate_config(&config, control->api_version))
			break;

		buf = vmemdup_user(argp + size, config.config_size);
		if (IS_ERR(buf)) {
			ret = PTR_ERR(buf);
			break;
		}
		config.name[VDUSE_NAME_MAX - 1] = '\0';
		ret = vduse_create_dev(file, &config, buf, control->api_version);
		if (ret)
			kvfree(buf);
		break;
	}
	case VDUSE_DESTROY_DEV: {
		char name[VDUSE_NAME_MAX];

		ret = -EFAULT;
		if (copy_from_user(name, argp, VDUSE_NAME_MAX))
			break;

		name[VDUSE_NAME_MAX - 1] = '\0';
		ret = vduse_destroy_dev(name);
		break;
	}
	default:
		ret = -EINVAL;
		break;
	}
	mutex_unlock(&vduse_lock);

	return ret;
}

static int vduse_release(struct inode *inode, struct file *file)
{
	struct vduse_control *control = file->private_data;
	struct vduse_dev *dev;
	bool reap = false;
	int id;

	/*
	 * An ephemeral device is removed when its file is released, which
	 * never happens to one that was never opened, so such a device goes
	 * with its creator.
	 */
	mutex_lock(&vduse_lock);
	idr_for_each_entry(&vduse_idr, dev, id) {
		if (dev->creator != control)
			continue;
		dev->creator = NULL;
		mutex_lock(&dev->lock);
		if ((dev->flags & VDUSE_DEV_F_EPHEMERAL) && !dev->opened &&
		    !dev->connected) {
			spin_lock(&dev->msg_lock);
			vduse_dev_broken(dev);
			spin_unlock(&dev->msg_lock);
			vduse_dev_kill(dev);
			reap = true;
		}
		mutex_unlock(&dev->lock);
	}
	mutex_unlock(&vduse_lock);
	if (reap)
		mod_delayed_work(system_dfl_wq, &vduse_reap_work, 0);

	kfree(control);
	return 0;
}

static int vduse_open(struct inode *inode, struct file *file)
{
	struct vduse_control *control;

	control = kmalloc_obj(struct vduse_control);
	if (!control)
		return -ENOMEM;

	control->api_version = VDUSE_API_VERSION_NOT_ASKED;
	file->private_data = control;

	return 0;
}

static const struct file_operations vduse_ctrl_fops = {
	.owner		= THIS_MODULE,
	.open		= vduse_open,
	.release	= vduse_release,
	.unlocked_ioctl	= vduse_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
	.llseek		= noop_llseek,
};

struct vduse_mgmt_dev {
	struct vdpa_mgmt_dev mgmt_dev;
	struct device dev;
};

static struct vduse_mgmt_dev *vduse_mgmt;

static int vduse_dev_init_vdpa(struct vduse_dev *dev, const char *name)
{
	struct vduse_vdpa *vdev;

	if (dev->vdev)
		return -EEXIST;

	vdev = vdpa_alloc_device(struct vduse_vdpa, vdpa, dev->dev,
				 &vduse_vdpa_config_ops, &vduse_map_ops,
				 dev->ngroups, dev->nas, name, true);
	if (IS_ERR(vdev))
		return PTR_ERR(vdev);

	dev->vdev = vdev;
	vdev->dev = dev;
	vdev->vdpa.mdev = &vduse_mgmt->mgmt_dev;

	return 0;
}

static int vdpa_dev_add(struct vdpa_mgmt_dev *mdev, const char *name,
			const struct vdpa_dev_set_config *config)
{
	struct vduse_dev *dev;
	size_t domain_bounce_size;
	int ret, i;

	mutex_lock(&vduse_lock);
	dev = vduse_find_dev(name);
	if (!dev || dev->dead || !vduse_dev_is_ready(dev)) {
		mutex_unlock(&vduse_lock);
		return -EINVAL;
	}
	ret = vduse_dev_init_vdpa(dev, name);
	mutex_unlock(&vduse_lock);
	if (ret)
		return ret;

	mutex_lock(&dev->domain_lock);
	ret = 0;

	domain_bounce_size = dev->bounce_size / dev->nas;
	for (i = 0; i < dev->nas; ++i) {
		dev->as[i].domain = vduse_domain_create(VDUSE_IOVA_SIZE - 1,
							domain_bounce_size);
		if (!dev->as[i].domain) {
			ret = -ENOMEM;
			goto err;
		}
	}

	mutex_unlock(&dev->domain_lock);

	ret = _vdpa_register_device(&dev->vdev->vdpa, dev->vq_num);
	if (ret)
		goto err_register;

	mutex_lock(&vduse_lock);
	dev->vdev->registered = true;
	/* A device that died while it registered waits for the reaper. */
	if (dev->dead)
		mod_delayed_work(system_dfl_wq, &vduse_reap_work, 0);
	mutex_unlock(&vduse_lock);

	return 0;

err_register:
	mutex_lock(&dev->domain_lock);

err:
	for (int j = 0; j < i; j++) {
		if (dev->as[j].domain) {
			vduse_domain_destroy(dev->as[j].domain);
			dev->as[j].domain = NULL;
		}
	}
	mutex_unlock(&dev->domain_lock);

	put_device(&dev->vdev->vdpa.dev);

	return ret;
}

static void vdpa_dev_del(struct vdpa_mgmt_dev *mdev, struct vdpa_device *dev)
{
	struct vduse_vdpa *vdev = container_of(dev, struct vduse_vdpa, vdpa);
	bool unregistered;

	/* The reaper may already be unregistering the device. */
	mutex_lock(&vduse_lock);
	unregistered = vdev->unregistered;
	vdev->unregistered = true;
	mutex_unlock(&vduse_lock);

	if (!unregistered)
		_vdpa_unregister_device(dev);
}

/*
 * Remove the ephemeral devices whose files were released: take each off the
 * vDPA bus, then destroy it. The vDPA core takes its lock before vduse_lock,
 * so a device is unregistered without vduse_lock. It is destroyed once the
 * last reference to its vDPA device is gone, which a holder of a reference
 * can delay, so the reaper then tries again later.
 */
static void vduse_reap(struct work_struct *work)
{
	/*
	 * A device that vdpa_dev_add() is still registering, or whose vDPA
	 * device still has references after it left the bus, is tried again
	 * later, less often each time, until the reaper makes progress. A
	 * vhost-vdpa driver that the host's root bound to a device holds the
	 * reaper in the unregister until its file is closed, as it holds vdpa
	 * dev del.
	 */
	static unsigned long delay = HZ / 10;
	struct vduse_dev *dev;
	bool again = false;
	int id;

restart:
	mutex_lock(&vduse_lock);
	idr_for_each_entry(&vduse_idr, dev, id) {
		struct vdpa_device *vdpa;

		if (!dev->dead)
			continue;

		/*
		 * The device is registered by vdpa_dev_add() without
		 * vduse_lock, and a device that is not registered yet may
		 * still fail to register and be freed.
		 */
		if (dev->vdev && !dev->vdev->unregistered &&
		    !dev->vdev->registered) {
			again = true;
			continue;
		}

		if (dev->vdev && !dev->vdev->unregistered) {
			dev->vdev->unregistered = true;
			vdpa = &dev->vdev->vdpa;
			get_device(&vdpa->dev);
			mutex_unlock(&vduse_lock);
			vdpa_unregister_device(vdpa);
			put_device(&vdpa->dev);
			delay = HZ / 10;
			goto restart;
		}

		if (dev->vdev) {
			again = true;
			continue;
		}

		/* The device is gone from the IDR, so the walk starts over. */
		if (vduse_destroy_dev(dev->name)) {
			again = true;
		} else {
			delay = HZ / 10;
			goto unlock_restart;
		}
	}
	mutex_unlock(&vduse_lock);

	/*
	 * queue_delayed_work() keeps the earlier time of a run that a release
	 * has already queued.
	 */
	if (again) {
		queue_delayed_work(system_dfl_wq, &vduse_reap_work, delay);
		delay = min(delay * 2, 30UL * HZ);
	} else {
		delay = HZ / 10;
	}
	return;

unlock_restart:
	mutex_unlock(&vduse_lock);
	goto restart;
}

static const struct vdpa_mgmtdev_ops vdpa_dev_mgmtdev_ops = {
	.dev_add = vdpa_dev_add,
	.dev_del = vdpa_dev_del,
};

static struct virtio_device_id id_table[] = {
	{ VIRTIO_ID_BLOCK, VIRTIO_DEV_ANY_ID },
	{ VIRTIO_ID_NET, VIRTIO_DEV_ANY_ID },
	{ VIRTIO_ID_GPU, VIRTIO_DEV_ANY_ID },
	{ VIRTIO_ID_MAC80211_WLAN, VIRTIO_DEV_ANY_ID },
	{ VIRTIO_ID_INPUT, VIRTIO_DEV_ANY_ID },
	{ VIRTIO_ID_FS, VIRTIO_DEV_ANY_ID },
	{ 0 },
};

static void vduse_mgmtdev_release(struct device *dev)
{
	struct vduse_mgmt_dev *mgmt_dev;

	mgmt_dev = container_of(dev, struct vduse_mgmt_dev, dev);
	kfree(mgmt_dev);
}

static int vduse_mgmtdev_init(void)
{
	int ret;

	vduse_mgmt = kzalloc_obj(*vduse_mgmt);
	if (!vduse_mgmt)
		return -ENOMEM;

	ret = dev_set_name(&vduse_mgmt->dev, "vduse");
	if (ret) {
		kfree(vduse_mgmt);
		return ret;
	}

	vduse_mgmt->dev.release = vduse_mgmtdev_release;

	ret = device_register(&vduse_mgmt->dev);
	if (ret)
		goto dev_reg_err;

	vduse_mgmt->mgmt_dev.id_table = id_table;
	vduse_mgmt->mgmt_dev.ops = &vdpa_dev_mgmtdev_ops;
	vduse_mgmt->mgmt_dev.device = &vduse_mgmt->dev;
	ret = vdpa_mgmtdev_register(&vduse_mgmt->mgmt_dev);
	if (ret)
		device_unregister(&vduse_mgmt->dev);

	return ret;

dev_reg_err:
	put_device(&vduse_mgmt->dev);
	return ret;
}

static void vduse_mgmtdev_exit(void)
{
	vdpa_mgmtdev_unregister(&vduse_mgmt->mgmt_dev);
	device_unregister(&vduse_mgmt->dev);
}

static int vduse_init(void)
{
	int ret;
	struct device *dev;

	ret = class_register(&vduse_class);
	if (ret)
		return ret;

	ret = alloc_chrdev_region(&vduse_major, 0, VDUSE_DEV_MAX, "vduse");
	if (ret)
		goto err_chardev_region;

	/* /dev/vduse/control */
	cdev_init(&vduse_ctrl_cdev, &vduse_ctrl_fops);
	vduse_ctrl_cdev.owner = THIS_MODULE;
	ret = cdev_add(&vduse_ctrl_cdev, vduse_major, 1);
	if (ret)
		goto err_ctrl_cdev;

	dev = device_create(&vduse_class, NULL, vduse_major, NULL, "control");
	if (IS_ERR(dev)) {
		ret = PTR_ERR(dev);
		goto err_device;
	}

	/* /dev/vduse/$DEVICE */
	cdev_init(&vduse_cdev, &vduse_dev_fops);
	vduse_cdev.owner = THIS_MODULE;
	ret = cdev_add(&vduse_cdev, MKDEV(MAJOR(vduse_major), 1),
		       VDUSE_DEV_MAX - 1);
	if (ret)
		goto err_cdev;

	ret = -ENOMEM;
	vduse_irq_wq = alloc_workqueue("vduse-irq",
				WQ_HIGHPRI | WQ_SYSFS | WQ_UNBOUND, 0);
	if (!vduse_irq_wq)
		goto err_wq;

	vduse_irq_bound_wq = alloc_workqueue("vduse-irq-bound",
					     WQ_HIGHPRI | WQ_PERCPU, 0);
	if (!vduse_irq_bound_wq)
		goto err_bound_wq;

	ret = vduse_domain_init();
	if (ret)
		goto err_domain;

	ret = vduse_mgmtdev_init();
	if (ret)
		goto err_mgmtdev;

	return 0;
err_mgmtdev:
	vduse_domain_exit();
err_domain:
	destroy_workqueue(vduse_irq_bound_wq);
err_bound_wq:
	destroy_workqueue(vduse_irq_wq);
err_wq:
	cdev_del(&vduse_cdev);
err_cdev:
	device_destroy(&vduse_class, vduse_major);
err_device:
	cdev_del(&vduse_ctrl_cdev);
err_ctrl_cdev:
	unregister_chrdev_region(vduse_major, VDUSE_DEV_MAX);
err_chardev_region:
	class_unregister(&vduse_class);
	return ret;
}
module_init(vduse_init);

static void vduse_exit(void)
{
	/* Every device holds the module, but the reaper may still run. */
	cancel_delayed_work_sync(&vduse_reap_work);
	vduse_mgmtdev_exit();
	vduse_domain_exit();
	destroy_workqueue(vduse_irq_bound_wq);
	destroy_workqueue(vduse_irq_wq);
	cdev_del(&vduse_cdev);
	device_destroy(&vduse_class, vduse_major);
	cdev_del(&vduse_ctrl_cdev);
	unregister_chrdev_region(vduse_major, VDUSE_DEV_MAX);
	class_unregister(&vduse_class);
	idr_destroy(&vduse_idr);
}
module_exit(vduse_exit);

MODULE_LICENSE(DRV_LICENSE);
MODULE_IMPORT_NS("DMA_BUF");
MODULE_AUTHOR(DRV_AUTHOR);
MODULE_DESCRIPTION(DRV_DESC);
