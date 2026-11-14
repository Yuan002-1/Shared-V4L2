// SPDX-License-Identifier: GPL-2.0
#include <linux/atomic.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/spinlock.h>

#include "v4l2-shared-invariants.h"
#include "v4l2-shared-window.h"

enum shared_v4l2_window_slot_lifecycle {
	SHARED_V4L2_WINDOW_SLOT_UNUSED = 0,
	SHARED_V4L2_WINDOW_SLOT_QUEUED,
	SHARED_V4L2_WINDOW_SLOT_COMPLETED,
	SHARED_V4L2_WINDOW_SLOT_RESIDENT,
	SHARED_V4L2_WINDOW_SLOT_EVICTING,
	SHARED_V4L2_WINDOW_SLOT_EVICT_PENDING,
	SHARED_V4L2_WINDOW_SLOT_REQUEUEING,
};

struct shared_v4l2_window_slot {
	atomic_t consumer_refcnt;
	enum shared_v4l2_window_slot_lifecycle lifecycle;
	u64 resident_order;
	struct v4l2_buffer meta;
	void *data;
};

static struct shared_v4l2_window_slot
	window_slots[SHARED_V4L2_WINDOW_MAX_ENTRIES];
static DEFINE_SPINLOCK(window_lock);
static u64 window_resident_order;
static int window_count;
/* Number of slots with positive holder references, protected by window_lock. */
static int window_pinned_count;
static int window_latest_idx = -1;

/* Keep this many DMA slots out of long-lived userspace holder leases. */
static int adapter_hw_headroom = 2;
module_param(adapter_hw_headroom, int, 0644);
MODULE_PARM_DESC(adapter_hw_headroom,
		 "DMA slots reserved as producer headroom (default: 2)");

static bool window_index_valid(int idx)
{
	return idx >= 0 && idx < READ_ONCE(window_count);
}

static bool window_slot_resident(const struct shared_v4l2_window_slot *slot)
{
	return slot->lifecycle == SHARED_V4L2_WINDOW_SLOT_COMPLETED ||
	       slot->lifecycle == SHARED_V4L2_WINDOW_SLOT_RESIDENT;
}

static void window_copy_frame_locked(int idx,
				     struct shared_v4l2_window_frame *frame)
{
	frame->meta = window_slots[idx].meta;
	frame->data = window_slots[idx].data;
	frame->index = idx;
	frame->headroom_pressure = false;
}

void shared_v4l2_window_init(void)
{
	shared_v4l2_window_reset(0);
}

void shared_v4l2_window_reset(int count)
{
	unsigned long flags;
	int i;

	count = clamp_t(int, count, 0, SHARED_V4L2_WINDOW_MAX_ENTRIES);
	spin_lock_irqsave(&window_lock, flags);
	for (i = 0; i < SHARED_V4L2_WINDOW_MAX_ENTRIES; i++) {
		atomic_set(&window_slots[i].consumer_refcnt, 0);
		window_slots[i].lifecycle = SHARED_V4L2_WINDOW_SLOT_UNUSED;
		window_slots[i].resident_order = 0;
		memset(&window_slots[i].meta, 0,
		       sizeof(window_slots[i].meta));
		window_slots[i].data = NULL;
	}
	window_count = count;
	window_pinned_count = 0;
	window_latest_idx = -1;
	window_resident_order = 0;
	spin_unlock_irqrestore(&window_lock, flags);
}

int shared_v4l2_window_count(void)
{
	return READ_ONCE(window_count);
}

int shared_v4l2_window_allocation_snapshot(u32 *lengths, u32 capacity)
{
	unsigned long flags;
	int count, i;

	spin_lock_irqsave(&window_lock, flags);
	count = window_count;
	if (capacity < count) {
		spin_unlock_irqrestore(&window_lock, flags);
		return -ENOSPC;
	}
	for (i = 0; i < count; i++)
		lengths[i] = window_slots[i].meta.length;
	spin_unlock_irqrestore(&window_lock, flags);
	return count;
}

int shared_v4l2_window_headroom(void)
{
	return clamp_t(int, READ_ONCE(adapter_hw_headroom), 0,
		       max(0, shared_v4l2_window_count()));
}

