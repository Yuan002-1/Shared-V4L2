/* SPDX-License-Identifier: GPL-2.0 */
#ifndef V4L2_SHARED_HISTORY_H
#define V4L2_SHARED_HISTORY_H

#include <linux/mutex.h>
#include <linux/types.h>

#include "v4l2-shared-control.h"
#include "v4l2-shared-pool.h"

/*
 * Per-consumer state for private history protection.  Keeping this state in
 * one object makes its ownership explicit and prevents the V4L2 adapter from
 * becoming the storage definition for the history policy.
 */
struct shared_v4l2_history {
	struct mutex lock;
	struct shared_v4l2_private_pool pool;
	struct shared_v4l2_control_state controller;
	struct shared_v4l2_demand_state demand_state;
	int private_slot[SHARED_V4L2_GHOST_MAX_ENTRIES];

	int memory_x1000;
	u32 period_history_hits;
	u32 period_ordered_skips;
	u32 period_slot_full;
	u32 control_count;
	u32 last_demand;
	u64 slot_full_misses;
	u64 raw_deficit;
	u64 pressure_input;
	u64 history_used;
	u64 control_ticks;
	u64 control_last_ns;
	u64 copy_ops;
	u64 copy_bytes;
	u64 holder_copy_ops;
	u64 holder_copy_bytes;
	u64 holder_copy_failures;
	u64 headroom_fallbacks;
	u64 headroom_copy_ops;
	u64 headroom_copy_bytes;
	u64 headroom_retries;
	u64 headroom_failures;
	u64 ordered_skips;
};

void shared_v4l2_history_init(struct shared_v4l2_history *history);
void shared_v4l2_history_reset(struct shared_v4l2_history *history);
int shared_v4l2_history_lookup(struct shared_v4l2_history *history, u32 seq,
			       struct v4l2_buffer *meta, void **data,
			       size_t *size);
int shared_v4l2_history_mark_mapped(struct shared_v4l2_history *history,
				    int slot_idx, int user_idx);
size_t shared_v4l2_history_store_locked(
				    struct shared_v4l2_history *history,
				    int slot_idx,
				    const struct v4l2_buffer *meta,
				    const void *src, size_t nbytes);
/* Successful delivery outcomes are recorded without a consumer classifier. */
void shared_v4l2_history_observe_success(
				    struct shared_v4l2_history *history,
				    u32 history_used, u32 skipped);
bool shared_v4l2_history_invalidate_slot_locked(
				    struct shared_v4l2_history *history,
				    int slot_idx);
void shared_v4l2_history_note_slot_full_locked(
				    struct shared_v4l2_history *history);

#endif /* V4L2_SHARED_HISTORY_H */
