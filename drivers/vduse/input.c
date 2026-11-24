// SPDX-License-Identifier: GPL-2.0

/*
 * Export each input device of the guest, such as a USB keyboard or mouse
 * behind a passed-through xHCI controller, to the host as a virtio-input
 * device of its own. The backend is an input handler: it connects to every
 * matching input device, creates an ephemeral VDUSE device for it at
 * runtime, answers the host driver's configuration queries from the
 * capabilities it recorded at connect, and forwards whole event frames. The
 * host's input core repeats keys itself, so repeats are dropped, and the
 * LED and sound events that the host sends on the status queue are applied
 * to the guest's device. The VDUSE device is created for the guest's input
 * device and closed when it goes, and the host removes it when the guest
 * closes it or dies.
 */

#define pr_fmt(fmt) "vduse-guest-input: " fmt

#include <linux/atomic.h>
#include <linux/bitmap.h>
#include <linux/bitops.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/vduse_guest.h>
#include <linux/vringh.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <uapi/linux/virtio_ids.h>
#include <uapi/linux/virtio_input.h>

#undef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX "vduse_input."

#define VIN_EVENTQ 0
#define VIN_STATUSQ 1
#define VIN_NUM_QUEUES 2
/*
 * The size of each queue, which is the number of event buffers that
 * virtio_input posts.
 */
#define VIN_QUEUE_SIZE 64
/* Bytes of a configuration string or bitmap. */
#define VIN_CFG_BYTES 128
#define VIN_NAME_MAX 64
#define VIN_CREATE_TRIES 5

static char *vin_prefix;
module_param_named(prefix, vin_prefix, charp, 0444);
MODULE_PARM_DESC(prefix, "Export input devices as VDUSE devices named <prefix>.<n>");

static unsigned int vin_max = 16;
module_param_named(max, vin_max, uint, 0444);
MODULE_PARM_DESC(max, "The largest number of input devices to export (default: 16)");

static char *vin_match = "usb";
module_param_named(match, vin_match, charp, 0444);
MODULE_PARM_DESC(match, "Export only USB input devices (usb, the default) or every one (all)");

/* The answers to the host driver's configuration queries. */
struct vin_caps {
	char name[VIN_CFG_BYTES];
	u8 name_size;
	char serial[VIN_CFG_BYTES];
	u8 serial_size;
	struct virtio_input_devids ids;
	u8 prop[VIN_CFG_BYTES];
	u8 prop_size;
	u8 bits[EV_CNT][VIN_CFG_BYTES];
	u8 bits_size[EV_CNT];
	bool rep;
	struct virtio_input_absinfo abs[ABS_CNT];
};

/* A buffer of the host's that receives one event. */
struct vin_buf {
	u16 head;
	struct virtio_input_event *ev;
};

struct vin_stats {
	atomic64_t events;
	atomic64_t frames;
	atomic64_t repeats;
	atomic64_t fifo_events;
	atomic64_t frames_dropped;
	atomic64_t resyncs;
	atomic64_t status;
	atomic64_t status_ignored;
	atomic64_t bad_desc;
};

struct vin_dev {
	struct input_handle handle;
	int id;
	char name[VIN_NAME_MAX];

	/*
	 * The VDUSE device, set once vduse_guest_create() returns. Its
	 * messages can start before that, so the backend's callbacks wait for
	 * it.
	 */
	struct vduse_guest_dev *vdev;
	bool create_done;
	wait_queue_head_t create_wq;
	struct delayed_work create_work;
	/* The failed creations so far, which are retried a few times. */
	unsigned int create_tries;

	struct vin_caps *caps;
	/* The configuration space, which only the message work changes. */
	struct virtio_input_config config;

	/*
	 * Lock protects the fields from running to batch_size. The input core
	 * calls the handler's events with the device's event_lock held, which
	 * is taken before lock.
	 */
	spinlock_t lock;
	bool running;
	/* The device's state goes to the host at start and after drops. */
	bool sync;
	bool resync;
	struct vin_buf bufs[VIN_QUEUE_SIZE];
	unsigned int nr_bufs;
	/* Events that wait for the host's buffers, as many as a state frame. */
	struct virtio_input_event *fifo;
	unsigned int fifo_size;
	unsigned int fifo_head;
	unsigned int fifo_len;
	/* The keys and switches as the host last heard of them. */
	unsigned long sent_key[BITS_TO_LONGS(KEY_CNT)];
	unsigned long sent_sw[BITS_TO_LONGS(SW_CNT)];
	struct vring_used_elem used[VIN_QUEUE_SIZE];
	/* Events of one batch or one state frame, before they are sent. */
	struct virtio_input_event *batch;
	unsigned int batch_size;

	struct work_struct event_work;
	struct work_struct status_work;
	struct vin_stats stats;
};

