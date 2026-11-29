// SPDX-License-Identifier: GPL-2.0

/*
 * Serve a file system that the guest has mounted, privately and outside any
 * namespace, to the host as a virtio-fs device: an in-kernel FUSE server
 * whose requests are carried out with the guest's VFS. The guest's file
 * system drivers parse the disk, and the host's FUSE client parses the
 * replies. Each node that the host looks up holds a dentry until the host
 * forgets it, and each file that it opens holds an open file until it
 * releases it. The host checks permissions itself, with the attributes that
 * the replies give, so the server acts with the guest's root credentials,
 * apart from the owner of what it creates, which is the host's caller.
 */

#define pr_fmt(fmt) "vduse-guest-fs: " fmt

#include <linux/cred.h>
#include <linux/dcache.h>
#include <linux/delayed_call.h>
#include <linux/err.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/fs_struct.h>
#include <linux/kthread.h>
#include <linux/mnt_idmapping.h>
#include <linux/mount.h>
#include <linux/mutex.h>
#include <linux/namei.h>
#include <linux/slab.h>
#include <linux/stat.h>
#include <linux/statfs.h>
#include <linux/string.h>
#include <linux/uio.h>
#include <linux/vduse_guest.h>
#include <linux/vringh.h>
#include <linux/wait.h>
#include <linux/xarray.h>
#include <uapi/linux/fuse.h>
#include <uapi/linux/virtio_fs.h>
#include <uapi/linux/virtio_ids.h>

#include "fs.h"

#define VGF_HIPRIO_QUEUE 0
#define VGF_REQUEST_QUEUE 1
#define VGF_NUM_QUEUES 2
#define VGF_QUEUE_SIZE 256
#define VGF_INLINE_IOVS 8
/* The largest read or write, in pages. */
#define VGF_MAX_PAGES 32
/* How long the host may cache attributes and entries, in seconds. */
#define VGF_VALID 1
/* The mode bits that the host sets, which leave out setuid and setgid. */
#define VGF_MODE_BITS (S_IRWXUGO | S_ISVTX)
/* The largest names and symlink targets that a request carries. */
#define VGF_MAX_NAMES (2 * (PATH_MAX + 1))

struct vgf_node {
	struct dentry *dentry;
	u64 nlookup;
	unsigned long id;
};

struct vgf_queue {
	struct vduse_guest_fs *fs;
	unsigned int index;
	struct kthread_work work;
};

struct vduse_guest_fs {
	/*
	 * A device created at runtime gets dev after vduse_guest_create()
	 * returns, which the queue works wait for.
	 */
	struct vduse_guest_dev *dev;
	wait_queue_head_t dev_wq;
	struct vfsmount *mnt;
	struct virtio_fs_config config;
	/*
	 * The worker serves the queues with a umask of 0, since the host
	 * applies its caller's.
	 */
	struct kthread_worker *worker;
	struct vgf_queue queues[VGF_NUM_QUEUES];

	/*
	 * Lock protects the nodes, by ID and by inode, and the open files by
	 * handle. The root's node has ID FUSE_ROOT_ID and is never forgotten.
	 */
	struct mutex lock;
	struct xarray nodes;
	struct xarray inodes;
	struct xarray files;
};

/* A request that a queue work carries out. */
struct vgf_req {
	struct vduse_guest_fs *fs;
	struct fuse_in_header ih;
	/* The request after its header. */
	struct iov_iter in;
	struct vringh_kiov wiov;
	/* The bytes that the reply may take. */
	size_t out_size;
};

static const u16 vgf_queue_sizes[VGF_NUM_QUEUES] = {
	VGF_QUEUE_SIZE, VGF_QUEUE_SIZE,
};

/* Read the next len bytes of the request into dst. */
static int vgf_in(struct vgf_req *req, void *dst, size_t len)
{
	return copy_from_iter(dst, len, &req->in) == len ? 0 : -EINVAL;
}

/* Write len bytes at off into the reply. */
static int vgf_out(struct vgf_req *req, size_t off, const void *src,
		   size_t len)
{
	struct iov_iter it;

	if (off > req->out_size || len > req->out_size - off)
		return -EINVAL;
	iov_iter_kvec(&it, ITER_DEST, req->wiov.iov, req->wiov.used,
		      req->out_size);
	iov_iter_advance(&it, off);
	return copy_to_iter(src, len, &it) == len ? 0 : -EFAULT;
}

/*
 * Write the reply's header, for an error or for len bytes that follow it,
 * and return the length of the reply.
 */
static u32 vgf_reply_len(struct vgf_req *req, int err, size_t len)
{
	struct fuse_out_header oh = {
		.unique = req->ih.unique,
		.error = err,
		.len = sizeof(oh) + (err ? 0 : len),
	};

	if (vgf_out(req, 0, &oh, sizeof(oh)))
		return 0;
	return oh.len;
}

/* Reply with an error, or with the len bytes at payload. */
static u32 vgf_reply(struct vgf_req *req, int err, const void *payload,
		     size_t len)
{
	if (!err && len && vgf_out(req, sizeof(struct fuse_out_header),
				   payload, len))
		err = -EIO;
	return vgf_reply_len(req, err, len);
}

/*
 * Read the rest of the request, which holds count names that each end with
 * a NUL, into a buffer that the caller frees, and return the names in
 * names.
 */
static char *vgf_in_names(struct vgf_req *req, const char **names,
			  unsigned int count)
{
	size_t len = iov_iter_count(&req->in), off = 0;
	unsigned int i;
	char *buf, *end;

	if (!len || len > VGF_MAX_NAMES)
		return ERR_PTR(-EINVAL);
	buf = kmalloc(len, GFP_KERNEL);
	if (!buf)
		return ERR_PTR(-ENOMEM);
	if (vgf_in(req, buf, len)) {
		kfree(buf);
		return ERR_PTR(-EINVAL);
	}
	for (i = 0; i < count; i++) {
		end = memchr(buf + off, '\0', len - off);
		if (!end) {
			kfree(buf);
			return ERR_PTR(-EINVAL);
		}
		names[i] = buf + off;
		off = end - buf + 1;
	}
	return buf;
}

