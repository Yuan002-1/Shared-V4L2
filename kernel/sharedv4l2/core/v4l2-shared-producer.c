// SPDX-License-Identifier: GPL-2.0
/* The single physical capture session owned by SharedV4L2. */

#include <linux/err.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/timekeeping.h>
#include <linux/workqueue.h>
#include <media/v4l2-common.h>
#include <media/videobuf2-v4l2.h>

#include "v4l2-shared-invariants.h"
#include "v4l2-shared-producer.h"
#include "v4l2-shared-records.h"
#include "v4l2-shared-stamp.h"
#include "v4l2-shared-window.h"

#define PRODUCER_DEFAULT_FPS 30

static unsigned int internal_open_policy_version = 1;
module_param_named(adapter_internal_open_policy_version,
		   internal_open_policy_version, uint, 0444);
MODULE_PARM_DESC(adapter_internal_open_policy_version,
		 "Internal open identity policy: 1=task and target device bound");

static unsigned int stamp_cancel_policy_version = 1;
module_param_named(adapter_stamp_cancel_policy_version,
		   stamp_cancel_policy_version, uint, 0444);
MODULE_PARM_DESC(adapter_stamp_cancel_policy_version,
		 "Stamp cancellation policy: 1=explicit bound-source queue scope");

static atomic64_t stamp_cancel_skips = ATOMIC64_INIT(0);

static int producer_stamp_cancel_skips_get(char *buffer,
					 const struct kernel_param *param)
{
	return scnprintf(buffer, PAGE_SIZE, "%lld\n",
			 (long long)atomic64_read(&stamp_cancel_skips));
}

static const struct kernel_param_ops stamp_cancel_skips_ops = {
	.get = producer_stamp_cancel_skips_get,
};
module_param_cb(adapter_stamp_cancel_skips, &stamp_cancel_skips_ops, NULL, 0444);
MODULE_PARM_DESC(adapter_stamp_cancel_skips,
		 "Diagnostic count of YUYV ERROR returns skipped during source cancellation");

static unsigned int recycle_inline_policy_version = 1;
module_param_named(adapter_recycle_inline_policy_version,
		   recycle_inline_policy_version, uint, 0444);
MODULE_PARM_DESC(adapter_recycle_inline_policy_version,
		 "Recycle cooperation policy: 1=leased UVC work with nonblocking fallback");

static atomic64_t recycle_inline_scopes = ATOMIC64_INIT(0);
static atomic64_t recycle_inline_deferrals = ATOMIC64_INIT(0);
static atomic64_t recycle_inline_drained = ATOMIC64_INIT(0);
static atomic64_t recycle_inline_fallbacks = ATOMIC64_INIT(0);

static int producer_inline_count_get(char *buffer,
				     const struct kernel_param *param)
{
	return scnprintf(buffer, PAGE_SIZE, "%lld\n",
			 (long long)atomic64_read(param->arg));
}

static const struct kernel_param_ops recycle_inline_count_ops = {
	.get = producer_inline_count_get,
};
module_param_cb(adapter_recycle_inline_scopes, &recycle_inline_count_ops,
		&recycle_inline_scopes, 0444);
module_param_cb(adapter_recycle_inline_deferrals, &recycle_inline_count_ops,
		&recycle_inline_deferrals, 0444);
module_param_cb(adapter_recycle_inline_drained, &recycle_inline_count_ops,
		&recycle_inline_drained, 0444);
module_param_cb(adapter_recycle_inline_fallbacks, &recycle_inline_count_ops,
		&recycle_inline_fallbacks, 0444);

struct shared_v4l2_producer_state {
	struct shared_v4l2_producer_config config;
	struct shared_v4l2_producer_ops ops;
	struct vb2_queue *private_capture_queue;
	spinlock_t cancel_lock;
	struct vb2_queue *cancel_queue;
	unsigned int cancel_depth;
	spinlock_t open_lock;
	struct task_struct *internal_open_task;
	struct video_device *internal_open_vdev;
	struct file *filp;
	struct mutex io_mutex;
	struct mutex recycle_mutex;
	struct task_struct *inline_owner;
	bool inline_deferring;
	bool inline_pending;
	const struct v4l2_shared_source_ops *inline_ops;
	void *inline_private;
	bool started;
	struct delayed_work recycle_work;
	struct delayed_work requeue_work;
	spinlock_t done_lock;
	u32 last_notified_seq;
	u32 last_published_seq;
	bool last_published_seq_valid;
	bool initialized;
};

static struct shared_v4l2_producer_state producer;

static void producer_recycle_work(struct work_struct *work);
static void producer_requeue_work(struct work_struct *work);
static int producer_recycle_drain(bool inline_mode);

