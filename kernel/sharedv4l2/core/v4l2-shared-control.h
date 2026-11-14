/* SPDX-License-Identifier: GPL-2.0 */
#ifndef V4L2_SHARED_CONTROL_H
#define V4L2_SHARED_CONTROL_H

#include <linux/types.h>

#define SHARED_V4L2_DEMAND_CONFIRM_ROUNDS	3

/* A rise takes effect now; a lower level must persist across three rounds. */
struct shared_v4l2_demand_state {
	int recent[SHARED_V4L2_DEMAND_CONFIRM_ROUNDS];
	unsigned int next;
};

struct shared_v4l2_control_state {
	s32 integral_x1000;
};

struct shared_v4l2_control_config {
	int kp_x1000;
	int ki_x1000;
	int integral_limit_x1000;
	int max_step;
	int capacity_limit;
};

struct shared_v4l2_control_result {
	int step;
	s32 error_x1000;
	s32 integral_x1000;
	s64 output_x1000;
};

void shared_v4l2_control_reset(struct shared_v4l2_control_state *state);
void shared_v4l2_control_demand_reset(struct shared_v4l2_demand_state *state);
int shared_v4l2_control_confirm_demand(struct shared_v4l2_demand_state *state,
				     int demand, int limit);
/* Slot demand, not a sum of delivery/miss event counts. */
int shared_v4l2_control_backlog_demand(int observed, int holder, int limit);
void shared_v4l2_control_step(struct shared_v4l2_control_state *state,
			      const struct shared_v4l2_control_config *config,
			      int demand, int capacity,
			      struct shared_v4l2_control_result *result);

#endif /* V4L2_SHARED_CONTROL_H */