/* A name of one directory entry, which is neither . nor .. nor empty. */
static int vgf_check_name(const char *name)
{
	size_t len = strlen(name);

	if (!len || strchr(name, '/') ||
	    !strcmp(name, ".") || !strcmp(name, ".."))
		return -EINVAL;
	return 0;
}

/* Return a reference to the dentry of a node, or an error. */
static struct dentry *vgf_node_dentry(struct vduse_guest_fs *fs, u64 nodeid)
{
	struct vgf_node *node;
	struct dentry *dentry = ERR_PTR(-ESTALE);

	if (nodeid > ULONG_MAX)
		return dentry;
	mutex_lock(&fs->lock);
	node = xa_load(&fs->nodes, nodeid);
	if (node)
		dentry = dget(node->dentry);
	mutex_unlock(&fs->lock);
	return dentry;
}

/*
 * Count one more lookup of a dentry's inode by the host, under a new node
 * or the inode's existing one, and return the node's ID.
 */
static int vgf_node_add(struct vduse_guest_fs *fs, struct dentry *dentry,
			u64 *nodeid)
{
	unsigned long key = (unsigned long)d_inode(dentry);
	struct vgf_node *node;
	u32 id;
	int err;

	guard(mutex)(&fs->lock);
	node = xa_load(&fs->inodes, key);
	if (node) {
		node->nlookup++;
		*nodeid = node->id;
		return 0;
	}

	node = kzalloc_obj(*node);
	if (!node)
		return -ENOMEM;
	node->dentry = dget(dentry);
	node->nlookup = 1;
	err = xa_alloc(&fs->nodes, &id, node, XA_LIMIT(FUSE_ROOT_ID + 1, U32_MAX),
		       GFP_KERNEL);
	if (err)
		goto free;
	err = xa_err(xa_store(&fs->inodes, key, node, GFP_KERNEL));
	if (err) {
		xa_erase(&fs->nodes, id);
		goto free;
	}
	node->id = id;
	*nodeid = id;
	return 0;
free:
	dput(node->dentry);
	kfree(node);
	return err;
}

/* Drop count lookups of a node, and the node with the last. */
static void vgf_node_forget(struct vduse_guest_fs *fs, u64 nodeid, u64 count)
{
	struct vgf_node *node;

	if (nodeid == FUSE_ROOT_ID || nodeid > ULONG_MAX)
		return;
	guard(mutex)(&fs->lock);
	node = xa_load(&fs->nodes, nodeid);
	if (!node)
		return;
	if (count < node->nlookup) {
		node->nlookup -= count;
		return;
	}
	xa_erase(&fs->nodes, nodeid);
	xa_erase(&fs->inodes, (unsigned long)d_inode(node->dentry));
	dput(node->dentry);
	kfree(node);
}

static struct file *vgf_file_get(struct vduse_guest_fs *fs, u64 fh)
{
	struct file *file = NULL;

	if (fh > ULONG_MAX)
		return NULL;
	mutex_lock(&fs->lock);
	file = xa_load(&fs->files, fh);
	if (file)
		get_file(file);
	mutex_unlock(&fs->lock);
	return file;
}

static void vgf_fill_attr(struct fuse_attr *attr, const struct kstat *st)
{
	attr->ino = st->ino;
	attr->size = st->size;
	attr->blocks = st->blocks;
	attr->atime = st->atime.tv_sec;
	attr->mtime = st->mtime.tv_sec;
	attr->ctime = st->ctime.tv_sec;
	attr->atimensec = st->atime.tv_nsec;
	attr->mtimensec = st->mtime.tv_nsec;
	attr->ctimensec = st->ctime.tv_nsec;
	/*
	 * Setuid and setgid bits and device numbers on the disk would act on
	 * the host unless its mount has nosuid and nodev.
	 */
	attr->mode = st->mode & ~(S_ISUID | S_ISGID);
	attr->nlink = st->nlink;
	attr->uid = from_kuid_munged(&init_user_ns, st->uid);
	attr->gid = from_kgid_munged(&init_user_ns, st->gid);
	attr->rdev = 0;
	attr->blksize = st->blksize;
}

static int vgf_getattr_dentry(struct vduse_guest_fs *fs, struct dentry *dentry,
			      struct fuse_attr *attr)
{
	struct path path = { .mnt = fs->mnt, .dentry = dentry };
	struct kstat st;
	int err;

	err = vfs_getattr(&path, &st, STATX_BASIC_STATS,
			  AT_STATX_SYNC_AS_STAT);
	if (!err)
		vgf_fill_attr(attr, &st);
	return err;
}

/* Fill an entry for a dentry, which counts as a lookup by the host. */
static int vgf_entry(struct vduse_guest_fs *fs, struct dentry *dentry,
		     struct fuse_entry_out *out)
{
	int err;

	memset(out, 0, sizeof(*out));
	err = vgf_getattr_dentry(fs, dentry, &out->attr);
	if (!err)
		err = vgf_node_add(fs, dentry, &out->nodeid);
	out->entry_valid = VGF_VALID;
	out->attr_valid = VGF_VALID;
	return err;
}

/*
 * Act with the guest's root credentials, as the host's caller, so that what
 * is created belongs to the caller.
 */
static const struct cred *vgf_as_caller(struct vgf_req *req)
{
	struct cred *cred = prepare_creds();

	if (!cred)
		return ERR_PTR(-ENOMEM);
	cred->fsuid = make_kuid(&init_user_ns, req->ih.uid);
	cred->fsgid = make_kgid(&init_user_ns, req->ih.gid);
	if (!uid_valid(cred->fsuid) || !gid_valid(cred->fsgid)) {
		put_cred(cred);
		return ERR_PTR(-EINVAL);
	}
	return override_creds(cred);
}

static void vgf_as_server(const struct cred *old)
{
	put_cred(revert_creds(old));
}

/* Drop every open file, and every node but the root's. */
static void vgf_drop_all(struct vduse_guest_fs *fs, bool root)
{
	struct vgf_node *node;
	struct file *file;
	unsigned long idx;

	guard(mutex)(&fs->lock);
	xa_for_each(&fs->files, idx, file) {
		xa_erase(&fs->files, idx);
		fput(file);
	}
	xa_for_each(&fs->nodes, idx, node) {
		if (idx == FUSE_ROOT_ID && !root)
			continue;
		xa_erase(&fs->nodes, idx);
		xa_erase(&fs->inodes, (unsigned long)d_inode(node->dentry));
		dput(node->dentry);
		kfree(node);
	}
}