static DEFINE_MUTEX(vin_lock);
static unsigned long *vin_ids;
static unsigned int vin_nr_devs;
static atomic64_t vin_created, vin_removed, vin_skipped;

static const struct vduse_guest_backend_ops vin_ops;

/* Wait for vduse_guest_create() to return, and give its device. */
static struct vduse_guest_dev *vin_vdev(struct vin_dev *vd)
{
	wait_event(vd->create_wq, smp_load_acquire(&vd->create_done));
	return vd->vdev;
}

/*
 * Copy a bitmap into the configuration's layout, whose first byte holds
 * bits 0 to 7, and return its size, the number of bytes up to its highest
 * set bit.
 */
static u8 vin_bitmap(u8 *out, const unsigned long *bits, unsigned int nbits)
{
	unsigned int bit;
	u8 size = 0;

	nbits = min(nbits, VIN_CFG_BYTES * 8);
	for_each_set_bit(bit, bits, nbits) {
		out[bit / 8] |= BIT(bit % 8);
		size = bit / 8 + 1;
	}
	return size;
}

static u8 vin_string(char *out, const char *s)
{
	if (!s)
		return 0;
	return strscpy_pad(out, s, VIN_CFG_BYTES) < 0 ? VIN_CFG_BYTES - 1 :
							strlen(out);
}

/*
 * Record the device's capabilities, which cannot change once it is
 * registered. Force feedback and power events have no place in
 * virtio-input, and repeats are only reported as present.
 */
static void vin_record_caps(struct vin_caps *c, struct input_dev *idev)
{
	unsigned int i;

	c->name_size = vin_string(c->name, idev->name);
	c->serial_size = vin_string(c->serial, idev->uniq);
	c->ids.bustype = cpu_to_le16(idev->id.bustype);
	c->ids.vendor = cpu_to_le16(idev->id.vendor);
	c->ids.product = cpu_to_le16(idev->id.product);
	c->ids.version = cpu_to_le16(idev->id.version);
	c->prop_size = vin_bitmap(c->prop, idev->propbit, INPUT_PROP_CNT);

#define VIN_BITS(type, field, cnt)					\
	do {								\
		if (test_bit(type, idev->evbit))			\
			c->bits_size[type] = vin_bitmap(c->bits[type],	\
							idev->field, cnt); \
	} while (0)
	VIN_BITS(EV_KEY, keybit, KEY_CNT);
	VIN_BITS(EV_REL, relbit, REL_CNT);
	VIN_BITS(EV_ABS, absbit, ABS_CNT);
	VIN_BITS(EV_MSC, mscbit, MSC_CNT);
	VIN_BITS(EV_SW, swbit, SW_CNT);
	VIN_BITS(EV_LED, ledbit, LED_CNT);
	VIN_BITS(EV_SND, sndbit, SND_CNT);
#undef VIN_BITS
	c->rep = test_bit(EV_REP, idev->evbit);

	if (!test_bit(EV_ABS, idev->evbit) || !idev->absinfo)
		return;
	for (i = 0; i < ABS_CNT; i++) {
		const struct input_absinfo *a = &idev->absinfo[i];

		if (!test_bit(i, idev->absbit))
			continue;
		c->abs[i].min = cpu_to_le32(a->minimum);
		c->abs[i].max = cpu_to_le32(a->maximum);
		c->abs[i].fuzz = cpu_to_le32(a->fuzz);
		c->abs[i].flat = cpu_to_le32(a->flat);
		c->abs[i].res = cpu_to_le32(a->resolution);
	}
}

/* Fill size and the union for the current select and subsel. */
static void vin_fill_config(struct vin_dev *vd)
{
	struct virtio_input_config *cfg = &vd->config;
	const struct vin_caps *c = vd->caps;
	u8 sub = cfg->subsel;

	cfg->size = 0;
	memset(cfg->reserved, 0, sizeof(cfg->reserved));
	memset(&cfg->u, 0, sizeof(cfg->u));

	switch (cfg->select) {
	case VIRTIO_INPUT_CFG_ID_NAME:
		if (!sub) {
			memcpy(cfg->u.string, c->name, c->name_size);
			cfg->size = c->name_size;
		}
		break;
	case VIRTIO_INPUT_CFG_ID_SERIAL:
		if (!sub) {
			memcpy(cfg->u.string, c->serial, c->serial_size);
			cfg->size = c->serial_size;
		}
		break;
	case VIRTIO_INPUT_CFG_ID_DEVIDS:
		if (!sub) {
			cfg->u.ids = c->ids;
			cfg->size = sizeof(c->ids);
		}
		break;
	case VIRTIO_INPUT_CFG_PROP_BITS:
		if (!sub) {
			memcpy(cfg->u.bitmap, c->prop, c->prop_size);
			cfg->size = c->prop_size;
		}
		break;
	case VIRTIO_INPUT_CFG_EV_BITS:
		switch (sub) {
		case EV_KEY:
		case EV_REL:
		case EV_ABS:
		case EV_MSC:
		case EV_SW:
		case EV_LED:
		case EV_SND:
			memcpy(cfg->u.bitmap, c->bits[sub], c->bits_size[sub]);
			cfg->size = c->bits_size[sub];
			break;
		case EV_REP:
			/* The host repeats keys itself, from this bit alone. */
			cfg->size = c->rep;
			break;
		}
		break;
	case VIRTIO_INPUT_CFG_ABS_INFO:
		if (sub < ABS_CNT && (c->bits[EV_ABS][sub / 8] & BIT(sub % 8))) {
			cfg->u.abs = c->abs[sub];
			cfg->size = sizeof(cfg->u.abs);
		}
		break;
	}
}

