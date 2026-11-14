// SPDX-License-Identifier: GPL-2.0
#include <linux/bitops.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/string.h>

#include "v4l2-shared-user-buffer.h"

static_assert(SHARED_V4L2_GHOST_MAX_ENTRIES <= BITS_PER_LONG);

static int shared_v4l2_user_count(int count)
{
	return clamp_t(int, count, 0, SHARED_V4L2_GHOST_MAX_ENTRIES);
}

void shared_v4l2_user_buffer_clear_holder_locked(struct shared_v4l2_user_buffer_state *state)
{
	if (!state)
		return;
	state->holder_valid = false;
	state->holder_producer_seq = 0;
	state->holder_dq_ns = 0;
}

void
shared_v4l2_user_queue_reset_locked(struct shared_v4l2_user_buffer_queue *queue)
{
	int i;

	if (!queue)
		return;
	for (i = 0; i < SHARED_V4L2_GHOST_MAX_ENTRIES; i++) {
		queue->buffers[i].queued = false;
		queue->buffers[i].transition = false;
		queue->buffers[i].backing_kind = SHARED_V4L2_USER_BACKING_NONE;
		queue->buffers[i].backing_idx = -1;
		shared_v4l2_user_buffer_clear_holder_locked(&queue->buffers[i]);
	}
	queue->ready_mask = 0;
	queue->next_idx = 0;
}

void shared_v4l2_user_queue_init(struct shared_v4l2_user_buffer_queue *queue)
{
	if (!queue)
		return;
	memset(queue, 0, sizeof(*queue));
	spin_lock_init(&queue->lock);
	shared_v4l2_user_queue_reset_locked(queue);
}

bool
shared_v4l2_user_queue_available_locked(struct shared_v4l2_user_buffer_queue *queue,
					int count)
{
	if (!queue)
		return false;
	count = shared_v4l2_user_count(count);
	return count && (queue->ready_mask & GENMASK(count - 1, 0));
}

bool shared_v4l2_user_queue_available(struct shared_v4l2_user_buffer_queue *queue,
				      int count)
{
	unsigned long flags;
	bool available;

	if (!queue)
		return false;
	spin_lock_irqsave(&queue->lock, flags);
	available = shared_v4l2_user_queue_available_locked(queue, count);
	spin_unlock_irqrestore(&queue->lock, flags);
	return available;
}

/* ready is already restricted to the allowed slot range. */
static int user_queue_pick_ready(unsigned long ready, int start)
{
	unsigned long tail = ready & (~0UL << start);

	if (!ready)
		return -1;
	return __ffs(tail ? tail : ready);
}

int shared_v4l2_user_queue_claim(struct shared_v4l2_user_buffer_queue *queue,
				 int count, int hardware_count, int preferred,
				 bool prefer_private)
{
	unsigned long flags;
	unsigned long ready;
	int start = 0;
	int idx = -1;

	if (!queue)
		return -EINVAL;
	count = shared_v4l2_user_count(count);
	if (!count)
		return -ENOBUFS;

	spin_lock_irqsave(&queue->lock, flags);
	ready = queue->ready_mask & GENMASK(count - 1, 0);
	if (!ready)
		goto unavailable;
	if (preferred >= 0 && preferred < count &&
	    (ready & BIT(preferred))) {
		idx = preferred;
		goto found;
	}

	if (prefer_private && count > hardware_count) {
		int span;
		int offset;

		start = clamp_t(int, hardware_count, 0, count);
		span = count - start;
		/* Normalize once: a hardware next_idx can yield a negative remainder. */
		offset = (queue->next_idx - start) % span;
		if (offset < 0)
			offset += span;
		idx = user_queue_pick_ready(ready & GENMASK(count - 1, start),
					    start + offset);
		if (idx >= 0)
			goto found;
	}

	start = clamp_t(int, queue->next_idx, 0, count - 1);
	idx = user_queue_pick_ready(ready, start);
	if (idx >= 0)
		goto found;
unavailable:
	spin_unlock_irqrestore(&queue->lock, flags);
	return -EAGAIN;

found:
	queue->buffers[idx].queued = false;
	queue->buffers[idx].transition = true;
	queue->ready_mask &= ~BIT(idx);
	queue->next_idx = idx + 1 == count ? 0 : idx + 1;
	spin_unlock_irqrestore(&queue->lock, flags);
	return idx;
}