static u32 vgf_init(struct vgf_req *req)
{
	struct fuse_init_out out = {};
	struct fuse_init_in in;

	if (vgf_in(req, &in, offsetof(struct fuse_init_in, flags2)))
		return vgf_reply(req, -EINVAL, NULL, 0);
	if (in.major != FUSE_KERNEL_VERSION)
		return vgf_reply(req, -EPROTO, NULL, 0);
	/* A new mount starts with only the root. */
	vgf_drop_all(req->fs, false);
	out.major = FUSE_KERNEL_VERSION;
	out.minor = FUSE_KERNEL_MINOR_VERSION;
	out.max_readahead = in.max_readahead;
	out.flags = in.flags & (FUSE_ASYNC_READ | FUSE_BIG_WRITES |
				FUSE_MAX_PAGES | FUSE_HANDLE_KILLPRIV_V2);
	out.max_background = 16;
	out.congestion_threshold = 12;
	out.max_write = VGF_MAX_PAGES * PAGE_SIZE;
	out.time_gran = 1;
	out.max_pages = VGF_MAX_PAGES;
	return vgf_reply(req, 0, &out, sizeof(out));
}

static u32 vgf_lookup(struct vgf_req *req, struct dentry *parent)
{
	struct fuse_entry_out out;
	struct dentry *dentry;
	const char *name;
	char *buf;
	int err;

	buf = vgf_in_names(req, &name, 1);
	if (IS_ERR(buf))
		return vgf_reply(req, PTR_ERR(buf), NULL, 0);
	err = vgf_check_name(name);
	if (err)
		goto out;
	dentry = lookup_one_unlocked(&nop_mnt_idmap, &QSTR(name), parent);
	if (IS_ERR(dentry)) {
		err = PTR_ERR(dentry);
		goto out;
	}
	if (d_is_negative(dentry))
		err = -ENOENT;
	else
		err = vgf_entry(req->fs, dentry, &out);
	dput(dentry);
out:
	kfree(buf);
	return vgf_reply(req, err, &out, sizeof(out));
}

static u32 vgf_getattr_req(struct vgf_req *req, struct dentry *dentry)
{
	struct fuse_attr_out out = { .attr_valid = VGF_VALID };
	int err;

	err = vgf_getattr_dentry(req->fs, dentry, &out.attr);
	return vgf_reply(req, err, &out, sizeof(out));
}

/*
 * Clear the setuid bit, and the setgid bit of an executable, as a write, a
 * truncate or a change of owner does on the host.
 */
static umode_t vgf_kill_mode(umode_t mode)
{
	mode &= ~S_ISUID;
	if (mode & S_IXGRP)
		mode &= ~S_ISGID;
	return mode;
}

static u32 vgf_setattr(struct vgf_req *req, struct dentry *dentry)
{
	struct vduse_guest_fs *fs = req->fs;
	struct path path = { .mnt = fs->mnt, .dentry = dentry };
	struct fuse_attr_out out = { .attr_valid = VGF_VALID };
	struct iattr attr = {};
	struct fuse_setattr_in in;
	int err;

	if (vgf_in(req, &in, sizeof(in)))
		return vgf_reply(req, -EINVAL, NULL, 0);

	/* vfs_truncate() takes write access to the mount itself. */
	if (in.valid & FATTR_SIZE) {
		err = vfs_truncate(&path, in.size);
		if (err)
			return vgf_reply(req, err, NULL, 0);
	}
	err = mnt_want_write(fs->mnt);
	if (err)
		return vgf_reply(req, err, NULL, 0);
	if (in.valid & FATTR_MODE) {
		attr.ia_valid |= ATTR_MODE;
		/* The host never sees the setuid and setgid bits, which stay. */
		attr.ia_mode = (in.mode & VGF_MODE_BITS) |
			       (d_inode(dentry)->i_mode &
				(S_IFMT | S_ISUID | S_ISGID));
	}
	if ((in.valid & FATTR_KILL_SUIDGID) && !d_is_dir(dentry)) {
		if (!(attr.ia_valid & ATTR_MODE))
			attr.ia_mode = d_inode(dentry)->i_mode;
		attr.ia_mode = vgf_kill_mode(attr.ia_mode);
		if (attr.ia_mode != d_inode(dentry)->i_mode)
			attr.ia_valid |= ATTR_MODE;
		/* A change of owner also drops the file's capabilities. */
		if (in.valid & (FATTR_UID | FATTR_GID))
			attr.ia_valid |= ATTR_KILL_PRIV;
	}
	if (in.valid & FATTR_UID) {
		attr.ia_valid |= ATTR_UID;
		attr.ia_vfsuid = VFSUIDT_INIT(make_kuid(&init_user_ns, in.uid));
	}
	if (in.valid & FATTR_GID) {
		attr.ia_valid |= ATTR_GID;
		attr.ia_vfsgid = VFSGIDT_INIT(make_kgid(&init_user_ns, in.gid));
	}
	if (in.valid & (FATTR_ATIME | FATTR_ATIME_NOW))
		attr.ia_valid |= ATTR_ATIME;
	if (in.valid & FATTR_ATIME) {
		attr.ia_valid |= ATTR_ATIME_SET;
		attr.ia_atime.tv_sec = in.atime;
		attr.ia_atime.tv_nsec = in.atimensec;
	}
	if (in.valid & (FATTR_MTIME | FATTR_MTIME_NOW))
		attr.ia_valid |= ATTR_MTIME;
	if (in.valid & FATTR_MTIME) {
		attr.ia_valid |= ATTR_MTIME_SET;
		attr.ia_mtime.tv_sec = in.mtime;
		attr.ia_mtime.tv_nsec = in.mtimensec;
	}
	if (attr.ia_valid) {
		attr.ia_valid |= ATTR_CTIME;
		inode_lock(d_inode(dentry));
		err = notify_change(&nop_mnt_idmap, dentry, &attr, NULL);
		inode_unlock(d_inode(dentry));
	}
	mnt_drop_write(fs->mnt);
	if (!err)
		err = vgf_getattr_dentry(fs, dentry, &out.attr);
	return vgf_reply(req, err, &out, sizeof(out));
}

