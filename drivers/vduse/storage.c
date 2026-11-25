// SPDX-License-Identifier: GPL-2.0

/*
 * Export each USB disk of the guest, such as a USB stick behind a
 * passed-through xHCI controller, to the host as a virtio-blk device of its
 * own. A class interface on the block class sees each whole disk with a USB
 * device among its parents as it is added, and the backend creates an
 * ephemeral VDUSE device for it at runtime, named <prefix>.disk<n>, which
 * the virtio-blk backend serves from the open disk. The guest's usb-storage,
 * uas, SCSI and sd drivers parse what the device sends. The capacity is
 * polled, after a brief open of a removable disk that makes sd look for a
 * new medium, so that the host sees a card reader's medium come and go.
 * The VDUSE device is closed when the disk goes, and the host removes it
 * when the guest closes it or dies.
 */

#define pr_fmt(fmt) "vduse-guest-storage: " fmt

#include <linux/bitmap.h>
#include <linux/blkdev.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/list.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/reboot.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/vduse_guest.h>
#include <linux/workqueue.h>

#include "blk.h"

#undef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX "vduse_storage."

#define VST_NAME_MAX 64
#define VST_CREATE_TRIES 5
#define VST_POLL_INTERVAL HZ
#define VST_LIVE_INTERVAL (HZ / 10)

static char *vst_prefix;
module_param_named(prefix, vst_prefix, charp, 0444);
MODULE_PARM_DESC(prefix, "Export USB disks as VDUSE devices named <prefix>.disk<n>");

static unsigned int vst_max = 16;
module_param_named(max, vst_max, uint, 0444);
MODULE_PARM_DESC(max, "The largest number of disks to export (default: 16)");

struct vst_disk {
	struct list_head list;
	struct device *ddev;
	/* The disk's backend, from the first successful open on. */
	struct vduse_guest_blk *blk;
	struct vduse_guest_config cfg;
	struct vduse_guest_dev *vdev;
	char name[VST_NAME_MAX];
	int id;
	unsigned int create_tries;
	/* The polls in a row that found the disk changed. */
	unsigned int changed_polls;
	/* Creates the device, and then polls the capacity. */
	struct delayed_work work;
	struct work_struct remove_work;
};

/* Vst_lock protects the list and the numbers in use. */
static DEFINE_MUTEX(vst_lock);
static LIST_HEAD(vst_disks);
static unsigned long *vst_ids;
/*
 * The works run on vst_wq, which the reboot notifier flushes once stopping
 * is set, so that no work uses a device that the transport releases.
 */
static struct workqueue_struct *vst_wq;
static bool vst_stopping;

/* The USB core keeps its bus type to itself, so the bus's name stands in. */
static bool vst_is_usb(struct device *dev)
{
	struct device *p;

	for (p = dev->parent; p; p = p->parent) {
		if (p->bus && !strcmp(p->bus->name, "usb"))
			return true;
	}
	return false;
}

/* Failures that a retry cannot help, such as a host that refuses. */
static bool vst_permanent(long err)
{
	return err == -EPERM || err == -EACCES || err == -EINVAL ||
	       err == -EOPNOTSUPP || err == -ENODEV;
}

/*
 * Open the disk for reading and writing, or only for reading if it refuses
 * writes, without waiting for a medium. A card reader without a card opens
 * with a capacity of 0.
 */
static int vst_open(struct vst_disk *d)
{
	blk_mode_t mode = BLK_OPEN_READ | BLK_OPEN_NDELAY;
	struct vduse_guest_blk *blk;
	struct file *f;
	bool ro;

	f = bdev_file_open_by_dev(d->ddev->devt, mode | BLK_OPEN_WRITE, d,
				  NULL);
	ro = IS_ERR(f) && (PTR_ERR(f) == -EACCES || PTR_ERR(f) == -EROFS);
	if (ro)
		f = bdev_file_open_by_dev(d->ddev->devt, mode, d, NULL);
	if (IS_ERR(f))
		return PTR_ERR(f);
	/* A disk that was removed can leave its number to a new one. */
	if (file_bdev(f)->bd_disk != dev_to_disk(d->ddev)) {
		fput(f);
		return -ENXIO;
	}

	blk = vduse_guest_blk_new(f, ro || bdev_read_only(file_bdev(f)),
				  &d->cfg);
	if (IS_ERR(blk)) {
		fput(f);
		return PTR_ERR(blk);
	}
	d->blk = blk;
	return 0;
}