int shared_v4l2_window_resident_target(void)
{
	return max(0, shared_v4l2_window_count() -
			shared_v4l2_window_headroom());
}

int shared_v4l2_window_pinned_slots(void)
{
	unsigned long flags;
	int pinned;

	spin_lock_irqsave(&window_lock, flags);
	pinned = window_pinned_count;
	spin_unlock_irqrestore(&window_lock, flags);
	return pinned;
}

bool shared_v4l2_window_latest_sequence(u32 *seq)
{
	unsigned long flags;
	bool valid = false;
	int idx;

	if (!seq)
		return false;
	spin_lock_irqsave(&window_lock, flags);
	idx = window_latest_idx;
	if (idx >= 0 && idx < window_count) {
		*seq = window_slots[idx].meta.sequence;
		valid = true;
	}
	spin_unlock_irqrestore(&window_lock, flags);
	return valid;
}

bool shared_v4l2_window_seq_resident(u32 seq, int *resident_idx)
{
	unsigned long flags;
	bool resident = false;
	int i;

	spin_lock_irqsave(&window_lock, flags);
	for (i = 0; i < window_count; i++) {
		if (window_slot_resident(&window_slots[i]) &&
		    window_slots[i].meta.sequence == seq) {
			if (resident_idx)
				*resident_idx = i;
			resident = true;
			break;
		}
	}
	if (!resident && resident_idx)
		*resident_idx = -1;
	spin_unlock_irqrestore(&window_lock, flags);
	return resident;
}

bool shared_v4l2_window_seq_eviction_in_progress(u32 seq)
{
	unsigned long flags;
	bool pending = false;
	int i;

	spin_lock_irqsave(&window_lock, flags);
	for (i = 0; i < window_count; i++) {
		if (window_slots[i].meta.sequence == seq &&
		    window_slots[i].lifecycle ==
				SHARED_V4L2_WINDOW_SLOT_EVICTING) {
			pending = true;
			break;
		}
	}
	spin_unlock_irqrestore(&window_lock, flags);
	return pending;
}

u32 shared_v4l2_window_snapshot_resident_sequences(u32 *seqs, u32 capacity)
{
	unsigned long flags;
	u32 count = 0;
	int i;

	if (!seqs || !capacity)
		return 0;
	spin_lock_irqsave(&window_lock, flags);
	for (i = 0; i < window_count && count < capacity; i++) {
		u32 seq;
		u32 pos;

		if (!window_slot_resident(&window_slots[i]) ||
		    !window_slots[i].data || !window_slots[i].meta.length)
			continue;
		seq = window_slots[i].meta.sequence;
		pos = count;
		while (pos > 0 && seqs[pos - 1] > seq) {
			seqs[pos] = seqs[pos - 1];
			pos--;
		}
		if ((pos > 0 && seqs[pos - 1] == seq) ||
		    (pos < count && seqs[pos] == seq))
			continue;
		seqs[pos] = seq;
		count++;
	}
	spin_unlock_irqrestore(&window_lock, flags);
	return count;
}

enum shared_v4l2_window_holder_result
shared_v4l2_window_holder_get(u32 seq, int *idx, bool *new_pin)
{
	unsigned long flags;
	enum shared_v4l2_window_holder_result result =
		SHARED_V4L2_WINDOW_HOLDER_NOT_RESIDENT;
	int max_pinned;
	int i;

	if (idx)
		*idx = -1;
	if (new_pin)
		*new_pin = false;
	spin_lock_irqsave(&window_lock, flags);
	for (i = 0; i < window_count; i++) {
		int refs;

		if (!window_slot_resident(&window_slots[i]) ||
		    window_slots[i].meta.sequence != seq)
			continue;
		if (idx)
			*idx = i;
		refs = atomic_read(&window_slots[i].consumer_refcnt);
		if (refs > 0) {
			atomic_inc(&window_slots[i].consumer_refcnt);
			result = SHARED_V4L2_WINDOW_HOLDER_OK;
			break;
		}
		max_pinned = max(0, window_count -
					shared_v4l2_window_headroom());
		if (window_pinned_count >= max_pinned) {
			result = SHARED_V4L2_WINDOW_HOLDER_HEADROOM;
			break;
		}
		atomic_inc(&window_slots[i].consumer_refcnt);
		if (refs == 0)
			window_pinned_count++;
		if (new_pin)
			*new_pin = true;
		result = SHARED_V4L2_WINDOW_HOLDER_OK;
		break;
	}
	spin_unlock_irqrestore(&window_lock, flags);
	return result;
}