/* Open a file and return its new handle. */
static int vgf_open_file(struct vduse_guest_fs *fs, struct dentry *dentry,
			 int flags, u64 *fh)
{
	struct path path = { .mnt = fs->mnt, .dentry = dentry };
	struct file *file;
	u32 id;
	int err;

	flags &= O_ACCMODE | O_APPEND | O_DIRECTORY;
	file = dentry_open(&path, flags | O_LARGEFILE, current_cred());
	if (IS_ERR(file))
		return PTR_ERR(file);
	mutex_lock(&fs->lock);
	err = xa_alloc(&fs->files, &id, file, XA_LIMIT(1, U32_MAX), GFP_KERNEL);
	mutex_unlock(&fs->lock);
	if (err) {
		fput(file);
		return err;
	}
	*fh = id;
	return 0;
}

static u32 vgf_open(struct vgf_req *req, struct dentry *dentry, bool dir)
{
	struct fuse_open_out out = {};
	struct fuse_open_in in;
	int err;

	if (vgf_in(req, &in, sizeof(in)))
		return vgf_reply(req, -EINVAL, NULL, 0);
	if (dir)
		in.flags = O_RDONLY | O_DIRECTORY;
	else if (d_is_dir(dentry))
		return vgf_reply(req, -EISDIR, NULL, 0);
	err = vgf_open_file(req->fs, dentry, in.flags, &out.fh);
	return vgf_reply(req, err, &out, sizeof(out));
}

static u32 vgf_release(struct vgf_req *req)
{
	struct vduse_guest_fs *fs = req->fs;
	struct fuse_release_in in;
	struct file *file = NULL;

	if (vgf_in(req, &in, sizeof(in)))
		return vgf_reply(req, -EINVAL, NULL, 0);
	if (in.fh <= ULONG_MAX) {
		mutex_lock(&fs->lock);
		file = xa_erase(&fs->files, in.fh);
		mutex_unlock(&fs->lock);
	}
	if (!file)
		return vgf_reply(req, -EBADF, NULL, 0);
	fput(file);
	return vgf_reply(req, 0, NULL, 0);
}

static u32 vgf_read(struct vgf_req *req)
{
	size_t hdr = sizeof(struct fuse_out_header);
	struct fuse_read_in in;
	struct iov_iter it;
	struct file *file;
	loff_t pos;
	ssize_t n;

	if (vgf_in(req, &in, sizeof(in)))
		return vgf_reply(req, -EINVAL, NULL, 0);
	if (in.size > req->out_size - hdr)
		return vgf_reply(req, -EINVAL, NULL, 0);
	file = vgf_file_get(req->fs, in.fh);
	if (!file)
		return vgf_reply(req, -EBADF, NULL, 0);
	iov_iter_kvec(&it, ITER_DEST, req->wiov.iov, req->wiov.used,
		      req->out_size);
	iov_iter_advance(&it, hdr);
	iov_iter_truncate(&it, in.size);
	pos = in.offset;
	n = vfs_iter_read(file, &it, &pos, 0);
	fput(file);
	if (n < 0)
		return vgf_reply_len(req, n, 0);
	return vgf_reply_len(req, 0, n);
}

static int vgf_kill_suidgid(struct file *file)
{
	struct dentry *dentry = file->f_path.dentry;
	struct inode *inode = d_inode(dentry);
	struct iattr attr = { .ia_valid = ATTR_MODE | ATTR_CTIME };
	int err;

	if (vgf_kill_mode(READ_ONCE(inode->i_mode)) == inode->i_mode)
		return 0;
	err = mnt_want_write_file(file);
	if (err)
		return err;
	inode_lock(inode);
	attr.ia_mode = vgf_kill_mode(inode->i_mode);
	err = notify_change(&nop_mnt_idmap, dentry, &attr, NULL);
	inode_unlock(inode);
	mnt_drop_write_file(file);
	return err;
}

static u32 vgf_write(struct vgf_req *req)
{
	struct fuse_write_out out = {};
	struct fuse_write_in in;
	struct file *file;
	loff_t pos;
	ssize_t n;

	if (vgf_in(req, &in, sizeof(in)) ||
	    in.size > iov_iter_count(&req->in))
		return vgf_reply(req, -EINVAL, NULL, 0);
	file = vgf_file_get(req->fs, in.fh);
	if (!file)
		return vgf_reply(req, -EBADF, NULL, 0);
	iov_iter_truncate(&req->in, in.size);
	if (in.write_flags & FUSE_WRITE_KILL_SUIDGID) {
		n = vgf_kill_suidgid(file);
		if (n) {
			fput(file);
			return vgf_reply(req, n, NULL, 0);
		}
	}
	pos = in.offset;
	n = vfs_iter_write(file, &req->in, &pos, 0);
	fput(file);
	if (n < 0)
		return vgf_reply(req, n, NULL, 0);
	out.size = n;
	return vgf_reply(req, 0, &out, sizeof(out));
}

static u32 vgf_fsync(struct vgf_req *req)
{
	struct fuse_fsync_in in;
	struct file *file;
	int err;

	if (vgf_in(req, &in, sizeof(in)))
		return vgf_reply(req, -EINVAL, NULL, 0);
	file = vgf_file_get(req->fs, in.fh);
	if (!file)
		return vgf_reply(req, -EBADF, NULL, 0);
	err = vfs_fsync(file, in.fsync_flags & FUSE_FSYNC_FDATASYNC);
	fput(file);
	return vgf_reply(req, err, NULL, 0);
}

struct vgf_readdir {
	struct dir_context ctx;
	char *buf;
	size_t size;
	size_t used;
	/* The offset in buf of the last entry, whose off is not set yet. */
	size_t last;
	bool have_last;
};

/*
 * An entry's off is the position to read the next entry from, which is the
 * position of the entry that follows, or of the end of the directory.
 */
