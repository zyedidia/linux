/* SPDX-License-Identifier: ((GPL-2.0 WITH Linux-syscall-note) OR BSD-3-Clause) */
#ifndef _UAPI_VDUSE_H_
#define _UAPI_VDUSE_H_

#include <linux/types.h>

#define VDUSE_BASE	0x81

/* The ioctls for control device (/dev/vduse/control) */

#define VDUSE_API_VERSION	0

/* VQ groups and ASID support */

#define VDUSE_API_VERSION_1	1

/* Shared memory regions. */

#define VDUSE_API_VERSION_2	2

/*
 * Get the version of VDUSE API that kernel supported (VDUSE_API_VERSION).
 * This is used for future extension.
 */
#define VDUSE_GET_API_VERSION	_IOR(VDUSE_BASE, 0x00, __u64)

/* Set the version of VDUSE API that userspace supported. */
#define VDUSE_SET_API_VERSION	_IOW(VDUSE_BASE, 0x01, __u64)

/**
 * struct vduse_dev_config - basic configuration of a VDUSE device
 * @name: VDUSE device name, needs to be NUL terminated
 * @vendor_id: virtio vendor id
 * @device_id: virtio device id
 * @features: virtio features
 * @vq_num: the number of virtqueues
 * @vq_align: the allocation alignment of virtqueue's metadata
 * @ngroups: number of vq groups that VDUSE device declares
 * @nas: number of address spaces that VDUSE device declares
 * @flags: VDUSE_DEV_F_* flags, if VDUSE_API_VERSION >= 2, and zero otherwise
 * @reserved: for future use, needs to be initialized to zero
 * @config_size: the size of the configuration space
 * @config: the buffer of the configuration space
 *
 * Structure used by VDUSE_CREATE_DEV ioctl to create VDUSE device.
 */
struct vduse_dev_config {
#define VDUSE_NAME_MAX	256
	char name[VDUSE_NAME_MAX];
	__u32 vendor_id;
	__u32 device_id;
	__u64 features;
	__u32 vq_num;
	__u32 vq_align;
	__u32 ngroups; /* if VDUSE_API_VERSION >= 1 */
	__u32 nas; /* if VDUSE_API_VERSION >= 1 */
	__u32 flags; /* if VDUSE_API_VERSION >= 2 */
	__u32 reserved[10];
	__u32 config_size;
	__u8 config[];
};

/*
 * An ephemeral device lives only as long as its creator serves it. When the
 * device's file is released, VDUSE fails the device's pending and later
 * messages, removes it from the vDPA bus and destroys it, and the file can
 * never be opened again. A device whose file was never opened goes the same
 * way when the control file that created it is released. Only a virtio-input,
 * virtio-blk or virtio-fs device may be ephemeral, every virtio-input device
 * must be, and the creator of an ephemeral device needs CAP_SYS_ADMIN. An
 * ephemeral virtio-blk device may offer only the SEG_MAX, RO, BLK_SIZE and
 * FLUSH device features, and an ephemeral virtio-input or virtio-fs device
 * none. The configuration of an ephemeral virtio-fs device, which holds the
 * tag that the host mounts it by, cannot be changed with VDUSE_DEV_SET_CONFIG.
 * An ephemeral device's queues hold 4 to 256 entries, and a virtio-fs device's
 * at least 64. An ephemeral device may raise at most 10 configuration
 * interrupts a second, beyond which VDUSE_DEV_INJECT_CONFIG_IRQ fails with
 * -EBUSY. Synchronous messages to an ephemeral device time out after 5 seconds
 * by default, and may wait 5 seconds in all until the driver's DRIVER_OK is
 * answered.
 */
#define VDUSE_DEV_F_EPHEMERAL	(1 << 0)

/* Create a VDUSE device which is represented by a char device (/dev/vduse/$NAME) */
#define VDUSE_CREATE_DEV	_IOW(VDUSE_BASE, 0x02, struct vduse_dev_config)

/*
 * Destroy a VDUSE device. Make sure there are no more references
 * to the char device (/dev/vduse/$NAME).
 */
#define VDUSE_DESTROY_DEV	_IOW(VDUSE_BASE, 0x03, char[VDUSE_NAME_MAX])

/* The ioctls for VDUSE device (/dev/vduse/$NAME) */

/**
 * struct vduse_iotlb_entry - entry of IOTLB to describe one IOVA region [start, last]
 * @offset: the mmap offset on returned file descriptor
 * @start: start of the IOVA region
 * @last: last of the IOVA region
 * @perm: access permission of the IOVA region
 *
 * Structure used by VDUSE_IOTLB_GET_FD ioctl to find an overlapped IOVA region.
 */