/*
 * The host driver writes select and subsel, and then reads size and the
 * union, which must be updated before the write is answered.
 */
static void vin_config_write(void *priv, u32 offset, const void *buf, u32 len)
{
	struct vin_dev *vd = priv;
	struct vduse_guest_dev *dev = vin_vdev(vd);
	const u8 *b = buf;
	int err;

	if (!dev)
		return;

	for (; len; offset++, b++, len--) {
		if (offset == offsetof(struct virtio_input_config, select))
			vd->config.select = *b;
		else if (offset == offsetof(struct virtio_input_config, subsel))
			vd->config.subsel = *b;
	}
	vin_fill_config(vd);

	err = vduse_guest_set_config(dev, 0, &vd->config, sizeof(vd->config));
	if (err)
		pr_warn_ratelimited("%s: cannot update the configuration: %d\n",
				    vd->name, err);
}

static bool vin_forward(const struct input_value *v, struct vin_dev *vd)
{
	switch (v->type) {
	case EV_SYN:
		return v->code != SYN_DROPPED;
	case EV_KEY:
		if (v->value == 2) {
			atomic64_inc(&vd->stats.repeats);
			return false;
		}
		return v->value == 0 || v->value == 1;
	case EV_REL:
	case EV_ABS:
	case EV_MSC:
	case EV_SW:
		return true;
	default:
		/* LED, sound and repeat settings echo what the host set. */
		return false;
	}
}

static void vin_note_sent(struct vin_dev *vd, u16 type, u16 code, s32 value)
{
	if (type == EV_KEY && code < KEY_CNT)
		__assign_bit(code, vd->sent_key, value);
	else if (type == EV_SW && code < SW_CNT)
		__assign_bit(code, vd->sent_sw, value);
}

/* Write events into the host's buffers and complete them together. */
static void vin_complete(struct vin_dev *vd,
			 const struct virtio_input_event *evs, unsigned int n)
{
	struct vduse_guest_dev *dev = vd->vdev;
	unsigned int i;

	for (i = 0; i < n; i++) {
		struct vin_buf *b = &vd->bufs[--vd->nr_bufs];

		*b->ev = evs[i];
		vduse_guest_used_elem(dev, VIN_EVENTQ, &vd->used[i], b->head,
				      sizeof(*b->ev));
		if (le16_to_cpu(evs[i].type) == EV_SYN &&
		    le16_to_cpu(evs[i].code) == SYN_REPORT)
			atomic64_inc(&vd->stats.frames);
	}
	if (n)
		vduse_guest_complete_n(dev, VIN_EVENTQ, vd->used, n);
	atomic64_add(n, &vd->stats.events);
}

/* Send the FIFO's events for which there are buffers. */
static void vin_drain_fifo(struct vin_dev *vd)
{
	struct virtio_input_event evs[VIN_QUEUE_SIZE];
	unsigned int i, n;

	while (vd->fifo_len && vd->nr_bufs) {
		n = min(vd->fifo_len, vd->nr_bufs);
		for (i = 0; i < n; i++) {
			evs[i] = vd->fifo[vd->fifo_head];
			vd->fifo_head = (vd->fifo_head + 1) % vd->fifo_size;
		}
		vd->fifo_len -= n;
		vin_complete(vd, evs, n);
	}
}

/*
 * A dropped batch leaves the host's state behind the device's, which the
 * event work brings up to date once the events that wait have gone out.
 */
static void vin_drop(struct vin_dev *vd)
{
	atomic64_inc(&vd->stats.frames_dropped);
	vd->resync = true;
	schedule_work(&vd->event_work);
}

/*
 * Send a batch of events, or queue it behind the events that wait, or drop
 * the whole batch if it does not fit, and send the device's state once the
 * FIFO has drained. Called with lock held while the device runs.
 */
