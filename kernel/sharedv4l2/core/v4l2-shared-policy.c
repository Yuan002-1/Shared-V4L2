// SPDX-License-Identifier: GPL-2.0
/* Private-capacity bounds and actuation for SharedV4L2. */

#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/string.h>

#include "v4l2-shared-policy.h"

int shared_v4l2_policy_capacity_limit(u32 semantic_capacity)
{
	/*
	 * N-K_hw is only the instantaneous overlap deficit.  Once a Ghost FIFO
	 * fills, the producer may continue advancing and eventually evict all N
	 * admitted frames.  Keep N as the actuator bound; policy still decides
	 * how many of those slots are actually allocated.
	 */
	return clamp_t(u32, semantic_capacity, 0,
			SHARED_V4L2_GHOST_MAX_ENTRIES);
}

void shared_v4l2_policy_resize_locked(
				struct shared_v4l2_history *history,
				int target, int max_change, size_t frame_size,
				struct shared_v4l2_policy_resize_result *result)
{
	struct shared_v4l2_private_pool *pool;
	int limit = SHARED_V4L2_GHOST_MAX_ENTRIES;
	int end;
	int i;

	if (!result)
		return;
	memset(result, 0, sizeof(*result));
	if (!history) {
		result->error = -EINVAL;
		return;
	}

	pool = &history->pool;
	result->capacity_before = pool->capacity;
	target = clamp(target, 0, limit);
	max_change = clamp(max_change, 0, limit);
	/* Replace the pending plan, including partial or complete cancellation. */
	pool->retiring_slots = min(max(pool->capacity - target, 0), max_change);

	if (target > pool->capacity) {
		end = min(target, pool->capacity + max_change);
		for (i = pool->capacity; i < end; i++) {
			if (!frame_size) {
				result->error = -EINVAL;
				break;
			}
			result->error = shared_v4l2_pool_prepare_policy_locked(
							pool, i, frame_size);
			if (result->error)
				break;
			pool->capacity++;
			result->allocated++;
		}
	} else if (target < pool->capacity) {
		result->released = shared_v4l2_pool_trim_retired_locked(pool);
	}

	result->capacity_after = pool->capacity;
}

void shared_v4l2_policy_apply_static(
				struct shared_v4l2_history *history,
				int requested, u32 semantic_capacity,
				size_t frame_size,
				struct shared_v4l2_policy_resize_result *result)
{
	int limit;
	int target;

	if (!result)
		return;
	memset(result, 0, sizeof(*result));
	if (!history || requested < 0) {
		result->error = -EINVAL;
		return;
	}

	limit = shared_v4l2_policy_capacity_limit(semantic_capacity);
	target = clamp(requested, 0, limit);
	mutex_lock(&history->lock);
	/* Static capacity is installed after reset, so only growth is expected. */
	if (target > history->pool.capacity)
		shared_v4l2_policy_resize_locked(history, target, limit,
						 frame_size, result);
	else
		result->capacity_before = result->capacity_after =
			history->pool.capacity;
	mutex_unlock(&history->lock);
}

bool shared_v4l2_policy_observe_dq(struct shared_v4l2_history *history,
				   int window)
{
	bool control_due = false;

	if (!history || window <= 0)
		return false;

	mutex_lock(&history->lock);
	history->control_count++;
	if (history->control_count >= window) {
		history->control_count = 0;
		history->control_ticks++;
		control_due = true;
	}
	mutex_unlock(&history->lock);
	return control_due;
}

void shared_v4l2_policy_control(
				struct shared_v4l2_history *history,
				const struct shared_v4l2_policy_control_config *config,
				const struct shared_v4l2_policy_control_input *input,
				struct shared_v4l2_policy_control_result *result)
{
	int history_target;
	int raw_demand;
	int demand;

	if (!result)
		return;
	memset(result, 0, sizeof(*result));
	if (!history || !config || !input)
		return;

	mutex_lock(&history->lock);
	history_target = shared_v4l2_control_backlog_demand(
		input->history_slots, 0, config->actuator.capacity_limit);
	raw_demand = shared_v4l2_control_backlog_demand(
		input->history_slots, input->holder_reserve,
		config->actuator.capacity_limit);
	/* Confirm a decrease before PI, so transient lows accumulate no
	 * negative integral and schedule no premature slot retirement.
	 */
	demand = shared_v4l2_control_confirm_demand(&history->demand_state,
		raw_demand, config->actuator.capacity_limit);

	/* Outcomes describe service, not additional slots to add to the peak. */
	result->history_hits = min_t(u32, history->period_history_hits, INT_MAX);
	result->ordered_skips = min_t(u32, history->period_ordered_skips, INT_MAX);
	result->slot_full_misses = history->period_slot_full;
	history->period_history_hits = 0;
	history->period_ordered_skips = 0;
	history->period_slot_full = 0;
	history->last_demand = demand;
	history->memory_x1000 = min_t(int, demand, INT_MAX / 1000) * 1000;

	shared_v4l2_control_step(&history->controller, &config->actuator,
				 demand, history->pool.capacity, &result->actuator);
	shared_v4l2_policy_resize_locked(history,
		clamp(history->pool.capacity + result->actuator.step, 0,
		      config->actuator.capacity_limit),
		config->actuator.max_step, input->frame_size, &result->resize);

	result->control_ticks = history->control_ticks;
	result->history_slots = input->history_slots;
	result->history_target = history_target;
	result->holder_reserve = input->holder_reserve;
	result->raw_demand = raw_demand;
	result->demand = demand;
	result->pool_used = history->pool.used;
	result->safety_slots = history->pool.safety_slots;
	mutex_unlock(&history->lock);
}