bool shared_v4l2_window_holder_put(int idx)
{
	unsigned long flags;
	bool requeue = false;
	int refs;

	if (!window_index_valid(idx))
		return false;
	spin_lock_irqsave(&window_lock, flags);
	refs = atomic_read(&window_slots[idx].consumer_refcnt);
	if (refs > 0) {
		refs = atomic_dec_return(&window_slots[idx].consumer_refcnt);
		if (refs == 0)
			window_pinned_count--;
	} else {
		shared_v4l2_invariant_inc(SHARED_V4L2_INV_REFCNT_UNDERFLOW);
	}
	if (refs == 0 && window_slots[idx].lifecycle ==
				SHARED_V4L2_WINDOW_SLOT_EVICT_PENDING)
		requeue = true;
	spin_unlock_irqrestore(&window_lock, flags);
	return requeue;
}

void shared_v4l2_window_cache_meta(int idx, const struct v4l2_buffer *meta)
{
	unsigned long flags;

	if (!window_index_valid(idx) || !meta)
		return;
	spin_lock_irqsave(&window_lock, flags);
	window_slots[idx].meta = *meta;
	spin_unlock_irqrestore(&window_lock, flags);
}

bool shared_v4l2_window_get_meta(int idx, struct v4l2_buffer *meta)
{
	unsigned long flags;
	bool valid = false;

	if (!window_index_valid(idx) || !meta)
		return false;
	spin_lock_irqsave(&window_lock, flags);
	if (window_slots[idx].meta.length) {
		*meta = window_slots[idx].meta;
		valid = true;
	}
	spin_unlock_irqrestore(&window_lock, flags);
	return valid;
}

bool shared_v4l2_window_apply_offset(int idx, struct v4l2_buffer *meta)
{
	unsigned long flags;
	bool valid = false;

	if (!window_index_valid(idx) || !meta)
		return false;
	spin_lock_irqsave(&window_lock, flags);
	if (window_slots[idx].meta.length) {
		meta->m.offset = window_slots[idx].meta.m.offset;
		valid = true;
	}
	spin_unlock_irqrestore(&window_lock, flags);
	return valid;
}

void *shared_v4l2_window_data(int idx)
{
	unsigned long flags;
	void *data = NULL;

	if (!window_index_valid(idx))
		return NULL;
	spin_lock_irqsave(&window_lock, flags);
	data = window_slots[idx].data;
	spin_unlock_irqrestore(&window_lock, flags);
	return data;
}

int shared_v4l2_window_find_offset(unsigned long pgoff)
{
	unsigned long flags;
	int found = -1;
	int i;

	spin_lock_irqsave(&window_lock, flags);
	for (i = 0; i < window_count; i++) {
		if ((window_slots[i].meta.m.offset >> PAGE_SHIFT) == pgoff) {
			found = i;
			break;
		}
	}
	spin_unlock_irqrestore(&window_lock, flags);
	return found;
}

void shared_v4l2_window_complete(int idx, const struct v4l2_buffer *meta,
				 void *data)
{
	unsigned long flags;
	int dropped;

	if (!window_index_valid(idx) || !meta)
		return;
	spin_lock_irqsave(&window_lock, flags);
	dropped = atomic_read(&window_slots[idx].consumer_refcnt);
	if (WARN_ON_ONCE(dropped != 0)) {
		shared_v4l2_invariant_inc(
			SHARED_V4L2_INV_REFCNT_NONZERO_ON_REUSE);
		if (dropped > 0) {
			shared_v4l2_invariant_add(
				SHARED_V4L2_INV_REFCNT_FORCE_DROPPED,
				dropped);
			window_pinned_count--;
		}
		atomic_set(&window_slots[idx].consumer_refcnt, 0);
	}
	window_slots[idx].meta = *meta;
	window_slots[idx].data = data;
	window_slots[idx].lifecycle = SHARED_V4L2_WINDOW_SLOT_COMPLETED;
	window_slots[idx].resident_order = ++window_resident_order;
	window_latest_idx = idx;
	spin_unlock_irqrestore(&window_lock, flags);
}