static void vin_send(struct vin_dev *vd, const struct virtio_input_event *evs,
		     unsigned int n)
{
	unsigned int i;

	if (!n)
		return;

	if (!vd->fifo_len && vd->nr_bufs >= n) {
		vin_complete(vd, evs, n);
	} else if (vd->fifo_size - vd->fifo_len >= n) {
		for (i = 0; i < n; i++)
			vd->fifo[(vd->fifo_head + vd->fifo_len + i) %
				 vd->fifo_size] = evs[i];
		vd->fifo_len += n;
		atomic64_add(n, &vd->stats.fifo_events);
		/*
		 * A frame larger than the buffers on hand goes out in parts,
		 * with its SYN_REPORT last, since the host posts no more
		 * buffers until it gets some of these.
		 */
		vin_drain_fifo(vd);
	} else {
		vin_drop(vd);
		return;
	}

	for (i = 0; i < n; i++)
		vin_note_sent(vd, le16_to_cpu(evs[i].type),
			      le16_to_cpu(evs[i].code),
			      (s32)le32_to_cpu(evs[i].value));
}

static void vin_event(struct virtio_input_event *ev, u16 type, u16 code,
		      s32 value)
{
	ev->type = cpu_to_le16(type);
	ev->code = cpu_to_le16(code);
	ev->value = cpu_to_le32(value);
}

/*
 * Add each multitouch slot's state to a state frame from position n: an
 * inactive slot ends any contact that the host has in it, and an active one
 * gives every axis, and the current slot comes last. The host's input core
 * drops the values that it already has. Returns the new position, which is
 * batch_size if the frame does not fit.
 */
static unsigned int vin_mt_state(struct vin_dev *vd, unsigned int n)
{
	struct input_dev *idev = vd->handle.dev;
	struct input_mt *mt = idev->mt;
	unsigned int slot, bit;
	int id;

	if (!mt)
		return n;
	for (slot = 0; slot < mt->num_slots; slot++) {
		id = input_mt_get_value(&mt->slots[slot], ABS_MT_TRACKING_ID);
		if (n + 2 + ABS_MT_LAST - ABS_MT_FIRST >= vd->batch_size)
			return vd->batch_size;
		vin_event(&vd->batch[n++], EV_ABS, ABS_MT_SLOT, slot);
		if (id < 0) {
			vin_event(&vd->batch[n++], EV_ABS, ABS_MT_TRACKING_ID, -1);
			continue;
		}
		for (bit = ABS_MT_FIRST; bit <= ABS_MT_LAST; bit++) {
			if (test_bit(bit, idev->absbit))
				vin_event(&vd->batch[n++], EV_ABS, bit,
					  input_mt_get_value(&mt->slots[slot],
							     bit));
		}
	}
	if (n >= vd->batch_size)
		return vd->batch_size;
	vin_event(&vd->batch[n++], EV_ABS, ABS_MT_SLOT,
		  idev->absinfo[ABS_MT_SLOT].value);
	return n;
}

/*
 * Bring the host's keys, switches and absolute axes to the device's state,
 * in one frame. Called with the device's event_lock and lock held.
 */
static bool vin_send_state(struct vin_dev *vd)
{
	struct input_dev *idev = vd->handle.dev;
	unsigned int bit, n = 0;
	bool cur;

	if (test_bit(EV_KEY, idev->evbit)) {
		for_each_set_bit(bit, idev->keybit, KEY_CNT) {
			cur = test_bit(bit, idev->key);
			if (cur != test_bit(bit, vd->sent_key) && n < vd->batch_size)
				vin_event(&vd->batch[n++], EV_KEY, bit, cur);
		}
	}
	/*
	 * At start, every switch goes out, since the host keeps the switches
	 * of a device that it reset, while it releases its keys.
	 */
	if (test_bit(EV_SW, idev->evbit)) {
		for_each_set_bit(bit, idev->swbit, SW_CNT) {
			cur = test_bit(bit, idev->sw);
			if ((vd->sync || cur != test_bit(bit, vd->sent_sw)) &&
			    n < vd->batch_size)
				vin_event(&vd->batch[n++], EV_SW, bit, cur);
		}
	}
	if (test_bit(EV_ABS, idev->evbit) && idev->absinfo) {
		for_each_set_bit(bit, idev->absbit, ABS_CNT) {
			/*
			 * The input core keeps multitouch values in the
			 * slots, not in absinfo, whose ABS_MT_TRACKING_ID of
			 * 0 would start a contact on the host. They follow.
			 */
			if ((bit >= ABS_MT_FIRST && bit <= ABS_MT_LAST) ||
			    (bit == ABS_MT_SLOT && idev->mt))
				continue;
			if (n < vd->batch_size)
				vin_event(&vd->batch[n++], EV_ABS, bit,
					  idev->absinfo[bit].value);
		}
	}
	n = vin_mt_state(vd, n);
	if (n >= vd->batch_size)
		return false;
	vin_event(&vd->batch[n++], EV_SYN, SYN_REPORT, 0);
	vin_send(vd, vd->batch, n);
	return true;
}

