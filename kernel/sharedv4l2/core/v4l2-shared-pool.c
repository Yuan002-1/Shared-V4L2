// SPDX-License-Identifier: GPL-2.0
#include <linux/errno.h>
#include <linux/kernel.h>
#ifdef CONFIG_MEMCG
#include <linux/memcontrol.h>
#include <linux/sched/mm.h>
#endif
#include <linux/string.h>
#include <linux/vmalloc.h>

#include "v4l2-shared-pool.h"

static int
shared_v4l2_pool_prepare_locked(struct shared_v4l2_private_pool *pool,
				int idx, size_t frame_size)
{
	struct shared_v4l2_private_slot *slot;
#ifdef CONFIG_MEMCG
	struct mem_cgroup *previous;
#endif

	if (!pool || idx < 0 || idx >= SHARED_V4L2_GHOST_MAX_ENTRIES ||
	    !frame_size)
		return -EINVAL;

	slot = &pool->slots[idx];
	if (slot->data && slot->size >= frame_size) {
		slot->allocated = true;
		return 0;
	}
	if (slot->data) {
		vfree(slot->data);
		slot->data = NULL;
		slot->size = 0;
	}

#ifdef CONFIG_MEMCG
	if (pool->memcg) {
		/* A producer/other consumer may allocate on this context's behalf. */
		previous = set_active_memcg(pool->memcg);
		/* Mapping uses vm_insert_page, not remap_vmalloc_range; zero all
		 * pages, including the last page's padding exposed to userspace.
		 */
		slot->data = __vmalloc(frame_size, GFP_KERNEL_ACCOUNT | __GFP_ZERO);
		set_active_memcg(previous);
	} else
#endif
	{
		slot->data = vmalloc_user(frame_size);
	}
	if (!slot->data)
		return -ENOMEM;
	slot->size = frame_size;
	slot->allocated = true;
	slot->valid = false;
	__clear_bit(idx, pool->valid_slots);
	slot->mapped_idx = -1;
	pool->alloc_slots++;
	return 0;
}

void shared_v4l2_pool_init(struct shared_v4l2_private_pool *pool)
{
	int i;

	if (!pool)
		return;
	memset(pool, 0, sizeof(*pool));
	for (i = 0; i < SHARED_V4L2_GHOST_MAX_ENTRIES; i++)
		pool->slots[i].mapped_idx = -1;
}

int shared_v4l2_pool_account_current(struct shared_v4l2_private_pool *pool)
{
#ifdef CONFIG_MEMCG
	int i;

	if (!pool)
		return -EINVAL;
	if (pool->memcg)
		return 0;
	for (i = 0; i < SHARED_V4L2_GHOST_MAX_ENTRIES; i++)
		if (pool->slots[i].data)
			return -EBUSY; /* Existing backing cannot be retroactively charged. */
	pool->memcg = get_mem_cgroup_from_mm(current->mm);
	return pool->memcg ? 0 : -EOPNOTSUPP;
#else
	(void)pool;
	return -EOPNOTSUPP;
#endif
}

void shared_v4l2_pool_reset_locked(struct shared_v4l2_private_pool *pool)
{
	struct mem_cgroup *memcg;
	int i;

	if (!pool)
		return;
	memcg = pool->memcg;
	for (i = 0; i < SHARED_V4L2_GHOST_MAX_ENTRIES; i++)
		vfree(pool->slots[i].data);
	shared_v4l2_pool_init(pool);
	pool->memcg = memcg;
}

void shared_v4l2_pool_destroy_locked(struct shared_v4l2_private_pool *pool)
{
	if (!pool)
		return;
	shared_v4l2_pool_reset_locked(pool);

#ifdef CONFIG_MEMCG
	if (pool->memcg)
		mem_cgroup_put(pool->memcg);
#endif
	pool->memcg = NULL;
}

int shared_v4l2_pool_find_seq_locked(struct shared_v4l2_private_pool *pool,
				     u32 seq)
{
	unsigned long i;

	if (!pool)
		return -EINVAL;
	for_each_set_bit(i, pool->valid_slots, SHARED_V4L2_GHOST_MAX_ENTRIES) {
		if (pool->slots[i].allocated && pool->slots[i].valid &&
		    pool->slots[i].seq == seq)
			return i;
	}
	return -1;
}

