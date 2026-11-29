// SPDX-License-Identifier: GPL-2.0

/*
 * Export the USB disks of the guest, such as USB sticks behind a
 * passed-through xHCI controller, to the host. A class interface on the
 * block class sees each disk and partition with a USB device among its
 * parents as it is added, and the backend creates an ephemeral VDUSE device
 * for it at runtime. The guest's usb-storage, uas, SCSI and sd drivers parse
 * what the device sends.
 *
 * With vduse_storage.prefix, each whole disk becomes a virtio-blk device,
 * <prefix>.disk<n>, which the virtio-blk backend serves from the open disk.
 * With vduse_storage.fs_prefix instead, the guest mounts the file system of
 * each partition, or of a whole disk without partitions, privately, and
 * each becomes a virtio-fs device, <prefix>.fs<n>, with its name as its tag,
 * which the virtio-fs backend serves, so that the guest's file system
 * drivers parse the disk too.
 *
 * The capacity is polled, after a brief open of a removable disk that makes
 * sd look for a new medium, so that the host sees a card reader's medium
 * come and go. The VDUSE device is closed when the disk goes, and the host
 * removes it when the guest closes it or dies.
 */

#define pr_fmt(fmt) "vduse-guest-storage: " fmt

#include <linux/bitmap.h>
#include <linux/blkdev.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/fs.h>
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
#include "fs.h"

#undef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX "vduse_storage."

#define VST_NAME_MAX 64
#define VST_CREATE_TRIES 5
#define VST_POLL_INTERVAL HZ
#define VST_LIVE_INTERVAL (HZ / 10)

static char *vst_prefix;
module_param_named(prefix, vst_prefix, charp, 0444);
MODULE_PARM_DESC(prefix, "Export USB disks as virtio-blk devices named <prefix>.disk<n>");

static char *vst_fs_prefix;
module_param_named(fs_prefix, vst_fs_prefix, charp, 0444);
MODULE_PARM_DESC(fs_prefix, "Export the file systems of USB disks as virtio-fs devices named <prefix>.fs<n>");

/* Whether the file systems are exported, and the prefix in use. */
static bool vst_fs;
static const char *vst_name_prefix;

/* The file systems that the guest mounts, tried in turn. */
static const char *const vst_fs_types[] = { "ext4", "vfat", "exfat", "ntfs3" };

static unsigned int vst_max = 16;
module_param_named(max, vst_max, uint, 0444);
MODULE_PARM_DESC(max, "The largest number of disks to export (default: 16)");

struct vst_disk {
	struct list_head list;
	/* A whole disk, or with file systems also a partition. */
	struct device *ddev;
	/* The disk's backend, from the first successful open on. */
	struct vduse_guest_blk *blk;
	/* With file systems, the mount and its backend. */
	struct vfsmount *mnt;
	struct vduse_guest_fs *fs;
	/* The capacity that the file system was looked for at. */
	sector_t sectors;
	/* The disk's sequence number, which a change of its medium raises. */
	u64 diskseq;
	/*
	 * Whether the volume is a partition of a medium that the disk no longer
	 * has, which it keeps until the disk is scanned again.
	 */
	bool stale;
	/* The polls that a whole disk waited for its partitions. */
	unsigned int settle;
	/*
	 * Whether the volume stays unexported at that capacity, since it has
	 * no known file system or its export failed for good.
	 */
	bool no_fs;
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

static struct gendisk *vst_gendisk(struct vst_disk *d)
{
	return dev_to_bdev(d->ddev)->bd_disk;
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
	if (file_bdev(f)->bd_disk != vst_gendisk(d)) {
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

		snprintf(d->name, sizeof(d->name), "%s.disk%u", vst_name_prefix, n);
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

	if (bdev_is_partition(dev_to_bdev(d->ddev)) ||
	    !(vst_gendisk(d)->flags & GENHD_FL_REMOVABLE))
		return;
	f = bdev_file_open_by_dev(d->ddev->devt,
				  BLK_OPEN_READ | BLK_OPEN_NDELAY, NULL, NULL);
	if (!IS_ERR(f))
		fput(f);
}

/*
 * Destroy the VDUSE device, and close the disk or put the file system, which
 * can be exported again.
 */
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
	if (d->fs) {
		vduse_guest_fs_close(d->fs);
		d->fs = NULL;
	}
	if (d->mnt) {
		mntput(d->mnt);
		d->mnt = NULL;
	}
	scoped_guard(mutex, &vst_lock) {
		if (d->id >= 0)
			clear_bit(d->id, vst_ids);
	}
	d->id = -1;
}

/*
 * Mount the volume's file system privately, read-only if the volume is or
 * the file system refuses to be written. Each type fails with -EINVAL on a
 * volume that is not its own, so -ENODATA means that the volume has no file
 * system that the guest knows, and another error is a type's own.
 */
static struct vfsmount *vst_mount(struct vst_disk *d)
{
	bool ro = bdev_read_only(dev_to_bdev(d->ddev));
	struct file_system_type *type;
	struct vfsmount *mnt;
	char path[64], opts[32];
	long err = -ENODATA;
	unsigned int i;