static bool vgf_filldir(struct dir_context *ctx, const char *name, int namelen,
			loff_t offset, u64 ino, unsigned int type)
{
	struct vgf_readdir *rd = container_of(ctx, struct vgf_readdir, ctx);
	size_t reclen = FUSE_DIRENT_ALIGN(FUSE_NAME_OFFSET + namelen);
	struct fuse_dirent *d;

	if (rd->have_last)
		((struct fuse_dirent *)(rd->buf + rd->last))->off = offset;
	if (reclen > rd->size - rd->used)
		return false;
	d = (struct fuse_dirent *)(rd->buf + rd->used);
	memset(d, 0, reclen);
	d->ino = ino;
	d->namelen = namelen;
	d->type = type;
	memcpy(d->name, name, namelen);
	rd->last = rd->used;
	rd->have_last = true;
	rd->used += reclen;
	return true;
}

static u32 vgf_readdir(struct vgf_req *req)
{
	size_t hdr = sizeof(struct fuse_out_header);
	struct vgf_readdir rd = { .ctx.actor = vgf_filldir };
	struct fuse_read_in in;
	struct file *file;
	loff_t pos;
	int err;

	if (vgf_in(req, &in, sizeof(in)))
		return vgf_reply(req, -EINVAL, NULL, 0);
	rd.size = min_t(size_t, in.size, req->out_size - hdr);
	rd.size = min_t(size_t, rd.size, VGF_MAX_PAGES * PAGE_SIZE);
	file = vgf_file_get(req->fs, in.fh);
	if (!file)
		return vgf_reply(req, -EBADF, NULL, 0);
	rd.buf = kvmalloc(rd.size ?: 1, GFP_KERNEL);
	if (!rd.buf) {
		fput(file);
		return vgf_reply(req, -ENOMEM, NULL, 0);
	}
	/* One queue work at a time serves the requests, and so the file. */
	pos = vfs_llseek(file, in.offset, SEEK_SET);
	err = pos < 0 ? pos : 0;
	if (!err)
		err = iterate_dir(file, &rd.ctx);
	if (!err && rd.have_last)
		((struct fuse_dirent *)(rd.buf + rd.last))->off = rd.ctx.pos;
	fput(file);
	if (!err && rd.used)
		err = vgf_out(req, hdr, rd.buf, rd.used);
	kvfree(rd.buf);
	return vgf_reply_len(req, err, rd.used);
}

/*
 * Write what the file system has cached to the disk, which the host asks
 * for with SYNCFS, and when it unmounts, with DESTROY.
 */
static u32 vgf_syncfs(struct vgf_req *req)
{
	struct super_block *sb = req->fs->mnt->mnt_sb;
	int err;

	down_read(&sb->s_umount);
	err = sync_filesystem(sb);
	up_read(&sb->s_umount);
	return vgf_reply(req, err, NULL, 0);
}

static u32 vgf_statfs_req(struct vgf_req *req)
{
	struct path path = { .mnt = req->fs->mnt, .dentry = req->fs->mnt->mnt_root };
	struct fuse_statfs_out out = {};
	struct kstatfs st;
	int err;

	err = vfs_statfs(&path, &st);
	if (!err) {
		out.st.blocks = st.f_blocks;
		out.st.bfree = st.f_bfree;
		out.st.bavail = st.f_bavail;
		out.st.files = st.f_files;
		out.st.ffree = st.f_ffree;
		out.st.bsize = st.f_bsize;
		out.st.namelen = st.f_namelen;
		out.st.frsize = st.f_frsize;
	}
	return vgf_reply(req, err, &out, sizeof(out));
}

static u32 vgf_readlink(struct vgf_req *req, struct dentry *dentry)
{
	DEFINE_DELAYED_CALL(done);
	const char *link;
	size_t len;
	int err;

	link = vfs_get_link(dentry, &done);
	if (IS_ERR(link))
		return vgf_reply(req, PTR_ERR(link), NULL, 0);
	len = strlen(link);
	err = len > req->out_size - sizeof(struct fuse_out_header) ? -ERANGE : 0;
	if (!err)
		err = vgf_out(req, sizeof(struct fuse_out_header), link, len);
	do_delayed_call(&done);
	return vgf_reply_len(req, err, len);
}

/*
 * Create a regular file, a directory or a symlink named name in parent, and
 * fill an entry for it.
 */
static int vgf_make(struct vgf_req *req, struct dentry *parent,
		    const char *name, umode_t mode, const char *target,
		    bool excl, struct fuse_entry_out *entry,
		    struct dentry **created)
{
	struct vduse_guest_fs *fs = req->fs;
	struct dentry *dentry;
	const struct cred *old;
	int err;

	err = vgf_check_name(name);
	if (err)
		return err;
	err = mnt_want_write(fs->mnt);
	if (err)
		return err;
	old = vgf_as_caller(req);
	if (IS_ERR(old)) {
		err = PTR_ERR(old);
		goto drop;
	}

	dentry = start_creating(&nop_mnt_idmap, parent, &QSTR(name));
	if (IS_ERR(dentry)) {
		err = PTR_ERR(dentry);
		goto revert;
	}
	if (d_is_positive(dentry)) {
		err = excl || !S_ISREG(mode) || !d_is_reg(dentry) ? -EEXIST : 0;
	} else if (S_ISDIR(mode)) {
		dentry = vfs_mkdir(&nop_mnt_idmap, d_inode(parent), dentry, mode,
				   NULL);
		err = PTR_ERR_OR_ZERO(dentry);
	} else if (S_ISLNK(mode)) {
		err = vfs_symlink(&nop_mnt_idmap, d_inode(parent), dentry,
				  target, NULL);
	} else {
		err = vfs_create(&nop_mnt_idmap, dentry, mode, NULL);
	}
	dentry = end_creating_keep(dentry);
	if (!err && !IS_ERR(dentry))
		err = vgf_entry(fs, dentry, entry);
	if (!err && created)
		*created = dget(dentry);
	if (!IS_ERR(dentry))
		dput(dentry);
revert:
	vgf_as_server(old);
drop:
	mnt_drop_write(fs->mnt);
	return err;
}