/*
 * The input core gives whole frames, in the context that reported them. The
 * events stay for the device's other handlers.
 */
static unsigned int vin_events(struct input_handle *handle,
			       struct input_value *vals, unsigned int count)
{
	struct vin_dev *vd = handle->private;
	unsigned int i, n = 0;

	spin_lock(&vd->lock);
	if (!vd->running)
		goto unlock;

	/*
	 * At start and after a drop, the device's state goes out before
	 * anything newer, as libevdev does after SYN_DROPPED, so that no input
	 * is reordered. The state frame carries the keys, switches and
	 * absolute axes that these frames would change, and their relative
	 * motion is lost.
	 */
	if (vd->sync || vd->resync) {
		if (vd->resync)
			atomic64_inc(&vd->stats.frames_dropped);
		goto unlock;
	}

	for (i = 0; i < count; i++) {
		if (!vin_forward(&vals[i], vd))
			continue;
		if (n == vd->batch_size) {
			vin_drop(vd);
			goto unlock;
		}
		vin_event(&vd->batch[n++], vals[i].type, vals[i].code,
			  vals[i].value);
	}
	/*
	 * A frame of only SYN_REPORT, such as what stays of a key repeat,
	 * changes nothing, and the host's input core would drop it.
	 */
	if (n == 1 && le16_to_cpu(vd->batch[0].type) == EV_SYN)
		goto unlock;
	vin_send(vd, vd->batch, n);
unlock:
	spin_unlock(&vd->lock);
	return count;
}

/*
 * Take the host's event buffers ahead of time, so that the handler can fill
 * them without sleeping, then send what waits for them.
 */
static void vin_event_work(struct work_struct *work)
{
	struct vin_dev *vd = container_of(work, struct vin_dev, event_work);
	struct vduse_guest_dev *dev = vin_vdev(vd);
	struct input_dev *idev = vd->handle.dev;
	struct kvec rkvec[1], wkvec[1];
	struct vringh_kiov riov, wiov;
	unsigned long flags;
	bool full;
	u16 head;
	int r = 0;

	if (!dev || !vduse_guest_vq_ready(dev, VIN_EVENTQ))
		return;

	vringh_kiov_init(&riov, rkvec, ARRAY_SIZE(rkvec));
	vringh_kiov_init(&wiov, wkvec, ARRAY_SIZE(wkvec));

	/*
	 * Notifications are enabled again before the work ends, even with
	 * every buffer taken. Events can complete buffers while it ends, and
	 * the host may post new ones without a kick before the enable, so
	 * the work runs again if there are some.
	 */
	for (;;) {
		vduse_guest_notify_disable(dev, VIN_EVENTQ);
		for (;;) {
			spin_lock_irqsave(&vd->lock, flags);
			full = vd->nr_bufs == VIN_QUEUE_SIZE;
			spin_unlock_irqrestore(&vd->lock, flags);
			if (full)
				break;

			r = vduse_guest_getdesc(dev, VIN_EVENTQ, &riov, &wiov,
						&head);
			if (r <= 0)
				break;

			if (vringh_kiov_length(&riov) || wiov.used != 1 ||
			    wiov.iov[0].iov_len < sizeof(struct virtio_input_event)) {
				unsigned int k;

				/*
				 * A host driver that ignores the used length
				 * reports what the buffer holds, so it holds
				 * zeros, a SYN_REPORT, instead of an old event.
				 */
				for (k = 0; k < wiov.used; k++)
					memset(wiov.iov[k].iov_base, 0,
					       wiov.iov[k].iov_len);
				atomic64_inc(&vd->stats.bad_desc);
				vduse_guest_complete(dev, VIN_EVENTQ, head, 0);
				continue;
			}

			spin_lock_irqsave(&vd->lock, flags);
			vd->bufs[vd->nr_bufs].head = head;
			vd->bufs[vd->nr_bufs].ev = wiov.iov[0].iov_base;
			vd->nr_bufs++;
			spin_unlock_irqrestore(&vd->lock, flags);
		}
		if (r < 0)
			break;
		if (vduse_guest_notify_enable(dev, VIN_EVENTQ))
			break;
		if (full) {
			schedule_work(&vd->event_work);
			break;
		}
	}

	vringh_kiov_cleanup(&riov);
	vringh_kiov_cleanup(&wiov);

	spin_lock_irqsave(&idev->event_lock, flags);
	spin_lock(&vd->lock);
	if (vd->running) {
		vin_drain_fifo(vd);
		if (!vd->fifo_len && (vd->sync || vd->resync)) {
			if (vin_send_state(vd)) {
				if (vd->resync)
					atomic64_inc(&vd->stats.resyncs);
				vd->sync = vd->resync = false;
			}
		}
	}
	spin_unlock(&vd->lock);
	spin_unlock_irqrestore(&idev->event_lock, flags);
}