void shared_v4l2_window_mark_queued(int idx)
{
	unsigned long flags;

	if (!window_index_valid(idx))
		return;
	spin_lock_irqsave(&window_lock, flags);
	window_slots[idx].lifecycle = SHARED_V4L2_WINDOW_SLOT_QUEUED;
	spin_unlock_irqrestore(&window_lock, flags);
}

void shared_v4l2_window_mark_resident(int idx,
				      const struct v4l2_buffer *meta)
{
	unsigned long flags;

	if (!window_index_valid(idx))
		return;
	spin_lock_irqsave(&window_lock, flags);
	if (meta)
		window_slots[idx].meta = *meta;
	if (window_slots[idx].lifecycle == SHARED_V4L2_WINDOW_SLOT_COMPLETED)
		window_slots[idx].lifecycle = SHARED_V4L2_WINDOW_SLOT_RESIDENT;
	spin_unlock_irqrestore(&window_lock, flags);
}

bool shared_v4l2_window_snapshot(int idx,
				 struct shared_v4l2_window_frame *frame)
{
	unsigned long flags;
	bool valid = false;

	if (!window_index_valid(idx) || !frame)
		return false;
	spin_lock_irqsave(&window_lock, flags);
	if (window_slots[idx].data && window_slots[idx].meta.length) {
		window_copy_frame_locked(idx, frame);
		valid = true;
	}
	spin_unlock_irqrestore(&window_lock, flags);
	return valid;
}

bool shared_v4l2_window_snapshot_held(int idx, u32 seq,
				      struct shared_v4l2_window_frame *frame)
{
	unsigned long flags;
	bool valid = false;

	if (!window_index_valid(idx) || !frame)
		return false;
	spin_lock_irqsave(&window_lock, flags);
	if (window_slot_resident(&window_slots[idx]) &&
	    window_slots[idx].meta.sequence == seq &&
	    atomic_read(&window_slots[idx].consumer_refcnt) > 0 &&
	    window_slots[idx].data) {
		window_copy_frame_locked(idx, frame);
		valid = true;
	}
	spin_unlock_irqrestore(&window_lock, flags);
	return valid;
}

bool shared_v4l2_window_get_held_delivery(int idx, u32 seq,
					 struct v4l2_buffer *meta)
{
	unsigned long flags;
	bool valid = false;

	if (!window_index_valid(idx) || !meta)
		return false;
	spin_lock_irqsave(&window_lock, flags);
	if (window_slot_resident(&window_slots[idx]) &&
	    window_slots[idx].meta.sequence == seq &&
	    atomic_read(&window_slots[idx].consumer_refcnt) > 0 &&
	    window_slots[idx].data) {
		*meta = window_slots[idx].meta;
		valid = true;
	}
	spin_unlock_irqrestore(&window_lock, flags);
	return valid;
}

bool shared_v4l2_window_snapshot_unheld(int idx, u32 seq,
					struct shared_v4l2_window_frame *frame)
{
	unsigned long flags;
	bool valid = false;

	if (!window_index_valid(idx) || !frame)
		return false;
	spin_lock_irqsave(&window_lock, flags);
	if (window_slot_resident(&window_slots[idx]) &&
	    window_slots[idx].meta.sequence == seq &&
	    atomic_read(&window_slots[idx].consumer_refcnt) == 0 &&
	    window_slots[idx].data) {
		window_copy_frame_locked(idx, frame);
		valid = true;
	}
	spin_unlock_irqrestore(&window_lock, flags);
	return valid;
}

bool shared_v4l2_window_begin_unheld_eviction(
				int idx, u32 seq,
				struct shared_v4l2_window_frame *frame)
{
	unsigned long flags;
	bool claimed = false;