static u32 vgf_mkdir_req(struct vgf_req *req, struct dentry *parent)
{
	struct fuse_entry_out out;
	struct fuse_mkdir_in in;
	const char *name;
	char *buf;
	int err;

	if (vgf_in(req, &in, sizeof(in)))
		return vgf_reply(req, -EINVAL, NULL, 0);
	buf = vgf_in_names(req, &name, 1);
	if (IS_ERR(buf))
		return vgf_reply(req, PTR_ERR(buf), NULL, 0);
	err = vgf_make(req, parent, name, S_IFDIR | (in.mode & VGF_MODE_BITS), NULL,
		       true, &out, NULL);
	kfree(buf);
	return vgf_reply(req, err, &out, sizeof(out));
}

/* Only regular files can be made, which FUSE asks for with MKNOD. */
static u32 vgf_mknod(struct vgf_req *req, struct dentry *parent)
{
	struct fuse_entry_out out;
	struct fuse_mknod_in in;
	const char *name;
	char *buf;
	int err;

	if (vgf_in(req, &in, sizeof(in)))
		return vgf_reply(req, -EINVAL, NULL, 0);
	if (!S_ISREG(in.mode))
		return vgf_reply(req, -EPERM, NULL, 0);
	buf = vgf_in_names(req, &name, 1);
	if (IS_ERR(buf))
		return vgf_reply(req, PTR_ERR(buf), NULL, 0);
	err = vgf_make(req, parent, name, S_IFREG | (in.mode & VGF_MODE_BITS), NULL,
		       true, &out, NULL);
	kfree(buf);
	return vgf_reply(req, err, &out, sizeof(out));
}

static u32 vgf_symlink_req(struct vgf_req *req, struct dentry *parent)
{
	struct fuse_entry_out out;
	const char *names[2];
	char *buf;
	int err;

	buf = vgf_in_names(req, names, 2);
	if (IS_ERR(buf))
		return vgf_reply(req, PTR_ERR(buf), NULL, 0);
	err = vgf_make(req, parent, names[0], S_IFLNK | 0777, names[1], true,
		       &out, NULL);
	kfree(buf);
	return vgf_reply(req, err, &out, sizeof(out));
}

static u32 vgf_create_req(struct vgf_req *req, struct dentry *parent)
{
	struct {
		struct fuse_entry_out entry;
		struct fuse_open_out open;
	} out = {};
	struct fuse_create_in in;
	struct dentry *created = NULL;
	const char *name;
	char *buf;
	int err;

	if (vgf_in(req, &in, sizeof(in)))
		return vgf_reply(req, -EINVAL, NULL, 0);
	buf = vgf_in_names(req, &name, 1);
	if (IS_ERR(buf))
		return vgf_reply(req, PTR_ERR(buf), NULL, 0);
	err = vgf_make(req, parent, name, S_IFREG | (in.mode & VGF_MODE_BITS), NULL,
		       in.flags & O_EXCL, &out.entry, &created);
	kfree(buf);
	if (!err) {
		err = vgf_open_file(req->fs, created, in.flags, &out.open.fh);
		/* The host never gets the entry, which counted as a lookup. */
		if (err)
			vgf_node_forget(req->fs, out.entry.nodeid, 1);
	}
	if (created)
		dput(created);
	return vgf_reply(req, err, &out, sizeof(out));
}

static u32 vgf_link(struct vgf_req *req, struct dentry *parent)
{
	struct vduse_guest_fs *fs = req->fs;
	struct dentry *old, *dentry;
	struct fuse_entry_out out;
	struct fuse_link_in in;
	const struct cred *cred;
	const char *name;
	char *buf;
	int err;

	if (vgf_in(req, &in, sizeof(in)))
		return vgf_reply(req, -EINVAL, NULL, 0);
	buf = vgf_in_names(req, &name, 1);
	if (IS_ERR(buf))
		return vgf_reply(req, PTR_ERR(buf), NULL, 0);
	err = vgf_check_name(name);
	if (err)
		goto free;
	old = vgf_node_dentry(fs, in.oldnodeid);
	if (IS_ERR(old)) {
		err = PTR_ERR(old);
		goto free;
	}
	err = mnt_want_write(fs->mnt);
	if (err)
		goto put;
	cred = vgf_as_caller(req);
	if (IS_ERR(cred)) {
		err = PTR_ERR(cred);
		goto drop;
	}
	dentry = start_creating(&nop_mnt_idmap, parent, &QSTR(name));
	if (IS_ERR(dentry)) {
		err = PTR_ERR(dentry);
		goto revert;
	}
	err = d_is_positive(dentry) ? -EEXIST :
	      vfs_link(old, &nop_mnt_idmap, d_inode(parent), dentry, NULL);
	dentry = end_creating_keep(dentry);
	if (!err)
		err = vgf_entry(fs, dentry, &out);
	dput(dentry);
revert:
	vgf_as_server(cred);
drop:
	mnt_drop_write(fs->mnt);
put:
	dput(old);
free:
	kfree(buf);
	return vgf_reply(req, err, &out, sizeof(out));
}

static u32 vgf_remove(struct vgf_req *req, struct dentry *parent, bool dir)
{
	struct vduse_guest_fs *fs = req->fs;
	struct dentry *dentry;
	const char *name;
	char *buf;
	int err;

	buf = vgf_in_names(req, &name, 1);
	if (IS_ERR(buf))
		return vgf_reply(req, PTR_ERR(buf), NULL, 0);
	err = vgf_check_name(name);
	if (err)
		goto free;
	err = mnt_want_write(fs->mnt);
	if (err)
		goto free;
	dentry = start_removing(&nop_mnt_idmap, parent, &QSTR(name));
	if (IS_ERR(dentry)) {
		err = PTR_ERR(dentry);
		goto drop;
	}
	if (dir)
		err = vfs_rmdir(&nop_mnt_idmap, d_inode(parent), dentry, NULL);
	else
		err = vfs_unlink(&nop_mnt_idmap, d_inode(parent), dentry, NULL);
	end_removing(dentry);
drop:
	mnt_drop_write(fs->mnt);
free:
	kfree(buf);
	return vgf_reply(req, err, NULL, 0);
}