struct vduse_iotlb_entry {
	__u64 offset;
	__u64 start;
	__u64 last;
#define VDUSE_ACCESS_RO 0x1
#define VDUSE_ACCESS_WO 0x2
#define VDUSE_ACCESS_RW 0x3
	__u8 perm;
};

/*
 * Find the first IOVA region that overlaps with the range [start, last]
 * and return the corresponding file descriptor. Return -EINVAL means the
 * IOVA region doesn't exist. Caller should set start and last fields.
 */
#define VDUSE_IOTLB_GET_FD	_IOWR(VDUSE_BASE, 0x10, struct vduse_iotlb_entry)

/*
 * Get the negotiated virtio features. It's a subset of the features in
 * struct vduse_dev_config which can be accepted by virtio driver. It's
 * only valid after FEATURES_OK status bit is set.
 */
#define VDUSE_DEV_GET_FEATURES	_IOR(VDUSE_BASE, 0x11, __u64)

/**
 * struct vduse_config_data - data used to update configuration space
 * @offset: the offset from the beginning of configuration space
 * @length: the length to write to configuration space
 * @buffer: the buffer used to write from
 *
 * Structure used by VDUSE_DEV_SET_CONFIG ioctl to update device
 * configuration space.
 */
struct vduse_config_data {
	__u32 offset;
	__u32 length;
	__u8 buffer[];
};

/* Set device configuration space */
#define VDUSE_DEV_SET_CONFIG	_IOW(VDUSE_BASE, 0x12, struct vduse_config_data)

/*
 * Inject a config interrupt. It's usually used to notify virtio driver
 * that device configuration space has changed.
 */
#define VDUSE_DEV_INJECT_CONFIG_IRQ	_IO(VDUSE_BASE, 0x13)

/**
 * struct vduse_vq_config - basic configuration of a virtqueue
 * @index: virtqueue index
 * @max_size: the max size of virtqueue
 * @reserved1: for future use, needs to be initialized to zero
 * @group: virtqueue group
 * @reserved2: for future use, needs to be initialized to zero
 *
 * Structure used by VDUSE_VQ_SETUP ioctl to setup a virtqueue.
 */
struct vduse_vq_config {
	__u32 index;
	__u16 max_size;
	__u16 reserved1;
	__u32 group;
	__u16 reserved2[10];
};

/*
 * Setup the specified virtqueue. Make sure all virtqueues have been
 * configured before the device is attached to vDPA bus.
 */
#define VDUSE_VQ_SETUP		_IOW(VDUSE_BASE, 0x14, struct vduse_vq_config)

/**
 * struct vduse_vq_state_split - split virtqueue state
 * @avail_index: available index
 */
struct vduse_vq_state_split {
	__u16 avail_index;
};

/**
 * struct vduse_vq_state_packed - packed virtqueue state
 * @last_avail_counter: last driver ring wrap counter observed by device
 * @last_avail_idx: device available index
 * @last_used_counter: device ring wrap counter
 * @last_used_idx: used index
 */
struct vduse_vq_state_packed {
	__u16 last_avail_counter;
	__u16 last_avail_idx;
	__u16 last_used_counter;
	__u16 last_used_idx;
};

/**
 * struct vduse_vq_group_asid - virtqueue group ASID
 * @group: Index of the virtqueue group
 * @asid: Address space ID of the group
 */
struct vduse_vq_group_asid {
	__u32 group;
	__u32 asid;
};

/**
 * struct vduse_vq_info - information of a virtqueue
 * @index: virtqueue index
 * @num: the size of virtqueue
 * @desc_addr: address of desc area
 * @driver_addr: address of driver area
 * @device_addr: address of device area
 * @split: split virtqueue state
 * @packed: packed virtqueue state
 * @ready: ready status of virtqueue
 *
 * Structure used by VDUSE_VQ_GET_INFO ioctl to get virtqueue's information.
 */
struct vduse_vq_info {
	__u32 index;
	__u32 num;
	__u64 desc_addr;
	__u64 driver_addr;
	__u64 device_addr;
	union {
		struct vduse_vq_state_split split;
		struct vduse_vq_state_packed packed;
	};
	__u8 ready;
};

/* Get the specified virtqueue's information. Caller should set index field. */
#define VDUSE_VQ_GET_INFO	_IOWR(VDUSE_BASE, 0x15, struct vduse_vq_info)