static bool producer_config_valid(void)
{
	return producer.initialized && producer.config.vdev &&
	       producer.config.ioctl_ops && producer.config.stream_mutex &&
	       producer.config.streaming_count &&
	       producer.config.consumer_stream_count &&
	       producer.config.buffer_count && producer.config.bypass &&
	       producer.config.stamp_enabled && producer.config.stamp_mode &&
	       producer.config.fixed_private_copy && producer.config.verbose &&
	       producer.config.route_trace && producer.config.format &&
	       producer.config.format_valid && producer.config.parm &&
	       producer.config.parm_valid && producer.ops.admit_all &&
	       producer.ops.wake_consumers && producer.ops.pre_eviction &&
	       producer.ops.fixed_publish_all;
}

struct mutex *shared_v4l2_producer_queue_lock(void)
{
	struct video_device *vdev = producer.config.vdev;
	struct vb2_queue *queue = vdev ? READ_ONCE(vdev->queue) : NULL;

	/* UVC keeps a private queue and takes its own driver locks. */
	return queue ? queue->lock : NULL;
}

static void producer_assert_queue_locked(void)
{
	struct mutex *lock = shared_v4l2_producer_queue_lock();

	if (lock)
		lockdep_assert_held(lock);
}

static void producer_queue_work(struct delayed_work *work, unsigned long delay)
{
	unsigned long flags;

	/* Serialize every enqueue with shutdown closing the work gate. */
	spin_lock_irqsave(&producer.done_lock, flags);
	if (producer.started)
		schedule_delayed_work(work, delay);
	spin_unlock_irqrestore(&producer.done_lock, flags);
}

static void producer_request_recycle(void)
{
	unsigned long flags;

	spin_lock_irqsave(&producer.done_lock, flags);
	if (producer.started) {
		/* Interrupts on the owning CPU are not the source work's scope. */
		if (producer.inline_deferring &&
		    producer.inline_owner == current && !in_interrupt()) {
			producer.inline_pending = true;
			atomic64_inc(&recycle_inline_deferrals);
		} else {
			schedule_delayed_work(&producer.recycle_work, 0);
		}
	}
	spin_unlock_irqrestore(&producer.done_lock, flags);
}

static void producer_stop_work(void)
{
	unsigned long flags;

	spin_lock_irqsave(&producer.done_lock, flags);
	WRITE_ONCE(producer.started, false);
	spin_unlock_irqrestore(&producer.done_lock, flags);
	/* Workers never wait for the driver lock held by a STREAMOFF caller. */
	cancel_delayed_work_sync(&producer.recycle_work);
	cancel_delayed_work_sync(&producer.requeue_work);
}

void shared_v4l2_producer_init(
			const struct shared_v4l2_producer_config *config,
			const struct shared_v4l2_producer_ops *ops)
{
	memset(&producer, 0, sizeof(producer));
	if (config)
		producer.config = *config;
	if (ops)
		producer.ops = *ops;
	spin_lock_init(&producer.open_lock);
	spin_lock_init(&producer.cancel_lock);
	mutex_init(&producer.io_mutex);
	mutex_init(&producer.recycle_mutex);
	INIT_DELAYED_WORK(&producer.recycle_work, producer_recycle_work);
	INIT_DELAYED_WORK(&producer.requeue_work, producer_requeue_work);
	spin_lock_init(&producer.done_lock);
	producer.last_notified_seq = U32_MAX;
	producer.initialized = true;
}

void shared_v4l2_producer_prepare_internal_open(void)
{
	unsigned long flags;

	/* The adapter session mutex serializes startup. filp_open is synchronous:
	 * this task stays alive until it returns and the owner cancels the token.
	 * The target device is held by the same session. Neither pointer escapes
	 * that interval or needs a separately extended lifetime. Use task identity,
	 * not TGID: another thread in this process must remain an external opener.
	 */
	spin_lock_irqsave(&producer.open_lock, flags);
	producer.internal_open_task = current;
	producer.internal_open_vdev = producer.config.vdev;
	spin_unlock_irqrestore(&producer.open_lock, flags);
}

bool shared_v4l2_producer_consume_internal_open(struct video_device *vdev)
{
	unsigned long flags;
	bool internal;

	spin_lock_irqsave(&producer.open_lock, flags);
	internal = vdev && producer.internal_open_task == current &&
		   producer.internal_open_vdev == vdev;
	if (internal) {
		producer.internal_open_task = NULL;
		producer.internal_open_vdev = NULL;
	}
	spin_unlock_irqrestore(&producer.open_lock, flags);
	return internal;
}

void shared_v4l2_producer_cancel_internal_open(void)
{
	unsigned long flags;

	spin_lock_irqsave(&producer.open_lock, flags);
	if (producer.internal_open_task == current) {
		producer.internal_open_task = NULL;
		producer.internal_open_vdev = NULL;
	}
	spin_unlock_irqrestore(&producer.open_lock, flags);
}

bool shared_v4l2_producer_started(void)
{
	return READ_ONCE(producer.started);
}

static void producer_cache_done_meta(struct vb2_buffer *vb,
				     struct v4l2_buffer *meta)
{
	struct vb2_queue *q;
	struct vb2_v4l2_buffer *vbuf;