static u32 vgf_rename_req(struct vgf_req *req, struct dentry *parent,
			  bool flags)
{
	struct vduse_guest_fs *fs = req->fs;
	struct renamedata rd = {
		.mnt_idmap = &nop_mnt_idmap,
		.old_parent = parent,
	};
	struct fuse_rename2_in in = {};
	const char *names[2];
	char *buf;
	int err;

	if (vgf_in(req, &in, flags ? sizeof(struct fuse_rename2_in) :
				     sizeof(struct fuse_rename_in)))
		return vgf_reply(req, -EINVAL, NULL, 0);
	if (in.flags & ~(RENAME_NOREPLACE | RENAME_EXCHANGE))
		return vgf_reply(req, -EINVAL, NULL, 0);
	buf = vgf_in_names(req, names, 2);
	if (IS_ERR(buf))
		return vgf_reply(req, PTR_ERR(buf), NULL, 0);
	err = vgf_check_name(names[0]) ?: vgf_check_name(names[1]);
	if (err)
		goto free;
	rd.new_parent = vgf_node_dentry(fs, in.newdir);
	if (IS_ERR(rd.new_parent)) {
		err = PTR_ERR(rd.new_parent);
		goto free;
	}
	err = -ENOTDIR;
	if (!d_can_lookup(rd.new_parent))
		goto put;
	rd.flags = in.flags;
	err = mnt_want_write(fs->mnt);
	if (err)
		goto put;
	err = start_renaming(&rd, 0, &QSTR(names[0]), &QSTR(names[1]));
	if (!err) {
		err = vfs_rename(&rd);
		end_renaming(&rd);
	}
	mnt_drop_write(fs->mnt);
put:
	dput(rd.new_parent);
free:
	kfree(buf);
	return vgf_reply(req, err, NULL, 0);
}

/* Carry out a request on the request queue and return the reply's length. */
static u32 vgf_handle(struct vgf_req *req)
{
	struct dentry *dentry;
	u32 len;

	switch (req->ih.opcode) {
	case FUSE_INIT:
		return vgf_init(req);
	case FUSE_DESTROY:
		/* The host forgets every node and file when it unmounts. */
		len = vgf_syncfs(req);
		vgf_drop_all(req->fs, false);
		return len;
	case FUSE_SYNCFS:
		return vgf_syncfs(req);
	case FUSE_FLUSH:
		return vgf_reply(req, 0, NULL, 0);
	case FUSE_STATFS:
		return vgf_statfs_req(req);
	case FUSE_RELEASE:
	case FUSE_RELEASEDIR:
		return vgf_release(req);
	case FUSE_READ:
		return vgf_read(req);
	case FUSE_WRITE:
		return vgf_write(req);
	case FUSE_FSYNC:
	case FUSE_FSYNCDIR:
		return vgf_fsync(req);
	case FUSE_READDIR:
		return vgf_readdir(req);
	}

	/* The rest act on the node that the header names. */
	dentry = vgf_node_dentry(req->fs, req->ih.nodeid);
	if (IS_ERR(dentry))
		return vgf_reply(req, PTR_ERR(dentry), NULL, 0);
	switch (req->ih.opcode) {
	case FUSE_LOOKUP:
	case FUSE_MKDIR:
	case FUSE_MKNOD:
	case FUSE_SYMLINK:
	case FUSE_CREATE:
	case FUSE_LINK:
	case FUSE_UNLINK:
	case FUSE_RMDIR:
	case FUSE_RENAME:
	case FUSE_RENAME2:
		if (!d_can_lookup(dentry)) {
			dput(dentry);
			return vgf_reply(req, -ENOTDIR, NULL, 0);
		}
	}
	switch (req->ih.opcode) {
	case FUSE_LOOKUP:
		len = vgf_lookup(req, dentry);
		break;
	case FUSE_GETATTR:
		len = vgf_getattr_req(req, dentry);
		break;
	case FUSE_SETATTR:
		len = vgf_setattr(req, dentry);
		break;
	case FUSE_OPEN:
		len = vgf_open(req, dentry, false);
		break;
	case FUSE_OPENDIR:
		len = vgf_open(req, dentry, true);
		break;
	case FUSE_READLINK:
		len = vgf_readlink(req, dentry);
		break;
	case FUSE_MKDIR:
		len = vgf_mkdir_req(req, dentry);
		break;
	case FUSE_MKNOD:
		len = vgf_mknod(req, dentry);
		break;
	case FUSE_SYMLINK:
		len = vgf_symlink_req(req, dentry);
		break;
	case FUSE_CREATE:
		len = vgf_create_req(req, dentry);
		break;
	case FUSE_LINK:
		len = vgf_link(req, dentry);
		break;
	case FUSE_UNLINK:
		len = vgf_remove(req, dentry, false);
		break;
	case FUSE_RMDIR:
		len = vgf_remove(req, dentry, true);
		break;
	case FUSE_RENAME:
		len = vgf_rename_req(req, dentry, false);
		break;
	case FUSE_RENAME2:
		len = vgf_rename_req(req, dentry, true);
		break;
	default:
		len = vgf_reply(req, -ENOSYS, NULL, 0);
		break;
	}
	dput(dentry);
	return len;
}

/* The high-priority queue carries forgets, which get no reply. */
static void vgf_handle_hiprio(struct vgf_req *req)
{
	struct fuse_batch_forget_in batch;
	struct fuse_forget_one one;
	struct fuse_forget_in in;
	u32 i;

	switch (req->ih.opcode) {
	case FUSE_FORGET:
		if (!vgf_in(req, &in, sizeof(in)))
			vgf_node_forget(req->fs, req->ih.nodeid, in.nlookup);
		break;
	case FUSE_BATCH_FORGET:
		if (vgf_in(req, &batch, sizeof(batch)))
			break;
		for (i = 0; i < batch.count; i++) {
			if (vgf_in(req, &one, sizeof(one)))
				break;
			vgf_node_forget(req->fs, one.nodeid, one.nlookup);
		}
		break;
	}
}