/**
 * struct vduse_vq_eventfd - eventfd configuration for a virtqueue
 * @index: virtqueue index
 * @fd: eventfd, -1 means de-assigning the eventfd
 *
 * Structure used by VDUSE_VQ_SETUP_KICKFD ioctl to setup kick eventfd.
 */
struct vduse_vq_eventfd {
	__u32 index;
#define VDUSE_EVENTFD_DEASSIGN -1
	int fd;
};

/*
 * Setup kick eventfd for specified virtqueue. The kick eventfd is used
 * by VDUSE kernel module to notify userspace to consume the avail vring.
 */
#define VDUSE_VQ_SETUP_KICKFD	_IOW(VDUSE_BASE, 0x16, struct vduse_vq_eventfd)

/*
 * Inject an interrupt for specific virtqueue. It's used to notify virtio driver
 * to consume the used vring.
 */
#define VDUSE_VQ_INJECT_IRQ	_IOW(VDUSE_BASE, 0x17, __u32)

/**
 * struct vduse_iova_umem - userspace memory configuration for one IOVA region
 * @uaddr: start address of userspace memory, it must be aligned to page size
 * @iova: start of the IOVA region
 * @size: size of the IOVA region
 * @asid: Address space ID of the IOVA region
 * @reserved: for future use, needs to be initialized to zero
 *
 * Structure used by VDUSE_IOTLB_REG_UMEM and VDUSE_IOTLB_DEREG_UMEM
 * ioctls to register/de-register userspace memory for IOVA regions
 */
struct vduse_iova_umem {
	__u64 uaddr;
	__u64 iova;
	__u64 size;
	__u32 asid;
	__u32 reserved[5];
};

/* Register userspace memory for IOVA regions */
#define VDUSE_IOTLB_REG_UMEM	_IOW(VDUSE_BASE, 0x18, struct vduse_iova_umem)

/* De-register the userspace memory. Caller should set iova and size field. */
#define VDUSE_IOTLB_DEREG_UMEM	_IOW(VDUSE_BASE, 0x19, struct vduse_iova_umem)

/**
 * struct vduse_iova_info - information of one IOVA region
 * @start: start of the IOVA region
 * @last: last of the IOVA region
 * @capability: capability of the IOVA region
 * @asid: Address space ID of the IOVA region, only if device API version >= 1
 * @reserved: for future use, needs to be initialized to zero
 *
 * Structure used by VDUSE_IOTLB_GET_INFO ioctl to get information of
 * one IOVA region.
 */
struct vduse_iova_info {
	__u64 start;
	__u64 last;
#define VDUSE_IOVA_CAP_UMEM (1 << 0)
	__u64 capability;
	__u32 asid; /* Only if device API version >= 1 */
	__u32 reserved[5];
};

/*
 * Find the first IOVA region that overlaps with the range [start, last]
 * and return some information on it. Caller should set start and last fields.
 */
#define VDUSE_IOTLB_GET_INFO	_IOWR(VDUSE_BASE, 0x1a, struct vduse_iova_info)

/**
 * struct vduse_iotlb_entry_v2 - entry of IOTLB to describe one IOVA region
 *
 * @v1: the original vduse_iotlb_entry
 * @asid: address space ID of the IOVA region
 * @reserved: for future use, needs to be initialized to zero
 *
 * Structure used by VDUSE_IOTLB_GET_FD2 ioctl to find an overlapped IOVA region.
 */
struct vduse_iotlb_entry_v2 {
	__u64 offset;
	__u64 start;
	__u64 last;
	__u8 perm;
	__u8 padding[7];
	__u32 asid;
	__u32 reserved[11];
};

/*
 * Same as VDUSE_IOTLB_GET_FD but with vduse_iotlb_entry_v2 argument that
 * support extra fields.
 */
#define VDUSE_IOTLB_GET_FD2	_IOWR(VDUSE_BASE, 0x1b, struct vduse_iotlb_entry_v2)

/**
 * struct vduse_shm_config - a shared memory region of a VDUSE device
 * @id: the region's ID, as the device type defines it
 * @padding: needs to be initialized to zero
 * @size: the region's size, a nonzero multiple of the page size
 * @reserved: for future use, needs to be initialized to zero
 *
 * Structure used by VDUSE_SHM_SETUP ioctl to declare a shared memory region.
 * The region has no physical address. Its pages are ranges of memory files
 * that the device maps into it with VDUSE_SHM_MAP, and a fault in a range
 * that is not mapped sends a VDUSE_SHM_FAULT request to the device.
 */
struct vduse_shm_config {
	__u8 id;
	__u8 padding[7];
	__u64 size;
	__u32 reserved[4];
};

