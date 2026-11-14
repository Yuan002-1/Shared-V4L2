// SPDX-License-Identifier: GPL-2.0
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/string.h>

#include "v4l2-shared-history.h"

static void shared_v4l2_history_clear_private_slots(
					struct shared_v4l2_history *history)
{
	int i;

	for (i = 0; i < SHARED_V4L2_GHOST_MAX_ENTRIES; i++)
		history->private_slot[i] = -1;
}

void shared_v4l2_history_init(struct shared_v4l2_history *history)
{
	if (!history)
		return;

	memset(history, 0, sizeof(*history));
	mutex_init(&history->lock);
	shared_v4l2_pool_init(&history->pool);
	shared_v4l2_control_reset(&history->controller);
	shared_v4l2_control_demand_reset(&history->demand_state);
	shared_v4l2_history_clear_private_slots(history);
}

void shared_v4l2_history_reset(struct shared_v4l2_history *history)
{
	u64 control_last_ns;

	if (!history)
		return;

	mutex_lock(&history->lock);
	/* Preserve the established control-interval origin across stream reset. */
	control_last_ns = history->control_last_ns;
	shared_v4l2_pool_reset_locked(&history->pool);
	shared_v4l2_control_reset(&history->controller);
	shared_v4l2_control_demand_reset(&history->demand_state);

	history->memory_x1000 = 0;
	history->period_history_hits = 0;
	history->period_ordered_skips = 0;
	history->period_slot_full = 0;
	history->control_count = 0;
	history->last_demand = 0;
	history->slot_full_misses = 0;
	history->raw_deficit = 0;
	history->pressure_input = 0;
	history->history_used = 0;
	history->control_ticks = 0;
	history->copy_ops = 0;
	history->copy_bytes = 0;
	history->holder_copy_ops = 0;
	history->holder_copy_bytes = 0;
	history->holder_copy_failures = 0;
	history->headroom_fallbacks = 0;
	history->headroom_copy_ops = 0;
	history->headroom_copy_bytes = 0;
	history->headroom_retries = 0;
	history->headroom_failures = 0;
	history->ordered_skips = 0;
	history->control_last_ns = control_last_ns;
	shared_v4l2_history_clear_private_slots(history);
	mutex_unlock(&history->lock);
}

int shared_v4l2_history_lookup(struct shared_v4l2_history *history, u32 seq,
			       struct v4l2_buffer *meta, void **data,
			       size_t *size)
{
	int idx;

	if (!history || !meta || !data || !size)
		return -EINVAL;

	mutex_lock(&history->lock);
	idx = shared_v4l2_pool_find_seq_locked(&history->pool, seq);
	if (idx < 0) {
		mutex_unlock(&history->lock);
		return -ENOENT;
	}
	*meta = history->pool.slots[idx].meta;
	*data = history->pool.slots[idx].data;
	*size = history->pool.slots[idx].size;
	mutex_unlock(&history->lock);
	return idx;
}

int shared_v4l2_history_mark_mapped(struct shared_v4l2_history *history,
				    int slot_idx, int user_idx)
{
	if (!history || slot_idx < 0 ||
	    slot_idx >= SHARED_V4L2_GHOST_MAX_ENTRIES || user_idx < 0 ||
	    user_idx >= SHARED_V4L2_GHOST_MAX_ENTRIES)
		return -EINVAL;

	mutex_lock(&history->lock);
	if (!history->pool.slots[slot_idx].valid) {
		mutex_unlock(&history->lock);
		return -ENOENT;
	}
	history->pool.slots[slot_idx].mapped_idx = user_idx;
	history->private_slot[user_idx] = slot_idx;
	mutex_unlock(&history->lock);
	return 0;
}

/* Caller owns history->lock and has reserved an allocated, unused slot. */
size_t shared_v4l2_history_store_locked(
				    struct shared_v4l2_history *history,
				    int slot_idx,
				    const struct v4l2_buffer *meta,
				    const void *src, size_t nbytes)
{
	struct shared_v4l2_private_slot *slot;

	if (!history || slot_idx < 0 ||
	    slot_idx >= SHARED_V4L2_GHOST_MAX_ENTRIES || !meta || !src ||
	    !nbytes)
		return 0;

	slot = &history->pool.slots[slot_idx];
	if (!slot->data || !slot->size || slot->valid)
		return 0;

	nbytes = min(nbytes, slot->size);
	memcpy(slot->data, src, nbytes);
	slot->meta = *meta;
	slot->meta.length = slot->size;
	slot->seq = meta->sequence;
	slot->valid = true;
	__set_bit(slot_idx, history->pool.valid_slots);
	slot->mapped_idx = -1;
	history->pool.used++;
	history->copy_ops++;
	history->copy_bytes += nbytes;
	return nbytes;
}

static u32 shared_v4l2_history_u32_add(u32 value, u32 add)
{
	if (add > U32_MAX - value)
		return U32_MAX;
	return value + add;
}

void shared_v4l2_history_observe_success(
				    struct shared_v4l2_history *history,
				    u32 history_used, u32 skipped)
{
	if (!history)
		return;

	mutex_lock(&history->lock);
	history->period_history_hits = shared_v4l2_history_u32_add(
		history->period_history_hits, history_used);
	history->period_ordered_skips = shared_v4l2_history_u32_add(
		history->period_ordered_skips, skipped);
	history->pressure_input += skipped;
	history->history_used += history_used;
	history->ordered_skips += skipped;
	mutex_unlock(&history->lock);
}

bool shared_v4l2_history_invalidate_slot_locked(
				    struct shared_v4l2_history *history,
				    int slot_idx)
{
	struct shared_v4l2_private_slot *slot;

	if (!history || slot_idx < 0 ||
	    slot_idx >= SHARED_V4L2_GHOST_MAX_ENTRIES)
		return false;

	slot = &history->pool.slots[slot_idx];
	if (!slot->valid)
		return false;
	slot->valid = false;
	__clear_bit(slot_idx, history->pool.valid_slots);
	slot->mapped_idx = -1;
	if (history->pool.used > 0)
		history->pool.used--;
	return true;
}

void shared_v4l2_history_note_slot_full_locked(
				    struct shared_v4l2_history *history)
{
	if (!history)
		return;

	/* A zero-capacity pool can also fail to preserve a pending frame. */
	history->period_slot_full = shared_v4l2_history_u32_add(
		history->period_slot_full, 1);
	history->slot_full_misses++;
}