void shared_v4l2_user_queue_commit(struct shared_v4l2_user_buffer_queue *queue,
				   int idx,
				   enum shared_v4l2_user_backing_kind kind,
				   int backing_idx)
{
	unsigned long flags;

	if (!queue || idx < 0 || idx >= SHARED_V4L2_GHOST_MAX_ENTRIES)
		return;
	spin_lock_irqsave(&queue->lock, flags);
	queue->buffers[idx].backing_kind = kind;
	queue->buffers[idx].backing_idx = backing_idx;
	queue->buffers[idx].transition = false;
	spin_unlock_irqrestore(&queue->lock, flags);
}

static bool make_available_locked(struct shared_v4l2_user_buffer_queue *queue,
				  int count, int idx)
{
	bool was_available;

	was_available = shared_v4l2_user_queue_available_locked(queue, count);
	queue->buffers[idx].queued = true;
	queue->buffers[idx].transition = false;
	queue->ready_mask |= BIT(idx);
	queue->buffers[idx].backing_kind = SHARED_V4L2_USER_BACKING_NONE;
	queue->buffers[idx].backing_idx = -1;
	shared_v4l2_user_buffer_clear_holder_locked(&queue->buffers[idx]);
	return !was_available && idx < count;
}

bool shared_v4l2_user_queue_rollback(struct shared_v4l2_user_buffer_queue *queue,
				     int count, int idx)
{
	unsigned long flags;
	bool became_available;

	if (!queue || idx < 0 || idx >= SHARED_V4L2_GHOST_MAX_ENTRIES)
		return false;
	count = shared_v4l2_user_count(count);
	spin_lock_irqsave(&queue->lock, flags);
	became_available = make_available_locked(queue, count, idx);
	spin_unlock_irqrestore(&queue->lock, flags);
	return became_available;
}

int
shared_v4l2_user_queue_begin_return(struct shared_v4l2_user_buffer_queue *queue,
				    int count, int idx,
				    enum shared_v4l2_user_backing_kind *kind,
				    int *backing_idx)
{
	struct shared_v4l2_user_buffer_state *state;
	unsigned long flags;

	if (!queue || !kind || !backing_idx || idx < 0 ||
	    idx >= shared_v4l2_user_count(count))
		return -EINVAL;

	spin_lock_irqsave(&queue->lock, flags);
	state = &queue->buffers[idx];
	if (state->queued || state->transition) {
		int ret = state->transition ? -EBUSY : -EINVAL;

		spin_unlock_irqrestore(&queue->lock, flags);
		return ret;
	}
	state->transition = true;
	*kind = state->backing_kind;
	*backing_idx = state->backing_idx;
	spin_unlock_irqrestore(&queue->lock, flags);
	return 0;
}

void shared_v4l2_user_queue_cancel_return(
				struct shared_v4l2_user_buffer_queue *queue, int idx)
{
	unsigned long flags;

	if (!queue || idx < 0 || idx >= SHARED_V4L2_GHOST_MAX_ENTRIES)
		return;
	spin_lock_irqsave(&queue->lock, flags);
	/* Failed QBUF keeps the delivered backing and holder state intact. */
	queue->buffers[idx].transition = false;
	spin_unlock_irqrestore(&queue->lock, flags);
}

bool
shared_v4l2_user_queue_finish_return(struct shared_v4l2_user_buffer_queue *queue,
				     int count, int idx)
{
	unsigned long flags;
	bool became_available;

	if (!queue || idx < 0 || idx >= SHARED_V4L2_GHOST_MAX_ENTRIES)
		return false;
	count = shared_v4l2_user_count(count);
	spin_lock_irqsave(&queue->lock, flags);
	became_available = make_available_locked(queue, count, idx);
	spin_unlock_irqrestore(&queue->lock, flags);
	return became_available;
}