	snprintf(path, sizeof(path), "/dev/%s", dev_name(d->ddev));
	for (i = 0; i < ARRAY_SIZE(vst_fs_types); i++) {
		type = get_fs_type(vst_fs_types[i]);
		if (!type)
			continue;
		/* The mount parses its options in place. */
		strscpy(opts, strcmp(vst_fs_types[i], "vfat") ? "" :
			"utf8");
		mnt = vfs_kern_mount(type, SB_SILENT | (ro ? SB_RDONLY : 0),
				     path, opts);
		if (!ro && IS_ERR(mnt)) {
			strscpy(opts, strcmp(vst_fs_types[i], "vfat") ? "" :
				"utf8");
			mnt = vfs_kern_mount(type, SB_SILENT | SB_RDONLY, path,
					     opts);
		}
		put_filesystem(type);
		if (!IS_ERR(mnt)) {
			pr_info("mounted %s as %s%s\n", path, vst_fs_types[i],
				__mnt_is_readonly(mnt) ? ", read-only" : "");
			return mnt;
		}
		if (PTR_ERR(mnt) != -EINVAL)
			err = PTR_ERR(mnt);
	}
	return ERR_PTR(err);
}

/* Create the virtio-fs device under the lowest free number. */
static long vst_create_fs(struct vst_disk *d)
{
	struct vduse_guest_dev *dev = ERR_PTR(-ENOSPC);
	struct vduse_guest_fs *fs;
	struct vfsmount *mnt;
	unsigned int n;

	if (!d->fs) {
		mnt = vst_mount(d);
		if (IS_ERR(mnt))
			return PTR_ERR(mnt);
		fs = vduse_guest_fs_new(mnt, &d->cfg);
		if (IS_ERR(fs)) {
			mntput(mnt);
			return PTR_ERR(fs);
		}
		d->mnt = mnt;
		d->fs = fs;
	}

	for (n = 0; n < vst_max; n++) {
		bool taken;

		mutex_lock(&vst_lock);
		taken = test_and_set_bit(n, vst_ids);
		mutex_unlock(&vst_lock);
		if (taken)
			continue;

		snprintf(d->name, sizeof(d->name), "%s.fs%u", vst_name_prefix, n);
		vduse_guest_fs_set_tag(d->fs, d->name);
		dev = vduse_guest_create(d->name, &vduse_guest_fs_ops, d->fs,
					 &d->cfg);
		if (!IS_ERR(dev)) {
			d->id = n;
			d->vdev = dev;
			vduse_guest_fs_attach(d->fs, dev);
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

/* Whether a disk has partitions, which the guest exports instead of it. */
static bool vst_has_partitions(struct gendisk *disk)
{
	unsigned long idx = 1;

	return xa_find(&disk->part_tbl, &idx, ULONG_MAX, XA_PRESENT);
}

/*
 * Export a volume's file system once it is known, and again when a whole
 * disk's medium or capacity changes. A partition is unexported for good when
 * the medium changes, since the disk cannot be scanned again while the
 * partition is mounted.
 */
static void vst_fs_work(struct vst_disk *d)
{
	struct block_device *bdev = dev_to_bdev(d->ddev);
	bool whole = !bdev_is_partition(bdev);
	sector_t sectors;
	u64 diskseq;
	long err;

	if (!disk_live(bdev->bd_disk)) {
		queue_delayed_work(vst_wq, &d->work, VST_LIVE_INTERVAL);
		return;
	}
	vst_revalidate(d);
	sectors = bdev_nr_sectors(bdev);
	diskseq = READ_ONCE(bdev->bd_disk->diskseq);
	if (sectors != d->sectors || diskseq != d->diskseq) {
		vst_unexport(d);
		d->stale = !whole && diskseq != d->diskseq;
		d->sectors = sectors;
		d->diskseq = diskseq;
		d->settle = 0;
		d->no_fs = false;
		d->create_tries = 0;
	}
	/*
	 * A whole disk is mounted only once a few polls have shown that it has
	 * no partitions, which the partition scan adds after the disk.
	 */
	if (d->vdev || d->no_fs || d->stale || !sectors ||
	    (whole && (vst_has_partitions(bdev->bd_disk) ||
		       d->settle++ < 2))) {
		queue_delayed_work(vst_wq, &d->work, VST_POLL_INTERVAL);
		return;
	}

	err = vst_create_fs(d);
	if (!err) {
		pr_info("%s: exporting %s\n", d->name, dev_name(d->ddev));
	} else if (err == -ENODATA) {
		pr_info("no known file system on %s\n", dev_name(d->ddev));
		d->no_fs = true;
	} else if (err == -EAGAIN) {
		queue_delayed_work(vst_wq, &d->work, HZ);
		return;
	} else if (d->create_tries < VST_CREATE_TRIES && !vst_permanent(err)) {
		pr_warn("cannot export %s, trying again: %ld\n",
			dev_name(d->ddev), err);
		queue_delayed_work(vst_wq, &d->work, HZ << d->create_tries++);
		return;
	} else {
		pr_err("cannot export %s: %ld\n", dev_name(d->ddev), err);
		vst_unexport(d);
		d->no_fs = true;
	}
	queue_delayed_work(vst_wq, &d->work, VST_POLL_INTERVAL);
}

static void vst_work(struct work_struct *work)
{
	struct vst_disk *d = container_of(to_delayed_work(work),
					  struct vst_disk, work);
	long err;

	if (READ_ONCE(vst_stopping))
		return;

	if (vst_fs) {
		vst_fs_work(d);
		return;
	}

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

	if ((!vst_fs && bdev_is_partition(dev_to_bdev(dev))) || !vst_is_usb(dev))
		return 0;

	d = kzalloc_obj(*d);
	if (!d)
		return 0;
	d->ddev = get_device(dev);
	d->diskseq = dev_to_bdev(dev)->bd_disk->diskseq;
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

	if (vst_prefix && vst_fs_prefix) {
		pr_err("prefix and fs_prefix exclude each other\n");
		return -EINVAL;
	}
	vst_fs = vst_fs_prefix;
	vst_name_prefix = vst_fs ? vst_fs_prefix : vst_prefix;
	if (!vst_name_prefix)
		return 0;

	/* A file system's tag is its name, which must fit in 36 bytes. */
	if (!*vst_name_prefix || strchr(vst_name_prefix, '/') ||
	    (vst_fs ? strlen(vst_name_prefix) +
		      snprintf(NULL, 0, ".fs%u", max(vst_max, 1U) - 1) > 36 :
		      strlen(vst_name_prefix) > VST_NAME_MAX - 16)) {
		pr_err("invalid prefix '%s'\n", vst_name_prefix);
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

	pr_info("exporting USB %s as %s.%s<n>, at most %u\n",
		vst_fs ? "file systems" : "disks", vst_name_prefix,
		vst_fs ? "fs" : "disk", vst_max);
	return 0;
}
late_initcall(vst_init);