/*
 * Create the VDUSE device under the lowest free number. A device of an
 * earlier guest that the host is still removing can hold a name, so a name
 * that exists is skipped.
 */
static long vst_create(struct vst_disk *d)
{
	struct vduse_guest_dev *dev = ERR_PTR(-ENOSPC);
	unsigned int n;
	int err;

	if (!d->blk) {
		err = vst_open(d);
		if (err)
			return err;
	}

	for (n = 0; n < vst_max; n++) {
		bool taken;

		mutex_lock(&vst_lock);
		taken = test_and_set_bit(n, vst_ids);
		mutex_unlock(&vst_lock);
		if (taken)
			continue;

		snprintf(d->name, sizeof(d->name), "%s.disk%u", vst_prefix, n);
		dev = vduse_guest_create(d->name, &vduse_guest_blk_runtime_ops,
					 d->blk, &d->cfg);
		if (!IS_ERR(dev)) {
			d->id = n;
			d->vdev = dev;
			vduse_guest_blk_attach(d->blk, dev, d->name);
			return 0;
		}

		mutex_lock(&vst_lock);
		clear_bit(n, vst_ids);
		mutex_unlock(&vst_lock);
		if (PTR_ERR(dev) != -EEXIST)
			break;
	}
	return PTR_ERR(dev);
}

/*
 * Open a removable disk briefly without claiming it, which makes sd look
 * for a new medium and update the capacity, as udev's opens do.
 */
static void vst_revalidate(struct vst_disk *d)
{
	struct file *f;

	if (!(dev_to_disk(d->ddev)->flags & GENHD_FL_REMOVABLE))
		return;
	f = bdev_file_open_by_dev(d->ddev->devt,
				  BLK_OPEN_READ | BLK_OPEN_NDELAY, NULL, NULL);
	if (!IS_ERR(f))
		fput(f);
}

/* Destroy the VDUSE device and close the disk, which can be exported again. */
static void vst_unexport(struct vst_disk *d)
{
	if (d->vdev) {
		vduse_guest_destroy(d->vdev);
		d->vdev = NULL;
		pr_info("%s: removed\n", d->name);
	}
	if (d->blk) {
		vduse_guest_blk_close(d->blk);
		d->blk = NULL;
	}
	scoped_guard(mutex, &vst_lock) {
		if (d->id >= 0)
			clear_bit(d->id, vst_ids);
	}
	d->id = -1;
}

static void vst_work(struct work_struct *work)
{
	struct vst_disk *d = container_of(to_delayed_work(work),
					  struct vst_disk, work);
	long err;

	if (READ_ONCE(vst_stopping))
		return;

	if (d->vdev) {
		vst_revalidate(d);
		/*
		 * A new medium with another block size or write protection
		 * needs a new device. Sd clears the write protection for a
		 * moment while it revalidates the disk, so only a change that
		 * two polls in a row see counts.
		 */
		d->changed_polls = vduse_guest_blk_changed(d->blk) ?
				   d->changed_polls + 1 : 0;
		if (d->changed_polls >= 2) {
			vst_unexport(d);
			d->changed_polls = 0;
			d->create_tries = 0;
			queue_delayed_work(vst_wq, &d->work, 0);
			return;
		}
		vduse_guest_blk_resize(d->blk);
		queue_delayed_work(vst_wq, &d->work, VST_POLL_INTERVAL);
		return;
	}

	/*
	 * The class interface sees the disk while it is added, before it can
	 * be opened.
	 */
	if (!disk_live(dev_to_disk(d->ddev))) {
		queue_delayed_work(vst_wq, &d->work, VST_LIVE_INTERVAL);
		return;
	}

	err = vst_create(d);
	if (!err) {
		pr_info("%s: exporting %s\n", d->name, dev_name(d->ddev));
		queue_delayed_work(vst_wq, &d->work, VST_POLL_INTERVAL);
		return;
	}

	/* A launcher that limits how fast devices are created asks to wait. */
	if (err == -EAGAIN) {
		queue_delayed_work(vst_wq, &d->work, HZ);
		return;
	}

	/*
	 * Other failures, such as a lack of memory, are retried a few times,
	 * each after twice the delay, before the disk is left unexported until
	 * it is plugged in again.
	 */
	if (d->create_tries < VST_CREATE_TRIES && !vst_permanent(err)) {
		pr_warn("cannot export %s, trying again: %ld\n",
			dev_name(d->ddev), err);
		queue_delayed_work(vst_wq, &d->work, HZ << d->create_tries++);
		return;
	}

	pr_err("cannot export %s: %ld\n", dev_name(d->ddev), err);
	if (d->blk) {
		vduse_guest_blk_close(d->blk);
		d->blk = NULL;
	}
}