/* Apply the LED and sound settings that the host sends. */
static void vin_status_work(struct work_struct *work)
{
	struct vin_dev *vd = container_of(work, struct vin_dev, status_work);
	struct vduse_guest_dev *dev = vin_vdev(vd);
	struct input_dev *idev = vd->handle.dev;
	struct virtio_input_event ev;
	struct kvec rkvec[2];
	struct vringh_kiov riov;
	u16 head, type, code;
	bool injected = false;
	size_t got, n;
	int r;

	if (!dev || !vduse_guest_vq_ready(dev, VIN_STATUSQ))
		return;

	vringh_kiov_init(&riov, rkvec, ARRAY_SIZE(rkvec));
	do {
		vduse_guest_notify_disable(dev, VIN_STATUSQ);
		while ((r = vduse_guest_getdesc(dev, VIN_STATUSQ, &riov, NULL,
						&head)) > 0) {
			/* The event may span several buffers of the chain. */
			for (got = 0; got < sizeof(ev) && riov.i < riov.used;
			     riov.i++) {
				n = min(sizeof(ev) - got, riov.iov[riov.i].iov_len);
				memcpy((u8 *)&ev + got, riov.iov[riov.i].iov_base,
				       n);
				got += n;
			}

			vduse_guest_complete(dev, VIN_STATUSQ, head, 0);
			if (got != sizeof(ev)) {
				atomic64_inc(&vd->stats.bad_desc);
				continue;
			}

			type = le16_to_cpu(ev.type);
			code = le16_to_cpu(ev.code);
			if ((type == EV_LED && code <= LED_MAX &&
			     test_bit(code, idev->ledbit)) ||
			    (type == EV_SND && code <= SND_MAX &&
			     test_bit(code, idev->sndbit))) {
				/* SND_TONE carries a frequency in Hz. */
				s32 value = (s32)le32_to_cpu(ev.value);

				input_inject_event(&vd->handle, type, code,
						   type == EV_LED ? !!value : value);
				injected = true;
				atomic64_inc(&vd->stats.status);
			} else {
				atomic64_inc(&vd->stats.status_ignored);
			}
		}
	} while (r >= 0 && !vduse_guest_notify_enable(dev, VIN_STATUSQ));
	vringh_kiov_cleanup(&riov);
	/*
	 * The settings end a frame of their own for the device's other
	 * handlers. The handler's own events skip a lone SYN_REPORT.
	 */
	if (injected)
		input_inject_event(&vd->handle, EV_SYN, SYN_REPORT, 0);
}

/*
 * The host may have missed changes while no driver ran the device, so the
 * device's state goes first.
 */
static int vin_start(void *priv)
{
	struct vin_dev *vd = priv;
	unsigned long flags;

	spin_lock_irqsave(&vd->lock, flags);
	vd->nr_bufs = 0;
	vd->fifo_head = vd->fifo_len = 0;
	bitmap_zero(vd->sent_key, KEY_CNT);
	bitmap_zero(vd->sent_sw, SW_CNT);
	vd->sync = true;
	vd->resync = false;
	vd->running = true;
	spin_unlock_irqrestore(&vd->lock, flags);
	return 0;
}

/* Stop the backend, and drop the buffers that it took. */
static void vin_stop(void *priv)
{
	struct vin_dev *vd = priv;
	unsigned long flags;

	spin_lock_irqsave(&vd->lock, flags);
	vd->running = false;
	spin_unlock_irqrestore(&vd->lock, flags);

	cancel_work_sync(&vd->event_work);
	cancel_work_sync(&vd->status_work);

	spin_lock_irqsave(&vd->lock, flags);
	vd->nr_bufs = 0;
	vd->fifo_len = 0;
	spin_unlock_irqrestore(&vd->lock, flags);
}

/* This can run in interrupt context. */
static void vin_kick(void *priv, unsigned int index)
{
	struct vin_dev *vd = priv;

	if (index == VIN_EVENTQ)
		schedule_work(&vd->event_work);
	else if (index == VIN_STATUSQ)
		schedule_work(&vd->status_work);
}