	if (!vb || !meta || !vb->vb2_queue)
		return;
	q = vb->vb2_queue;
	vbuf = to_vb2_v4l2_buffer(vb);
	memset(meta, 0, sizeof(*meta));
	meta->index = vb->index;
	meta->type = vb->type;
	meta->memory = vb->memory;
	meta->field = vbuf->field;
	meta->timecode = vbuf->timecode;
	meta->sequence = vbuf->sequence;
	v4l2_buffer_set_timestamp(meta, vb->timestamp);
	meta->flags = vbuf->flags | V4L2_BUF_FLAG_DONE;
	meta->flags &= ~(V4L2_BUF_FLAG_TIMESTAMP_MASK |
			 V4L2_BUF_FLAG_TSTAMP_SRC_MASK);
	meta->flags |= q->timestamp_flags &
		(V4L2_BUF_FLAG_TIMESTAMP_MASK | V4L2_BUF_FLAG_TSTAMP_SRC_MASK);
	if (vb2_buffer_in_use(q, vb))
		meta->flags |= V4L2_BUF_FLAG_MAPPED;
	if (vb->state == VB2_BUF_STATE_ERROR)
		meta->flags |= V4L2_BUF_FLAG_ERROR;
	if (vb->num_planes > 0) {
		meta->length = vb->planes[0].length;
		meta->bytesused = vb->planes[0].bytesused;
		if (q->memory == VB2_MEMORY_MMAP)
			meta->m.offset = vb->planes[0].m.offset;
	}
}

int shared_v4l2_producer_bind_capture_queue(struct video_device *vdev,
					 struct vb2_queue *queue)
{
	if (!producer_config_valid() || producer.config.vdev != vdev || !queue ||
	    queue->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;
	if (READ_ONCE(producer.private_capture_queue) &&
	    READ_ONCE(producer.private_capture_queue) != queue)
		return -EBUSY;
	WRITE_ONCE(producer.private_capture_queue, queue);
	return 0;
}

bool shared_v4l2_producer_source_work_begin(struct video_device *vdev,
					  struct vb2_queue *queue,
					  const struct v4l2_shared_source_ops *ops,
					  void *private)
{
	unsigned long flags;

	/* The caller holds the adapter session mutex.  It protects filp and
	 * queue lifetime until the matching end, including USB resubmission.
	 */
	if (in_interrupt() || irqs_disabled() || !producer_config_valid() ||
	    !READ_ONCE(producer.started) || !producer.filp ||
	    vdev != producer.config.vdev || !queue ||
	    queue != READ_ONCE(producer.private_capture_queue) ||
	    queue->type != V4L2_BUF_TYPE_VIDEO_CAPTURE ||
	    !ops || !ops->try_dqbuf || !ops->try_qbuf || !private ||
	    READ_ONCE(*producer.config.bypass) ||
	    READ_ONCE(*producer.config.fixed_private_copy)) {
		atomic64_inc(&recycle_inline_fallbacks);
		return false;
	}
	/* The existing work and every source URB share this drain gate.  A
	 * competing source task keeps the original completion/work path.
	 */
	if (!mutex_trylock(&producer.recycle_mutex)) {
		atomic64_inc(&recycle_inline_fallbacks);
		return false;
	}
	spin_lock_irqsave(&producer.done_lock, flags);
	producer.inline_owner = current;
	producer.inline_ops = ops;
	producer.inline_private = private;
	producer.inline_pending = false;
	producer.inline_deferring = true;
	spin_unlock_irqrestore(&producer.done_lock, flags);
	atomic64_inc(&recycle_inline_scopes);
	return true;
}

noinline int shared_v4l2_producer_inline_drain(void)
{
	int drained;

	if (READ_ONCE(producer.inline_owner) != current ||
	    READ_ONCE(producer.inline_deferring) || in_interrupt() ||
	    irqs_disabled())
		return 0;
	drained = producer_recycle_drain(true);
	atomic64_add(drained, &recycle_inline_drained);
	return drained;
}

bool shared_v4l2_producer_source_work_end(struct video_device *vdev,
					struct vb2_queue *queue)
{
	unsigned long flags;
	bool pending;