static void vst_remove_work(struct work_struct *work)
{
	struct vst_disk *d = container_of(work, struct vst_disk, remove_work);

	cancel_delayed_work_sync(&d->work);
	vst_unexport(d);
	put_device(d->ddev);
	kfree(d);
}

static int vst_add_dev(struct device *dev)
{
	struct vst_disk *d;

	if (bdev_is_partition(dev_to_bdev(dev)) || !vst_is_usb(dev))
		return 0;

	d = kzalloc_obj(*d);
	if (!d)
		return 0;
	d->ddev = get_device(dev);
	d->id = -1;
	INIT_DELAYED_WORK(&d->work, vst_work);
	INIT_WORK(&d->remove_work, vst_remove_work);
	scoped_guard(mutex, &vst_lock)
		list_add_tail(&d->list, &vst_disks);
	queue_delayed_work(vst_wq, &d->work, 0);
	return 0;
}

/*
 * The disk is going. Its removal runs in a work, outside the block class's
 * lock, and the open disk stays valid until then, with every request
 * failing.
 */
static void vst_remove_dev(struct device *dev)
{
	struct vst_disk *d;

	guard(mutex)(&vst_lock);
	list_for_each_entry(d, &vst_disks, list) {
		if (d->ddev == dev) {
			list_del(&d->list);
			queue_work(vst_wq, &d->remove_work);
			return;
		}
	}
}

/*
 * This runs before the transport's reboot notifier releases the devices,
 * and stops the works that create devices and poll their capacity.
 */
static int vst_reboot(struct notifier_block *nb, unsigned long code,
		      void *unused)
{
	WRITE_ONCE(vst_stopping, true);
	flush_workqueue(vst_wq);
	return NOTIFY_DONE;
}

static struct notifier_block vst_reboot_notifier = {
	.notifier_call = vst_reboot,
	.priority = 1,
};

static struct class_interface vst_interface = {
	.class = &block_class,
	.add_dev = vst_add_dev,
	.remove_dev = vst_remove_dev,
};

static int __init vst_init(void)
{
	int err;

	if (!vst_prefix)
		return 0;

	if (!*vst_prefix || strchr(vst_prefix, '/') ||
	    strlen(vst_prefix) > VST_NAME_MAX - 16) {
		pr_err("invalid prefix '%s'\n", vst_prefix);
		return -EINVAL;
	}
	if (!vst_max)
		return 0;

	vst_ids = bitmap_zalloc(vst_max, GFP_KERNEL);
	if (!vst_ids)
		return -ENOMEM;
	vst_wq = alloc_workqueue("vduse_storage", WQ_UNBOUND, 0);
	if (!vst_wq) {
		bitmap_free(vst_ids);
		return -ENOMEM;
	}
	register_reboot_notifier(&vst_reboot_notifier);

	err = class_interface_register(&vst_interface);
	if (err) {
		unregister_reboot_notifier(&vst_reboot_notifier);
		destroy_workqueue(vst_wq);
		bitmap_free(vst_ids);
		return err;
	}

	pr_info("exporting USB disks as %s.disk<n>, at most %u\n", vst_prefix,
		vst_max);
	return 0;
}
late_initcall(vst_init);
