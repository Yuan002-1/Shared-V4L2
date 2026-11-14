/* SPDX-License-Identifier: GPL-2.0 */
#ifndef V4L2_SHARED_POLICY_H
#define V4L2_SHARED_POLICY_H

#include <linux/types.h>

#include "v4l2-shared-history.h"

/* Result of one bounded policy-capacity adjustment. */
struct shared_v4l2_policy_resize_result {
	int capacity_before;
	int capacity_after;
	int allocated;
	int released;
	int error;
};

struct shared_v4l2_policy_control_config {
	struct shared_v4l2_control_config actuator;
};

struct shared_v4l2_policy_control_input {
	size_t frame_size;
	int history_slots;
	int holder_reserve;
};

struct shared_v4l2_policy_control_result {
	struct shared_v4l2_control_result actuator;
	u64 control_ticks;
	int history_hits;
	int ordered_skips;
	u32 slot_full_misses;
	int history_slots;
	int history_target;
	int holder_reserve;
	int raw_demand;
	int demand;
	struct shared_v4l2_policy_resize_result resize;
	int pool_used;
	int safety_slots;
};

/* The Ghost capacity is also the per-consumer private-policy upper bound. */
int shared_v4l2_policy_capacity_limit(u32 semantic_capacity);

/* Caller holds history->lock. */
void shared_v4l2_policy_resize_locked(
				struct shared_v4l2_history *history,
				int target, int max_change, size_t frame_size,
				struct shared_v4l2_policy_resize_result *result);

/* Static configuration is applied outside the DQ-counted control path. */
void shared_v4l2_policy_apply_static(
				struct shared_v4l2_history *history,
				int requested, u32 semantic_capacity,
				size_t frame_size,
				struct shared_v4l2_policy_resize_result *result);

/* Call once per successful DQBUF; true ends the N-delivery control window. */
bool shared_v4l2_policy_observe_dq(struct shared_v4l2_history *history,
				   int window);
void shared_v4l2_policy_control(
				struct shared_v4l2_history *history,
				const struct shared_v4l2_policy_control_config *config,
				const struct shared_v4l2_policy_control_input *input,
				struct shared_v4l2_policy_control_result *result);

#endif /* V4L2_SHARED_POLICY_H */