	if (in_interrupt() || irqs_disabled() ||
	    READ_ONCE(producer.inline_owner) != current ||
	    vdev != producer.config.vdev ||
	    queue != READ_ONCE(producer.private_capture_queue))
		return false;
	spin_lock_irqsave(&producer.done_lock, flags);
	/* Later completions must schedule their own fallback.  Do not clear
	 * a pending bit after draining: that could lose a concurrent arrival.
	 */
	producer.inline_deferring = false;
	pending = producer.inline_pending;
	producer.inline_pending = false;
	spin_unlock_irqrestore(&producer.done_lock, flags);
	if (pending)
		shared_v4l2_producer_inline_drain();
	spin_lock_irqsave(&producer.done_lock, flags);
	producer.inline_owner = NULL;
	producer.inline_ops = NULL;
	producer.inline_private = NULL;
	spin_unlock_irqrestore(&producer.done_lock, flags);
	mutex_unlock(&producer.recycle_mutex);
	return true;
}

/* Called only after producer_config_valid() has validated config.vdev. */
static bool producer_matches_capture_queue(const struct vb2_buffer *vb)
{
	struct vb2_queue *capture_queue;

	if (!vb || !vb->vb2_queue ||
	    vb->vb2_queue->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return false;

	/* UVC explicitly registers its private queue with the exact video_device.
	 * An unbound device accepts no completion, including the first one.
	 * Do not expose UVC's queue as vdev->queue: that would change lock ownership.
	 */
	capture_queue = READ_ONCE(producer.config.vdev->queue);
	if (!capture_queue)
		capture_queue = READ_ONCE(producer.private_capture_queue);
	return capture_queue && vb->vb2_queue == capture_queue;
}

void shared_v4l2_producer_vb2_cancel(struct vb2_queue *queue, bool begin)
{
	struct vb2_queue *capture_queue;
	unsigned long flags;

	if (!READ_ONCE(producer.initialized) || !queue)
		return;
	if (begin) {
		if (!producer_config_valid() ||
		    queue->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
			return;
		capture_queue = READ_ONCE(producer.config.vdev->queue);
		if (!capture_queue)
			capture_queue = READ_ONCE(producer.private_capture_queue);
		if (queue != capture_queue)
			return;
	}

	/* End matches the recorded scope, even if source binding is going away.
	 * An unrelated queue cannot start, nest or clear this source's scope.
	 */
	spin_lock_irqsave(&producer.cancel_lock, flags);
	if (begin) {
		if (!producer.cancel_depth)
			producer.cancel_queue = queue;
		if (producer.cancel_queue == queue)
			producer.cancel_depth++;
	} else if (producer.cancel_queue == queue && producer.cancel_depth) {
		if (!--producer.cancel_depth)
			producer.cancel_queue = NULL;
	}
	spin_unlock_irqrestore(&producer.cancel_lock, flags);
}

static bool producer_queue_canceling(const struct vb2_queue *queue)
{
	unsigned long flags;
	bool canceling;

	spin_lock_irqsave(&producer.cancel_lock, flags);
	canceling = producer.cancel_depth && producer.cancel_queue == queue;
	spin_unlock_irqrestore(&producer.cancel_lock, flags);
	return canceling;
}

void shared_v4l2_producer_vb2_prestamp(struct vb2_buffer *vb,
				    unsigned int completion_state)
{
	unsigned int mode;
	const struct v4l2_pix_format *pix;

	if (!producer_config_valid() || !producer_matches_capture_queue(vb) ||
	    !READ_ONCE(*producer.config.stamp_enabled))
		return;
	mode = READ_ONCE(*producer.config.stamp_mode);
	/* Cancellation returns queued storage, not a completed camera image.
	 * vb->state is still ACTIVE here and q->streaming is cleared only after
	 * stop_streaming(), so neither can identify this boundary. Keep every
	 * ordinary DONE and out-of-cancellation ERROR on the strict stamp path.
	 */
	if (mode == SHARED_V4L2_STAMP_YUYV_INBAND &&
	    completion_state == VB2_BUF_STATE_ERROR &&
	    producer_queue_canceling(vb->vb2_queue)) {
		atomic64_inc(&stamp_cancel_skips);
		return;
	}
	pix = &producer.config.format->fmt.pix;
	if (mode == SHARED_V4L2_STAMP_YUYV_INBAND &&
	    (!READ_ONCE(*producer.config.format_valid) ||
	     pix->pixelformat != V4L2_PIX_FMT_YUYV || pix->width != 640 ||
	     pix->height != 480 || pix->bytesperline != 1280 ||
	     pix->sizeimage != SHARED_V4L2_STAMP_YUYV_BYTES)) {
		shared_v4l2_invariant_inc(SHARED_V4L2_INV_STAMP_FAILURE);
		return;
	}
	if (shared_v4l2_stamp_write_mode(vb, mode))
		shared_v4l2_invariant_inc(SHARED_V4L2_INV_STAMP_FAILURE);
}

void shared_v4l2_producer_vb2_done(struct vb2_buffer *vb)
{
	struct vb2_v4l2_buffer *vbuf;
	struct v4l2_buffer meta;
	unsigned long flags;
	u64 done_ns;
	u64 acquire_ns;
	u64 wake_ns;
	u32 seq;
	int idx;

	if (!producer_config_valid() || !producer_matches_capture_queue(vb) ||
	    vb->state != VB2_BUF_STATE_DONE)
		return;
	vbuf = to_vb2_v4l2_buffer(vb);
	seq = vbuf->sequence;
	idx = vb->index;
	if (!shared_v4l2_stamp_read(vb, &done_ns)) {
		done_ns = ktime_get_ns();
		if (READ_ONCE(*producer.config.stamp_enabled))
			shared_v4l2_invariant_inc(
				SHARED_V4L2_INV_STAMP_READBACK_FAILURE);
	}
	adapter_rec_producer(V4L2_SHARED_EV_CAMERA_COMPLETE, seq, idx, done_ns);
	acquire_ns = ktime_get_ns();
	adapter_rec_producer(V4L2_SHARED_EV_ROUTE_ACQUIRE, seq, idx, acquire_ns);
	if (READ_ONCE(*producer.config.bypass))
		return;

	spin_lock_irqsave(&producer.done_lock, flags);
	if (seq == producer.last_notified_seq) {
		spin_unlock_irqrestore(&producer.done_lock, flags);
		return;
	}
	producer.last_notified_seq = seq;
	spin_unlock_irqrestore(&producer.done_lock, flags);

	if (idx >= 0 && idx < shared_v4l2_window_count()) {
		producer_cache_done_meta(vb, &meta);
		shared_v4l2_window_complete(idx, &meta,
					    vb2_plane_vaddr(vb, 0));
	}
	if (producer.last_published_seq_valid &&
	    (s32)(seq - producer.last_published_seq) <= 0)
		shared_v4l2_invariant_inc(
			SHARED_V4L2_INV_PRODUCER_SEQ_REGRESSION);
	producer.last_published_seq = seq;
	producer.last_published_seq_valid = true;
	adapter_rec_producer(V4L2_SHARED_EV_PRODUCE, seq, idx, done_ns);
	if (READ_ONCE(*producer.config.verbose))
		pr_info("[shared_v4l2_sem] event=producer seq=%u idx=%d\n",
			seq, idx);
	if (!READ_ONCE(*producer.config.fixed_private_copy))
		producer.ops.admit_all(producer.ops.owner, seq);
	wake_ns = ktime_get_ns();
	adapter_rec_producer(V4L2_SHARED_EV_ROUTE_PUBLISH, seq, idx, wake_ns);
	if (READ_ONCE(*producer.config.verbose))
		pr_info("[uvc_wake] seq=%u ktime=%llu\n", seq, wake_ns);
	if (!READ_ONCE(*producer.config.fixed_private_copy))
		producer.ops.wake_consumers(producer.ops.owner, true, seq);
	producer_request_recycle();
}

static bool producer_requeue_ready_mode(bool inline_mode)
{
	const struct v4l2_ioctl_ops *ioctl = producer.config.ioctl_ops;
	struct mutex *queue_lock = shared_v4l2_producer_queue_lock();
	void *ufh;
	int next_idx = 0;
	int i;

	if (!READ_ONCE(producer.started) || !producer.filp)
		return true;
	for (;;) {
		struct v4l2_buffer meta;
		int ret;

		/*
		 * This also runs from consumer ioctls that already own queue_lock.
		 * Defer in that case, without guessing which task owns the mutex.
		 * Never block here: STREAMOFF holds the same lock while draining us.
		 */
		if (queue_lock && !mutex_trylock(queue_lock)) {
			producer_queue_work(&producer.requeue_work, 1);
			if (inline_mode)
				atomic64_inc(&recycle_inline_fallbacks);
			return false;
		}
		if (!READ_ONCE(producer.started) || !producer.filp) {
			if (queue_lock)
				mutex_unlock(queue_lock);
			return true;
		}
		ufh = producer.filp->private_data;
		i = shared_v4l2_window_claim_next_requeue(next_idx, &meta);
		if (i < 0) {
			if (queue_lock)
				mutex_unlock(queue_lock);
			break;
		}
		/* A failed QBUF is retried by a later pass. */
		next_idx = i + 1;
		if (inline_mode) {
			if (!mutex_trylock(&producer.io_mutex)) {
				shared_v4l2_window_finish_requeue(i, false);
				if (queue_lock)
					mutex_unlock(queue_lock);
				atomic64_inc(&recycle_inline_fallbacks);
				producer_queue_work(&producer.requeue_work, 1);
				return false;
			}
			ret = producer.inline_ops->try_qbuf(
				producer.inline_private, &meta);
		} else {
			mutex_lock(&producer.io_mutex);
			ret = ioctl->vidioc_qbuf(producer.filp, ufh, &meta);
		}
		mutex_unlock(&producer.io_mutex);
		shared_v4l2_window_finish_requeue(i, !ret);
		if (queue_lock)
			mutex_unlock(queue_lock);
		if (ret) {
			if (inline_mode) {
				/* The claim was restored above; never spin in a UVC
				 * work item on a queue being stopped or reconfigured.
				 */
				atomic64_inc(&recycle_inline_fallbacks);
				producer_queue_work(&producer.requeue_work, 1);
				return false;
			}
			pr_info("[uvc_adapter] delayed requeue: QBUF[%d] error %d\n",
				i, ret);
		}
	}
	return true;
}

static void producer_requeue_ready(void)
{
	producer_requeue_ready_mode(false);
}

static void producer_requeue_work(struct work_struct *work)
{
	producer_requeue_ready();
}

static bool producer_evict_to_target_mode(bool inline_mode)
{
	for (;;) {
		struct shared_v4l2_window_frame frame;
		size_t nbytes;

		if (!shared_v4l2_window_begin_oldest_eviction(&frame))
			break;
		nbytes = frame.meta.bytesused;
		if (!nbytes || nbytes > frame.meta.length)
			nbytes = frame.meta.length;
		producer.ops.pre_eviction(producer.ops.owner, &frame.meta,
					  frame.data, nbytes,
					  frame.headroom_pressure);
		if (shared_v4l2_window_finish_eviction(frame.index))
			break;
		adapter_rec_producer(V4L2_SHARED_EV_EVICT, frame.meta.sequence,
				     frame.index, ktime_get_ns());
		if (READ_ONCE(*producer.config.verbose) ||
		    READ_ONCE(*producer.config.route_trace))
			pr_info("[shared_v4l2_sem] event=hw_evict seq=%u idx=%d lifecycle=evict_pending reason=resident_target\n",
				frame.meta.sequence, frame.index);
	}
	return producer_requeue_ready_mode(inline_mode);
}

void shared_v4l2_producer_evict_to_target(void)
{
	producer_evict_to_target_mode(false);
}

void shared_v4l2_producer_holder_put(int index)
{
	if (shared_v4l2_window_holder_put(index))
		producer_queue_work(&producer.requeue_work, 0);
}

static int producer_recycle_drain(bool inline_mode)
{
	const struct v4l2_ioctl_ops *ioctl = producer.config.ioctl_ops;
	struct mutex *queue_lock = shared_v4l2_producer_queue_lock();
	struct shared_v4l2_window_frame frame;
	struct v4l2_buffer buffer;
	void *ufh;
	int ret;
	int idx;
	int drained = 0;
	int budget = max(1, shared_v4l2_window_count());

	if (!READ_ONCE(producer.started) || !producer.filp)
		return drained;
next_buffer:
	if (inline_mode) {
		/* A bounded pass cannot monopolize UVC on a continually ready queue.
		 */
		if (READ_ONCE(*producer.config.fixed_private_copy) ||
		    drained >= budget) {
			atomic64_inc(&recycle_inline_fallbacks);
			producer_queue_work(&producer.recycle_work, 1);
			return drained;
		}
	}
	if (!READ_ONCE(producer.started) || !producer.filp)
		return drained;
	if (queue_lock && !mutex_trylock(queue_lock)) {
		producer_queue_work(&producer.recycle_work, 1);
		if (inline_mode)
			atomic64_inc(&recycle_inline_fallbacks);
		return drained;
	}
	if (!READ_ONCE(producer.started) || !producer.filp) {
		if (queue_lock)
			mutex_unlock(queue_lock);
		return drained;
	}
	ufh = producer.filp->private_data;
	memset(&buffer, 0, sizeof(buffer));
	buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	buffer.memory = V4L2_MEMORY_MMAP;
	if (inline_mode) {
		if (!mutex_trylock(&producer.io_mutex)) {
			if (queue_lock)
				mutex_unlock(queue_lock);
			atomic64_inc(&recycle_inline_fallbacks);
			producer_queue_work(&producer.recycle_work, 1);
			return drained;
		}
		ret = producer.inline_ops->try_dqbuf(
			producer.inline_private, &buffer);
	} else {
		mutex_lock(&producer.io_mutex);
		ret = ioctl->vidioc_dqbuf(producer.filp, ufh, &buffer);
	}
	mutex_unlock(&producer.io_mutex);
	if (queue_lock)
		mutex_unlock(queue_lock);
	if (ret == -EAGAIN) {
		return drained;
	}
	if (ret < 0) {
		if (inline_mode) {
			atomic64_inc(&recycle_inline_fallbacks);
			producer_queue_work(&producer.recycle_work, 1);
		}
		return drained;
	}

	drained++;
	idx = buffer.index;
	if (idx >= shared_v4l2_window_count())
		goto next_buffer;
	if (READ_ONCE(*producer.config.fixed_private_copy)) {
		/* Copy-all publishes before mark_resident refreshes metadata. */
		shared_v4l2_window_cache_meta(idx, &buffer);
		if (shared_v4l2_window_snapshot(idx, &frame)) {
			size_t nbytes = buffer.bytesused;

			if (!nbytes || nbytes > buffer.length)
				nbytes = buffer.length;
			if (nbytes > 0)
				producer.ops.fixed_publish_all(producer.ops.owner,
					&frame.meta, frame.data, nbytes);
		}
	}
	shared_v4l2_window_mark_resident(idx, &buffer);
	if (!producer_evict_to_target_mode(inline_mode) && inline_mode) {
		/* Other completed slots may still need DQBUF even if this pass's
		 * QBUF failed.  Preserve both kinds of work independently.
		 */
		producer_queue_work(&producer.recycle_work, 1);
		return drained;
	}
	goto next_buffer;
}

static void producer_recycle_work(struct work_struct *work)
{
	if (!READ_ONCE(producer.started) || !producer.filp)
		return;
	if (!mutex_trylock(&producer.recycle_mutex)) {
		producer_queue_work(&producer.recycle_work, 1);
		return;
	}
	producer_recycle_drain(false);
	mutex_unlock(&producer.recycle_mutex);
}

void shared_v4l2_producer_shutdown_locked(void)
{
	const struct v4l2_ioctl_ops *ioctl = producer.config.ioctl_ops;
	struct file *filp = producer.filp;
	struct v4l2_requestbuffers rb;
	enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	void *ufh;

	producer_assert_queue_locked();
	producer_stop_work();
	if (!filp) {
		atomic_set(producer.config.streaming_count, 0);
		return;
	}
	pr_info("[uvc_adapter] hw shutdown: no consumers, stopping hardware\n");
	ufh = filp->private_data;
	ioctl->vidioc_streamoff(filp, ufh, type);
	memset(&rb, 0, sizeof(rb));
	rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	rb.memory = V4L2_MEMORY_MMAP;
	ioctl->vidioc_reqbufs(filp, ufh, &rb);
	producer.filp = NULL;
	shared_v4l2_window_reset(0);
	atomic_set(producer.config.streaming_count, 0);
	atomic_set(producer.config.consumer_stream_count, 0);
	fput(filp);
	producer.ops.wake_consumers(producer.ops.owner, false, 0);
	pr_info("[uvc_adapter] hw shutdown: stopped\n");
}

int shared_v4l2_producer_startup_locked(struct v4l2_format *hint_fmt)
{
	const struct v4l2_ioctl_ops *ioctl = producer.config.ioctl_ops;
	struct v4l2_streamparm parm;
	struct v4l2_requestbuffers rb;
	struct v4l2_format fmt;
	struct v4l2_buffer buffer;
	enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	unsigned long flags;
	char devname[64];
	void *ufh;
	int ret;
	int i;

	if (!producer_config_valid())
		return -ENODEV;
	/* REQBUFS/STREAMON wrappers enter with the V4L2 core's queue lock. */
	producer_assert_queue_locked();
	if (producer.started)
		return 0;
	/* Native bypass metadata is not evidence of an active shared session. */
	shared_v4l2_window_reset(0);
	/* Only VFL_TYPE_VIDEO devices attach. num is assigned before attachment;
	 * dev.name is assigned later, and no path survives a device switch here.
	 */
	snprintf(devname, sizeof(devname), "/dev/video%u", producer.config.vdev->num);
	pr_info("[uvc_adapter] hw startup: opening %s\n", devname);
	shared_v4l2_producer_prepare_internal_open();
	producer.filp = filp_open(devname, O_RDWR | O_NONBLOCK, 0);
	/* A failed or misdirected open may not have entered adapter_open. */
	shared_v4l2_producer_cancel_internal_open();
	if (IS_ERR(producer.filp)) {
		ret = PTR_ERR(producer.filp);
		pr_err("[uvc_adapter] hw startup: filp_open failed: %ld\n",
		       PTR_ERR(producer.filp));
		producer.filp = NULL;
		return ret;
	}
	/* Check the device number before video_devdata indexes by inode minor. */
	if (!S_ISCHR(file_inode(producer.filp)->i_mode) ||
	    file_inode(producer.filp)->i_rdev != producer.config.vdev->dev.devt ||
	    video_devdata(producer.filp) != producer.config.vdev) {
		pr_err("[uvc_adapter] hw startup: %s is not the attached device\n",
		       devname);
		ret = -ENODEV;
		goto err_fput;
	}
	ufh = producer.filp->private_data;
	if (hint_fmt) {
		fmt = *hint_fmt;
	} else {
		/*
		 * A consumer may accept G_FMT and omit S_FMT. In particular, a
		 * preceding native session can already have selected its format.
		 * Preserve that device configuration instead of replacing it with
		 * a default after userspace has queried the negotiated format.
		 */
		memset(&fmt, 0, sizeof(fmt));
		fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		ret = ioctl->vidioc_g_fmt_vid_cap ?
			ioctl->vidioc_g_fmt_vid_cap(producer.filp, ufh, &fmt) :
			-ENOTTY;
		if (ret < 0) {
			pr_err("[uvc_adapter] hw startup: G_FMT failed: %d\n", ret);
			goto err_fput;
		}
	}
	ret = ioctl->vidioc_s_fmt_vid_cap(producer.filp, ufh, &fmt);
	if (ret < 0) {
		pr_err("[uvc_adapter] hw startup: S_FMT failed: %d\n", ret);
		goto err_fput;
	}
	*producer.config.format = fmt;
	*producer.config.format_valid = true;
	pr_info("[uvc_adapter] hw startup: S_FMT OK %ux%u pixfmt=0x%x\n",
		fmt.fmt.pix.width, fmt.fmt.pix.height, fmt.fmt.pix.pixelformat);

	if (*producer.config.parm_valid) {
		parm = *producer.config.parm;
	} else {
		memset(&parm, 0, sizeof(parm));
		parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		parm.parm.capture.timeperframe.numerator = 1;
		parm.parm.capture.timeperframe.denominator = PRODUCER_DEFAULT_FPS;
	}
	ret = ioctl->vidioc_s_parm ?
		ioctl->vidioc_s_parm(producer.filp, ufh, &parm) : -ENOTTY;
	if (ret < 0) {
		pr_warn("[uvc_adapter] hw startup: S_PARM %u/%u s failed: %d\n",
			parm.parm.capture.timeperframe.numerator,
			parm.parm.capture.timeperframe.denominator, ret);
	} else {
		*producer.config.parm = parm;
		*producer.config.parm_valid = true;
		pr_info("[uvc_adapter] hw startup: S_PARM OK %u/%u s\n",
			parm.parm.capture.timeperframe.numerator,
			parm.parm.capture.timeperframe.denominator);
	}

	memset(&rb, 0, sizeof(rb));
	rb.count = *producer.config.buffer_count;
	rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	rb.memory = V4L2_MEMORY_MMAP;
	ret = ioctl->vidioc_reqbufs(producer.filp, ufh, &rb);
	if (ret < 0 || rb.count == 0) {
		pr_err("[uvc_adapter] hw startup: REQBUFS failed: %d count=%u\n",
		       ret, rb.count);
		if (!ret)
			ret = -ENOMEM;
		goto err_fput;
	}
	shared_v4l2_window_reset(rb.count);
	producer.last_published_seq = 0;
	producer.last_published_seq_valid = false;
	spin_lock_irqsave(&producer.done_lock, flags);
	producer.last_notified_seq = U32_MAX;
	spin_unlock_irqrestore(&producer.done_lock, flags);
	pr_info("[uvc_adapter] hw startup: REQBUFS OK count=%d\n",
		shared_v4l2_window_count());

	for (i = 0; i < shared_v4l2_window_count(); i++) {
		memset(&buffer, 0, sizeof(buffer));
		buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		buffer.memory = V4L2_MEMORY_MMAP;
		buffer.index = i;
		ret = ioctl->vidioc_querybuf(producer.filp, ufh, &buffer);
		if (ret < 0) {
			pr_err("[uvc_adapter] hw startup: QUERYBUF[%d] failed\n", i);
			goto err_reqbufs_free;
		}
		shared_v4l2_window_cache_meta(i, &buffer);
	}
	for (i = 0; i < shared_v4l2_window_count(); i++) {
		memset(&buffer, 0, sizeof(buffer));
		buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		buffer.memory = V4L2_MEMORY_MMAP;
		buffer.index = i;
		ret = ioctl->vidioc_qbuf(producer.filp, ufh, &buffer);
		if (ret < 0) {
			pr_err("[uvc_adapter] hw startup: QBUF[%d] failed\n", i);
			goto err_reqbufs_free;
		}
		shared_v4l2_window_mark_queued(i);
	}
	ret = ioctl->vidioc_streamon(producer.filp, ufh, type);
	if (ret < 0) {
		pr_err("[uvc_adapter] hw startup: STREAMON failed: %d\n", ret);
		goto err_reqbufs_free;
	}
	mutex_lock(producer.config.stream_mutex);
	atomic_inc(producer.config.streaming_count);
	mutex_unlock(producer.config.stream_mutex);
	spin_lock_irqsave(&producer.done_lock, flags);
	WRITE_ONCE(producer.started, true);
	spin_unlock_irqrestore(&producer.done_lock, flags);
	/* STREAMON may already have completed a buffer before opening the gate. */
	producer_queue_work(&producer.recycle_work, 0);
	pr_info("[uvc_adapter] hw startup: hardware running\n");
	return 0;

err_reqbufs_free:
	memset(&rb, 0, sizeof(rb));
	rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	rb.memory = V4L2_MEMORY_MMAP;
	ioctl->vidioc_reqbufs(producer.filp, ufh, &rb);
err_fput:
	shared_v4l2_window_reset(0);
	fput(producer.filp);
	producer.filp = NULL;
	return ret;
}

void shared_v4l2_producer_exit(void)
{
	const struct v4l2_ioctl_ops *ioctl;
	struct v4l2_requestbuffers rb;
	enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	void *ufh;
	unsigned long flags;

	if (!producer.initialized)
		return;
	producer_assert_queue_locked();
	producer_stop_work();
	ioctl = producer.config.ioctl_ops;
	if (producer.filp) {
		ufh = producer.filp->private_data;
		ioctl->vidioc_streamoff(producer.filp, ufh, type);
		memset(&rb, 0, sizeof(rb));
		rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		rb.memory = V4L2_MEMORY_MMAP;
		ioctl->vidioc_reqbufs(producer.filp, ufh, &rb);
		shared_v4l2_window_reset(0);
		fput(producer.filp);
		producer.filp = NULL;
	}
	producer.ops.wake_consumers(producer.ops.owner, false, 0);
	spin_lock_irqsave(&producer.cancel_lock, flags);
	producer.cancel_queue = NULL;
	producer.cancel_depth = 0;
	spin_unlock_irqrestore(&producer.cancel_lock, flags);
	WRITE_ONCE(producer.private_capture_queue, NULL);
	producer.initialized = false;
}
