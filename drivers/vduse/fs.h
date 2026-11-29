/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _VDUSE_GUEST_FS_H
#define _VDUSE_GUEST_FS_H

#include <linux/mount.h>
#include <linux/vduse_guest.h>

struct vduse_guest_fs;

/*
 * The virtio-fs backend, which serves a file system that the guest has
 * mounted to the host's FUSE client, for ephemeral devices created at runtime
 * with vduse_guest_create(). vduse_guest_fs_new() takes a reference to mnt
 * and fills cfg. vduse_guest_fs_set_tag() sets the tag that the host mounts
 * the device by, before each attempt to create it. Once the device is
 * created, vduse_guest_fs_attach() gives the backend the device, and the
 * queues start to serve requests. After the device is destroyed,
 * vduse_guest_fs_close() closes the files that the host opened, drops the
 * nodes that it looked up and puts the mount.
 */
extern const struct vduse_guest_backend_ops vduse_guest_fs_ops;

struct vduse_guest_fs *vduse_guest_fs_new(struct vfsmount *mnt,
					  struct vduse_guest_config *cfg);
void vduse_guest_fs_set_tag(struct vduse_guest_fs *fs, const char *tag);
void vduse_guest_fs_attach(struct vduse_guest_fs *fs,
			   struct vduse_guest_dev *dev);
void vduse_guest_fs_close(struct vduse_guest_fs *fs);

#endif