int shared_v4l2_pool_find_free_locked(struct shared_v4l2_private_pool *pool)
{
	int i;

	if (!pool)
		return -EINVAL;
	for (i = 0; i < pool->capacity - pool->retiring_slots &&
	     i < SHARED_V4L2_GHOST_MAX_ENTRIES; i++) {
		if (pool->slots[i].allocated &&
		    !pool->slots[i].safety_only &&
		    !pool->slots[i].valid && pool->slots[i].mapped_idx < 0)
			return i;
	}
	return -1;
}

int
shared_v4l2_pool_find_safety_free_locked(struct shared_v4l2_private_pool *pool,
					 size_t frame_size, int limit)
{
	int i;
	int ret;

	if (!pool)
		return -EINVAL;
	limit = min(limit, SHARED_V4L2_GHOST_MAX_ENTRIES);

	/* Reuse an existing emergency slot before allocating another payload. */
	for (i = limit - 1; i >= 0; i--) {
		if (pool->slots[i].allocated && pool->slots[i].safety_only &&
		    !pool->slots[i].valid && pool->slots[i].mapped_idx < 0)
			return i;
	}
	/* An outstanding shrink can leave unused slots below a busy tail.
	 * Reuse that already allocated backing for an accepted obligation;
	 * the retirement plan may wait, but preservation must not fail solely
	 * because PI marked an otherwise empty slot for future retirement.
	 */
	if (pool->bounded_preservation) {
		for (i = min(pool->capacity, limit) - 1; i >= 0; i--)
			if (pool->slots[i].allocated && !pool->slots[i].valid &&
			    pool->slots[i].mapped_idx < 0)
				return i;
	}

	/* Policy slots occupy [0, capacity); safety slots grow from the end. */
	for (i = limit - 1; i >= pool->capacity; i--) {
		if (pool->slots[i].allocated)
			continue;
		ret = shared_v4l2_pool_prepare_locked(pool, i, frame_size);
		if (ret)
			return ret;
		pool->slots[i].safety_only = true;
		pool->safety_slots++;
		pool->peak_safety_slots = max(pool->peak_safety_slots,
					      pool->safety_slots);
		return i;
	}

	return -ENOSPC;
}

int
shared_v4l2_pool_prepare_policy_locked(struct shared_v4l2_private_pool *pool,
				       int idx, size_t frame_size)
{
	struct shared_v4l2_private_slot *slot;
	int ret;

	if (!pool || idx < 0 || idx >= SHARED_V4L2_GHOST_MAX_ENTRIES || !frame_size)
		return -EINVAL;
	slot = &pool->slots[idx];
	if (slot->safety_only && (slot->valid || slot->mapped_idx >= 0)) {
		/* A bounded safety allocation already provides exactly this policy
		 * slot's backing. Promote ownership only; never resize or invalidate
		 * a pending/mapped payload while PI catches up with actual demand.
		 */
		if (!pool->bounded_preservation || !slot->allocated ||
		    !slot->data || slot->size < frame_size)
			return -EBUSY;
		slot->safety_only = false;
		if (pool->safety_slots > 0)
			pool->safety_slots--;
		return 0;
	}

	ret = shared_v4l2_pool_prepare_locked(pool, idx, frame_size);
	if (ret)
		return ret;
	if (slot->safety_only) {
		slot->safety_only = false;
		if (pool->safety_slots > 0)
			pool->safety_slots--;
	}
	return 0;
}

void shared_v4l2_pool_release_locked(struct shared_v4l2_private_pool *pool,
				     int idx)
{
	struct shared_v4l2_private_slot *slot;

	if (!pool || idx < 0 || idx >= SHARED_V4L2_GHOST_MAX_ENTRIES)
		return;
	slot = &pool->slots[idx];
	if (slot->valid || slot->mapped_idx >= 0)
		return;
	vfree(slot->data);
	slot->data = NULL;
	slot->size = 0;
	slot->allocated = false;
	if (slot->safety_only && pool->safety_slots > 0)
		pool->safety_slots--;
	slot->safety_only = false;
	pool->release_slots++;
}

/* Finish an already bounded shrink request; never retire more slots here. */
int shared_v4l2_pool_trim_retired_locked(struct shared_v4l2_private_pool *pool)
{
	int released = 0;
	int idx;

	if (!pool)
		return 0;
	while (pool->retiring_slots > 0 && pool->capacity > 0) {
		idx = pool->capacity - 1;
		if (pool->slots[idx].valid || pool->slots[idx].mapped_idx >= 0)
			break;
		shared_v4l2_pool_release_locked(pool, idx);
		pool->capacity--;
		pool->retiring_slots--;
		released++;
	}
	return released;
}