/*
 * Declare a shared memory region, if VDUSE_API_VERSION >= 2. Make sure all
 * regions have been declared before the device is attached to vDPA bus.
 */
#define VDUSE_SHM_SETUP		_IOW(VDUSE_BASE, 0x1c, struct vduse_shm_config)

/**
 * struct vduse_shm_file - a backing file of shared memory regions
 * @fd: a shmem or hugetlbfs file, open for writing, without a seal that
 *      forbids writes, or a VFIO dma-buf of one range of a BAR, open for
 *      writing
 * @index: the index that VDUSE_SHM_MAP names the file by, set by the ioctl
 * @reserved: for future use, needs to be initialized to zero
 *
 * Structure used by VDUSE_SHM_REG_FILE ioctl to register a backing file.
 */
struct vduse_shm_file {
	__s32 fd;
	__u32 index;
	__u32 reserved[4];
};

/*
 * Register a backing file of the shared memory regions, if VDUSE_API_VERSION
 * >= 2. VDUSE keeps the file until the device's file is closed, and a memory
 * file counts as mapped writable meanwhile, so that it cannot be sealed
 * against writes. Ranges of a VFIO dma-buf are mapped write-combined, and
 * VFIO's revocation of the dma-buf unmaps all of them. A map of the dma-buf
 * fails while it is revoked.
 */
#define VDUSE_SHM_REG_FILE	_IOWR(VDUSE_BASE, 0x1d, struct vduse_shm_file)

/**
 * struct vduse_shm_range - a range of a region and the file range behind it
 * @offset: the page-aligned offset of the range in the region
 * @size: the page-aligned size of the range
 * @file_offset: the page-aligned offset of the range in the file
 * @file: the index of a registered file
 * @reserved: for future use, needs to be initialized to zero
 */
struct vduse_shm_range {
	__u64 offset;
	__u64 size;
	__u64 file_offset;
	__u32 file;
	__u32 reserved[3];
};

/**
 * struct vduse_shm_map - ranges to map into a shared memory region
 * @id: the region
 * @padding: needs to be initialized to zero
 * @nr_ranges: the number of ranges
 * @ranges: the address of an array of struct vduse_shm_range
 * @reserved: for future use, needs to be initialized to zero
 *
 * Structure used by VDUSE_SHM_MAP ioctl.
 */
struct vduse_shm_map {
	__u8 id;
	__u8 padding[3];
	__u32 nr_ranges;
	__u64 ranges;
	__u32 reserved[4];
};

/*
 * Map ranges of files into a shared memory region, if VDUSE_API_VERSION >= 2.
 * Either every range is mapped or none is. A range must lie within the region
 * and its file, must be at most 4 GiB, and must not overlap a mapped range of
 * the region or of the file. VDUSE pins the file's folios behind each range,
 * and allocates a folio for a hole, until the range is unmapped. The driver's
 * mappings of the region use the folios write-back.
 */
#define VDUSE_SHM_MAP		_IOW(VDUSE_BASE, 0x1e, struct vduse_shm_map)

/**
 * struct vduse_shm_unmap - a range of a shared memory region to unmap
 * @id: the region
 * @padding: needs to be initialized to zero
 * @offset: the page-aligned offset in the region
 * @size: the page-aligned size
 * @reserved: for future use, needs to be initialized to zero
 *
 * Structure used by VDUSE_SHM_UNMAP ioctl.
 */
struct vduse_shm_unmap {
	__u8 id;
	__u8 padding[7];
	__u64 offset;
	__u64 size;
	__u32 reserved[4];
};

/*
 * Unmap every mapped range that lies within a range of a shared memory
 * region, if VDUSE_API_VERSION >= 2. A mapped range that lies partly within
 * it is an error. When the ioctl returns, the driver's mappings of the range
 * are gone and VDUSE has released the folios.
 */
#define VDUSE_SHM_UNMAP		_IOW(VDUSE_BASE, 0x1f, struct vduse_shm_unmap)


/* The control messages definition for read(2)/write(2) on /dev/vduse/$NAME */

/**
 * enum vduse_req_type - request type
 * @VDUSE_GET_VQ_STATE: get the state for specified virtqueue from userspace
 * @VDUSE_SET_STATUS: set the device status
 * @VDUSE_UPDATE_IOTLB: Notify userspace to update the memory mapping for
 *                      specified IOVA range via VDUSE_IOTLB_GET_FD ioctl
 * @VDUSE_SET_VQ_GROUP_ASID: Notify userspace to update the address space of a
 *                           virtqueue group.
 * @VDUSE_SHM_FAULT: Ask userspace to map a range of a shared memory region
 *                   that covers a faulting offset, or to refuse it
 * @VDUSE_SET_CONFIG: Pass a write of the driver to the configuration space
 *                    to userspace, which updates the configuration space
 *                    with VDUSE_DEV_SET_CONFIG as the device requires
 */
