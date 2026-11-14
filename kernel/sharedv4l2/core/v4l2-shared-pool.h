/* SPDX-License-Identifier: GPL-2.0 */
#ifndef V4L2_SHARED_POOL_H
#define V4L2_SHARED_POOL_H

#include <linux/bitmap.h>
#include <linux/types.h>
#include <linux/videodev2.h>

#include "v4l2-shared-ghost.h"

struct mem_cgroup;

struct shared_v4l2_private_slot {
	bool allocated;
	bool valid;
	/* Emergency holder/headroom backing, outside the policy budget. */
	bool safety_only;
	u32 seq;
	struct v4l2_buffer meta;
	void *data;
	size_t size;
	int mapped_idx;
};

/*
 * Storage ownership and allocation accounting for one consumer.  Policy and
 * lifecycle synchronization remain with the adapter; callers serialize all
 * operations with the per-fd private-history mutex.
 */
struct shared_v4l2_private_pool {
	/* Opt-in preservation may promote occupied safety slots without moving data. */
	bool bounded_preservation;
	/* Referenced opener memcg; NULL keeps the original uncharged allocator. */
	struct mem_cgroup *memcg;
	/* Mirrors slot.valid under the history mutex, including mapped/safety slots. */
	DECLARE_BITMAP(valid_slots, SHARED_V4L2_GHOST_MAX_ENTRIES);
	struct shared_v4l2_private_slot slots[SHARED_V4L2_GHOST_MAX_ENTRIES];
	/* Actual allocated policy prefix, including slots awaiting retirement. */
	int capacity;
	/* Tail slots drain existing payloads but do not accept new copies. */
	int retiring_slots;
	int used;
	int safety_slots;
	int peak_safety_slots;
	u64 alloc_slots;
	u64 release_slots;
};

void shared_v4l2_pool_init(struct shared_v4l2_private_pool *pool);
/* Call once on an empty pool, in the consumer's open context. */
int shared_v4l2_pool_account_current(struct shared_v4l2_private_pool *pool);
/* Stream reset frees backing but retains the opener's accounting identity. */
void shared_v4l2_pool_reset_locked(struct shared_v4l2_private_pool *pool);
void shared_v4l2_pool_destroy_locked(struct shared_v4l2_private_pool *pool);
int shared_v4l2_pool_find_seq_locked(struct shared_v4l2_private_pool *pool,
				     u32 seq);
int shared_v4l2_pool_find_free_locked(struct shared_v4l2_private_pool *pool);
int
shared_v4l2_pool_find_safety_free_locked(struct shared_v4l2_private_pool *pool,
					 size_t frame_size, int limit);
int
shared_v4l2_pool_prepare_policy_locked(struct shared_v4l2_private_pool *pool,
				       int idx, size_t frame_size);
void shared_v4l2_pool_release_locked(struct shared_v4l2_private_pool *pool,
				     int idx);
int shared_v4l2_pool_trim_retired_locked(struct shared_v4l2_private_pool *pool);

#endif /* V4L2_SHARED_POOL_H */