static void vin_show(void *priv, struct seq_file *m)
{
	struct vin_dev *vd = priv;
	struct vin_stats *s = &vd->stats;

	seq_printf(m, "  %-18s %s\n", "input", vd->handle.dev->name ?: "");
#define VIN_SHOW(name) \
	seq_printf(m, "  %-18s %lld\n", #name, atomic64_read(&s->name))
	VIN_SHOW(events);
	VIN_SHOW(frames);
	VIN_SHOW(repeats);
	VIN_SHOW(fifo_events);
	VIN_SHOW(frames_dropped);
	VIN_SHOW(resyncs);
	VIN_SHOW(status);
	VIN_SHOW(status_ignored);
	VIN_SHOW(bad_desc);
#undef VIN_SHOW
	seq_printf(m, "  %-18s %lld\n", "backend_created",
		   atomic64_read(&vin_created));
	seq_printf(m, "  %-18s %lld\n", "backend_removed",
		   atomic64_read(&vin_removed));
	seq_printf(m, "  %-18s %lld\n", "backend_skipped",
		   atomic64_read(&vin_skipped));
}

static const struct vduse_guest_backend_ops vin_ops = {
	.type = "input",
	.start = vin_start,
	.stop = vin_stop,
	.kick = vin_kick,
	.show = vin_show,
	.config_write = vin_config_write,
};

static const u16 vin_queue_sizes[VIN_NUM_QUEUES] = {
	VIN_QUEUE_SIZE, VIN_QUEUE_SIZE,
};

/* Failures that a retry cannot help, such as a host that refuses. */
static bool vin_permanent(long err)
{
	return err == -EPERM || err == -EACCES || err == -EINVAL ||
	       err == -EOPNOTSUPP || err == -ENODEV;
}

/*
 * Create the VDUSE device, under the lowest free number. A device of an
 * earlier guest that the host is still removing can hold a name, so a name
 * that exists is skipped.
 */
static void vin_create_work(struct work_struct *work)
{
	struct vin_dev *vd = container_of(to_delayed_work(work), struct vin_dev,
					  create_work);
	struct vduse_guest_config cfg = {
		.device_id = VIRTIO_ID_INPUT,
		.num_queues = VIN_NUM_QUEUES,
		.queue_sizes = vin_queue_sizes,
		.config = &vd->config,
		.config_size = sizeof(vd->config),
		.ephemeral = true,
	};
	struct vduse_guest_dev *dev = ERR_PTR(-ENOSPC);
	unsigned int n;

	for (n = 0; n < vin_max; n++) {
		bool taken;

		mutex_lock(&vin_lock);
		taken = test_and_set_bit(n, vin_ids);
		mutex_unlock(&vin_lock);
		if (taken)
			continue;

		snprintf(vd->name, sizeof(vd->name), "%s.%u", vin_prefix, n);
		dev = vduse_guest_create(vd->name, &vin_ops, vd, &cfg);
		if (!IS_ERR(dev)) {
			vd->id = n;
			break;
		}

		mutex_lock(&vin_lock);
		clear_bit(n, vin_ids);
		mutex_unlock(&vin_lock);
		if (PTR_ERR(dev) != -EEXIST)
			break;
	}

	/* A launcher that limits how fast devices are created asks to wait. */
	if (PTR_ERR_OR_ZERO(dev) == -EAGAIN) {
		schedule_delayed_work(&vd->create_work, HZ);
		return;
	}

	/*
	 * Other failures, such as a lack of memory or a launcher that cannot
	 * create the device yet, are retried a few times, each after twice the
	 * delay, before the device is left unexported until it is plugged in
	 * again.
	 */
	if (IS_ERR(dev) && vd->create_tries < VIN_CREATE_TRIES &&
	    !vin_permanent(PTR_ERR(dev))) {
		pr_warn("cannot export %s, trying again: %ld\n",
			vd->handle.dev->name ?: "", PTR_ERR(dev));
		schedule_delayed_work(&vd->create_work, HZ << vd->create_tries++);
		return;
	}

	if (IS_ERR(dev)) {
		pr_err("cannot export %s: %ld\n", vd->handle.dev->name ?: "",
		       PTR_ERR(dev));
		dev = NULL;
	} else {
		atomic64_inc(&vin_created);
		pr_info("%s: exporting %s\n", vd->name,
			vd->handle.dev->name ?: "");
	}

	vd->vdev = dev;
	smp_store_release(&vd->create_done, true);
	wake_up_all(&vd->create_wq);
}

/*
 * A USB input device has a USB interface among its parents. The USB core
 * keeps its test for one to itself, so the bus type that the HID transport
 * reports stands in for it, as udev's input_id does.
 */
static bool vin_is_usb(struct input_dev *idev)
{
	return idev->id.bustype == BUS_USB && idev->dev.parent;
}

static bool vin_match_dev(struct input_handler *handler,
			  struct input_dev *idev)
{
	if (!strcmp(vin_match, "all"))
		return true;
	return vin_is_usb(idev);
}

static int vin_connect(struct input_handler *handler, struct input_dev *idev,
		       const struct input_device_id *id)
{
	struct vin_dev *vd;
	int err;

	scoped_guard(mutex, &vin_lock) {
		if (vin_nr_devs >= vin_max) {
			atomic64_inc(&vin_skipped);
			pr_warn("not exporting %s, since %u devices are exported\n",
				idev->name ?: "", vin_max);
			return -ENODEV;
		}
		vin_nr_devs++;
	}

	err = -ENOMEM;
	vd = kzalloc_obj(*vd);
	if (!vd)
		goto unaccount;
	vd->caps = kzalloc_obj(*vd->caps);
	if (!vd->caps)
		goto free;
	/* A state frame holds every key, switch and axis, and a SYN_REPORT. */
	vd->batch_size = max_t(unsigned int, idev->max_vals,
			       KEY_CNT + SW_CNT + ABS_CNT + 2 +
			       (idev->mt ? idev->mt->num_slots *
				(ABS_MT_LAST - ABS_MT_FIRST + 2) : 0));
	vd->batch = kcalloc(vd->batch_size, sizeof(*vd->batch), GFP_KERNEL);
	if (!vd->batch)
		goto free;
	vd->fifo_size = vd->batch_size;
	vd->fifo = kcalloc(vd->fifo_size, sizeof(*vd->fifo), GFP_KERNEL);
	if (!vd->fifo)
		goto free;

	vd->id = -1;
	spin_lock_init(&vd->lock);
	init_waitqueue_head(&vd->create_wq);
	INIT_DELAYED_WORK(&vd->create_work, vin_create_work);
	INIT_WORK(&vd->event_work, vin_event_work);
	INIT_WORK(&vd->status_work, vin_status_work);
	vin_record_caps(vd->caps, idev);
	vin_fill_config(vd);

	vd->handle.dev = idev;
	vd->handle.handler = handler;
	vd->handle.name = "vduse_input";
	vd->handle.private = vd;

	err = input_register_handle(&vd->handle);
	if (err)
		goto free;

	/* For a USB device, this starts usbhid's interrupt URB. */
	err = input_open_device(&vd->handle);
	if (err)
		goto unregister;

	schedule_delayed_work(&vd->create_work, 0);
	return 0;

unregister:
	input_unregister_handle(&vd->handle);
free:
	kfree(vd->fifo);
	kfree(vd->batch);
	kfree(vd->caps);
	kfree(vd);
unaccount:
	scoped_guard(mutex, &vin_lock)
		vin_nr_devs--;
	return err;
}

/*
 * The device is gone from the guest. Closing its VDUSE device makes the host
 * remove it, which releases any key that the host still holds down.
 */
static void vin_disconnect(struct input_handle *handle)
{
	struct vin_dev *vd = handle->private;

	cancel_delayed_work_sync(&vd->create_work);

	if (vd->vdev) {
		vduse_guest_destroy(vd->vdev);
		atomic64_inc(&vin_removed);
		pr_info("%s: removed\n", vd->name);
	}

	input_close_device(handle);
	input_unregister_handle(handle);

	scoped_guard(mutex, &vin_lock) {
		if (vd->id >= 0)
			clear_bit(vd->id, vin_ids);
		vin_nr_devs--;
	}
	kfree(vd->fifo);
	kfree(vd->batch);
	kfree(vd->caps);
	kfree(vd);
}

/* Every device, which the match callback then narrows. */
static const struct input_device_id vin_id_table[] = {
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT,
		.evbit = { BIT_MASK(EV_SYN) },
	},
	{ },
};

static struct input_handler vin_handler = {
	.events = vin_events,
	.match = vin_match_dev,
	.connect = vin_connect,
	.disconnect = vin_disconnect,
	.name = "vduse_input",
	.id_table = vin_id_table,
};

static int __init vin_init(void)
{
	int err;

	if (!vin_prefix)
		return 0;

	if (!*vin_prefix || strchr(vin_prefix, '/') ||
	    strlen(vin_prefix) > VIN_NAME_MAX - 12) {
		pr_err("invalid prefix '%s'\n", vin_prefix);
		return -EINVAL;
	}
	if (strcmp(vin_match, "usb") && strcmp(vin_match, "all")) {
		pr_err("invalid match '%s', expected usb or all\n", vin_match);
		return -EINVAL;
	}
	if (!vin_max)
		return 0;

	vin_ids = bitmap_zalloc(vin_max, GFP_KERNEL);
	if (!vin_ids)
		return -ENOMEM;

	err = input_register_handler(&vin_handler);
	if (err) {
		bitmap_free(vin_ids);
		return err;
	}

	pr_info("exporting %s input devices as %s.<n>, at most %u\n",
		vin_match, vin_prefix, vin_max);
	return 0;
}
late_initcall(vin_init);