static void vgf_work(struct kthread_work *work)
{
	struct vgf_queue *q = container_of(work, struct vgf_queue, work);
	struct vduse_guest_fs *fs = q->fs;
	struct kvec rkvec[VGF_INLINE_IOVS], wkvec[VGF_INLINE_IOVS];
	struct vringh_kiov riov;
	struct vgf_req req = { .fs = fs };
	u16 head;
	u32 len;
	int r;

	wait_event(fs->dev_wq, smp_load_acquire(&fs->dev));
	vringh_kiov_init(&riov, rkvec, ARRAY_SIZE(rkvec));
	vringh_kiov_init(&req.wiov, wkvec, ARRAY_SIZE(wkvec));
	do {
		vduse_guest_notify_disable(fs->dev, q->index);
		while ((r = vduse_guest_getdesc(fs->dev, q->index, &riov,
						&req.wiov, &head)) > 0) {
			iov_iter_kvec(&req.in, ITER_SOURCE, riov.iov, riov.used,
				      vringh_kiov_length(&riov));
			req.out_size = vringh_kiov_length(&req.wiov);
			len = 0;
			if (vgf_in(&req, &req.ih, sizeof(req.ih))) {
				/* A request without a header gets no reply. */
			} else if (q->index == VGF_HIPRIO_QUEUE) {
				vgf_handle_hiprio(&req);
			} else if (req.out_size >= sizeof(struct fuse_out_header)) {
				len = vgf_handle(&req);
			}
			vduse_guest_complete(fs->dev, q->index, head, len);
			cond_resched();
		}
	} while (r >= 0 && !vduse_guest_notify_enable(fs->dev, q->index));
	vringh_kiov_cleanup(&riov);
	vringh_kiov_cleanup(&req.wiov);
}

static void vgf_kick(void *priv, unsigned int index)
{
	struct vduse_guest_fs *fs = priv;

	if (index < VGF_NUM_QUEUES)
		kthread_queue_work(fs->worker, &fs->queues[index].work);
}

static int vgf_start(void *priv)
{
	return 0;
}

/* A reset ends the host's mount, which forgets every node and file. */
static void vgf_stop(void *priv)
{
	struct vduse_guest_fs *fs = priv;
	unsigned int i;

	for (i = 0; i < VGF_NUM_QUEUES; i++)
		kthread_cancel_work_sync(&fs->queues[i].work);
	vgf_drop_all(fs, false);
}

struct vgf_worker_init {
	struct kthread_work work;
	int err;
};

static void vgf_worker_init(struct kthread_work *work)
{
	struct vgf_worker_init *init = container_of(work, typeof(*init), work);

	init->err = unshare_fs_struct();
	if (!init->err)
		current->fs->umask = 0;
}

/* Start a worker with its own umask of 0. */
static struct kthread_worker *vgf_worker_new(void)
{
	struct vgf_worker_init init = {};
	struct kthread_worker *worker;

	worker = kthread_run_worker(0, "vduse_fs");
	if (IS_ERR(worker))
		return worker;
	kthread_init_work(&init.work, vgf_worker_init);
	kthread_queue_work(worker, &init.work);
	kthread_flush_work(&init.work);
	if (init.err) {
		kthread_destroy_worker(worker);
		return ERR_PTR(init.err);
	}
	return worker;
}

const struct vduse_guest_backend_ops vduse_guest_fs_ops = {
	.type = "fs",
	.start = vgf_start,
	.stop = vgf_stop,
	.kick = vgf_kick,
};

struct vduse_guest_fs *vduse_guest_fs_new(struct vfsmount *mnt,
					  struct vduse_guest_config *cfg)
{
	struct vduse_guest_fs *fs;
	struct vgf_node *root;
	unsigned int i;
	int err;

	fs = kzalloc_obj(*fs);
	root = kzalloc_obj(*root);
	if (!fs || !root) {
		kfree(fs);
		kfree(root);
		return ERR_PTR(-ENOMEM);
	}
	fs->worker = vgf_worker_new();
	if (IS_ERR(fs->worker)) {
		err = PTR_ERR(fs->worker);
		kfree(fs);
		kfree(root);
		return ERR_PTR(err);
	}
	fs->mnt = mntget(mnt);
	init_waitqueue_head(&fs->dev_wq);
	mutex_init(&fs->lock);
	xa_init_flags(&fs->nodes, XA_FLAGS_ALLOC);
	xa_init(&fs->inodes);
	xa_init_flags(&fs->files, XA_FLAGS_ALLOC1);
	for (i = 0; i < VGF_NUM_QUEUES; i++) {
		fs->queues[i].fs = fs;
		fs->queues[i].index = i;
		kthread_init_work(&fs->queues[i].work, vgf_work);
	}

	root->dentry = dget(mnt->mnt_root);
	root->nlookup = 1;
	root->id = FUSE_ROOT_ID;
	err = xa_err(xa_store(&fs->nodes, FUSE_ROOT_ID, root, GFP_KERNEL));
	if (!err)
		err = xa_err(xa_store(&fs->inodes,
				      (unsigned long)d_inode(root->dentry),
				      root, GFP_KERNEL));
	if (err) {
		xa_destroy(&fs->nodes);
		dput(root->dentry);
		kfree(root);
		mntput(fs->mnt);
		kthread_destroy_worker(fs->worker);
		kfree(fs);
		return ERR_PTR(err);
	}

	fs->config.num_request_queues = cpu_to_le32(VGF_NUM_QUEUES - 1);
	cfg->device_id = VIRTIO_ID_FS;
	cfg->features = 0;
	cfg->num_queues = VGF_NUM_QUEUES;
	cfg->queue_sizes = vgf_queue_sizes;
	cfg->config = &fs->config;
	cfg->config_size = sizeof(fs->config);
	cfg->ephemeral = true;
	return fs;
}

void vduse_guest_fs_set_tag(struct vduse_guest_fs *fs, const char *tag)
{
	memset(fs->config.tag, 0, sizeof(fs->config.tag));
	memcpy(fs->config.tag, tag, min(strlen(tag), sizeof(fs->config.tag)));
}

void vduse_guest_fs_attach(struct vduse_guest_fs *fs,
			   struct vduse_guest_dev *dev)
{
	smp_store_release(&fs->dev, dev);
	wake_up_all(&fs->dev_wq);
}

void vduse_guest_fs_close(struct vduse_guest_fs *fs)
{
	unsigned int i;

	for (i = 0; i < VGF_NUM_QUEUES; i++)
		kthread_cancel_work_sync(&fs->queues[i].work);
	kthread_destroy_worker(fs->worker);
	vgf_drop_all(fs, true);
	xa_destroy(&fs->nodes);
	xa_destroy(&fs->inodes);
	xa_destroy(&fs->files);
	mntput(fs->mnt);
	kfree(fs);
}
