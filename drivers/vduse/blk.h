/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _VDUSE_GUEST_BLK_H
#define _VDUSE_GUEST_BLK_H

#include <linux/fs.h>
#include <linux/vduse_guest.h>

struct vduse_guest_blk;

/*
 * The virtio-blk backend for devices created at runtime with
 * vduse_guest_create(). vduse_guest_blk_new() takes bdev_file, an open block
 * device, and fills cfg for an ephemeral device with one queue, which is
 * read-only with read_only. Once the device is created,
 * vduse_guest_blk_attach() gives the backend the device and the name that
 * GET_ID reports, and the queues start to serve requests. After the device
 * is destroyed, vduse_guest_blk_close() closes the block device.
 * vduse_guest_blk_resize() tells the driver a new capacity, and fails with
 * -EINVAL until the driver has started the device, after which the next
 * call tries again. vduse_guest_blk_changed() reports whether the disk's
 * logical block size or write protection no longer matches the device,
 * which the driver reads only once, so that the device must be created
 * again.
 */
extern const struct vduse_guest_backend_ops vduse_guest_blk_runtime_ops;

struct vduse_guest_blk *vduse_guest_blk_new(struct file *bdev_file,
					    bool read_only,
					    struct vduse_guest_config *cfg);
void vduse_guest_blk_attach(struct vduse_guest_blk *blk,
			    struct vduse_guest_dev *dev, const char *name);
int vduse_guest_blk_resize(struct vduse_guest_blk *blk);
bool vduse_guest_blk_changed(struct vduse_guest_blk *blk);
void vduse_guest_blk_close(struct vduse_guest_blk *blk);

#endif