	if (!window_index_valid(idx) || !frame)
		return false;
	spin_lock_irqsave(&window_lock, flags);
	if (window_slot_resident(&window_slots[idx]) &&
	    window_slots[idx].meta.sequence == seq &&
	    atomic_read(&window_slots[idx].consumer_refcnt) == 0 &&
	    window_slots[idx].data) {
		window_slots[idx].lifecycle = SHARED_V4L2_WINDOW_SLOT_EVICTING;
		window_copy_frame_locked(idx, frame);
		/* DQ reached this path because a new shared pin was refused. */
		frame->headroom_pressure = true;
		claimed = true;
	}
	spin_unlock_irqrestore(&window_lock, flags);
	return claimed;
}

bool shared_v4l2_window_begin_oldest_eviction(
				struct shared_v4l2_window_frame *frame)
{
	unsigned long flags;
	u64 oldest_order = U64_MAX;
	int candidate = -1;
	int blocked = 0;
	int resident = 0;
	int target;
	int i;

	if (!frame)
		return false;
	spin_lock_irqsave(&window_lock, flags);
	for (i = 0; i < window_count; i++) {
		if (window_slots[i].lifecycle ==
				SHARED_V4L2_WINDOW_SLOT_EVICT_PENDING &&
		    atomic_read(&window_slots[i].consumer_refcnt) > 0)
			blocked++;
		if (!window_slot_resident(&window_slots[i]))
			continue;
		resident++;
		if (window_slots[i].resident_order < oldest_order) {
			oldest_order = window_slots[i].resident_order;
			candidate = i;
		}
	}
	target = max(0, shared_v4l2_window_resident_target() - blocked);
	if (resident <= target || candidate < 0) {
		spin_unlock_irqrestore(&window_lock, flags);
		return false;
	}
	window_slots[candidate].lifecycle =
		SHARED_V4L2_WINDOW_SLOT_EVICTING;
	window_copy_frame_locked(candidate, frame);
	/* A later QBUF must not revoke protection midway through fanout. */
	frame->headroom_pressure = shared_v4l2_window_resident_target() > 0 &&
		window_pinned_count >= shared_v4l2_window_resident_target();
	spin_unlock_irqrestore(&window_lock, flags);
	return true;
}

int shared_v4l2_window_finish_eviction(int idx)
{
	unsigned long flags;
	int ret = 0;

	if (!window_index_valid(idx))
		return -EINVAL;
	spin_lock_irqsave(&window_lock, flags);
	if (WARN_ON_ONCE(window_slots[idx].lifecycle !=
				SHARED_V4L2_WINDOW_SLOT_EVICTING)) {
		shared_v4l2_invariant_inc(
			SHARED_V4L2_INV_LIFECYCLE_UNEXPECTED);
		ret = -EIO;
	} else {
		window_slots[idx].lifecycle =
			SHARED_V4L2_WINDOW_SLOT_EVICT_PENDING;
	}
	spin_unlock_irqrestore(&window_lock, flags);
	return ret;
}

int shared_v4l2_window_claim_next_requeue(int start_idx,
					struct v4l2_buffer *meta)
{
	unsigned long flags;
	int claimed = -1;
	int idx;

	if (!window_index_valid(start_idx) || !meta)
		return -1;
	spin_lock_irqsave(&window_lock, flags);
	for (idx = start_idx; idx < window_count; idx++) {
		if (window_slots[idx].lifecycle !=
				SHARED_V4L2_WINDOW_SLOT_EVICT_PENDING ||
		    atomic_read(&window_slots[idx].consumer_refcnt) != 0)
			continue;
		window_slots[idx].lifecycle =
			SHARED_V4L2_WINDOW_SLOT_REQUEUEING;
		*meta = window_slots[idx].meta;
		claimed = idx;
		break;
	}
	spin_unlock_irqrestore(&window_lock, flags);
	return claimed;
}

void shared_v4l2_window_finish_requeue(int idx, bool success)
{
	unsigned long flags;

	if (!window_index_valid(idx))
		return;
	spin_lock_irqsave(&window_lock, flags);
	window_slots[idx].lifecycle = success ?
		SHARED_V4L2_WINDOW_SLOT_QUEUED :
		SHARED_V4L2_WINDOW_SLOT_EVICT_PENDING;
	spin_unlock_irqrestore(&window_lock, flags);
}