enum vduse_req_type {
	VDUSE_GET_VQ_STATE,
	VDUSE_SET_STATUS,
	VDUSE_UPDATE_IOTLB,
	VDUSE_SET_VQ_GROUP_ASID,
	VDUSE_SHM_FAULT,
	VDUSE_SET_CONFIG,
};

/**
 * struct vduse_vq_state - virtqueue state
 * @index: virtqueue index
 * @split: split virtqueue state
 * @packed: packed virtqueue state
 */
struct vduse_vq_state {
	__u32 index;
	union {
		struct vduse_vq_state_split split;
		struct vduse_vq_state_packed packed;
	};
};

/**
 * struct vduse_dev_status - device status
 * @status: device status
 */
struct vduse_dev_status {
	__u8 status;
};

/**
 * struct vduse_iova_range - IOVA range [start, last]
 * @start: start of the IOVA range
 * @last: last of the IOVA range
 */
struct vduse_iova_range {
	__u64 start;
	__u64 last;
};

/**
 * struct vduse_iova_range_v2 - IOVA range [start, last] if API_VERSION >= 1
 * @start: start of the IOVA range
 * @last: last of the IOVA range
 * @asid: address space ID of the IOVA range
 */
struct vduse_iova_range_v2 {
	__u64 start;
	__u64 last;
	__u32 asid;
	__u32 padding;
};

/**
 * struct vduse_shm_fault - a fault on an unmapped range of a region
 * @id: the region
 * @padding: padding
 * @offset: the page-aligned offset of the fault in the region
 *
 * The fault is retried once the request completes, and fails if the request
 * fails or the offset is still not mapped.
 */
struct vduse_shm_fault {
	__u8 id;
	__u8 padding[7];
	__u64 offset;
};

#define VDUSE_CONFIG_WRITE_MAX 64

/**
 * struct vduse_config_write - a write to the configuration space
 * @offset: the offset of the write in the configuration space
 * @length: the number of bytes written, at most VDUSE_CONFIG_WRITE_MAX
 * @data: the bytes written
 *
 * A device of VDUSE_API_VERSION >= 2 gets the driver's writes to its
 * configuration space, split into requests of at most VDUSE_CONFIG_WRITE_MAX
 * bytes. VDUSE drops a write that the device fails.
 */
struct vduse_config_write {
	__u32 offset;
	__u32 length;
	__u8 data[VDUSE_CONFIG_WRITE_MAX];
};

/**
 * struct vduse_dev_request - control request
 * @type: request type
 * @request_id: request id
 * @reserved: for future use
 * @vq_state: virtqueue state, only index field is available
 * @s: device status
 * @iova: IOVA range for updating
 * @iova_v2: IOVA range for updating if API_VERSION >= 1
 * @vq_group_asid: ASID of a virtqueue group
 * @shm_fault: fault on a shared memory region, if API_VERSION >= 2
 * @padding: padding
 *
 * Structure used by read(2) on /dev/vduse/$NAME.
 */
struct vduse_dev_request {
	__u32 type;
	__u32 request_id;
	__u32 reserved[4];
	union {
		struct vduse_vq_state vq_state;
		struct vduse_dev_status s;
		struct vduse_iova_range iova;
		/* Following members but padding exist only if vduse api
		 * version >= 1
		 */
		struct vduse_iova_range_v2 iova_v2;
		struct vduse_vq_group_asid vq_group_asid;
		struct vduse_shm_fault shm_fault;
		struct vduse_config_write config_write;
		__u32 padding[32];
	};
};

/**
 * struct vduse_dev_response - response to control request
 * @request_id: corresponding request id
 * @result: the result of request
 * @reserved: for future use, needs to be initialized to zero
 * @vq_state: virtqueue state
 * @padding: padding
 *
 * Structure used by write(2) on /dev/vduse/$NAME.
 */
struct vduse_dev_response {
	__u32 request_id;
#define VDUSE_REQ_RESULT_OK	0x00
#define VDUSE_REQ_RESULT_FAILED	0x01
	__u32 result;
	__u32 reserved[4];
	union {
		struct vduse_vq_state vq_state;
		__u32 padding[32];
	};
};

#endif /* _UAPI_VDUSE_H_ */
