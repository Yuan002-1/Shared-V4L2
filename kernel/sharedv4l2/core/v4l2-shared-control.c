// SPDX-License-Identifier: GPL-2.0
/* Bounded fixed-point PI capacity controller for SharedV4L2. */

#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/string.h>

#include "v4l2-shared-control.h"

static int control_round_x1000(s64 value)
{
	if (value >= 0)
		return (int)div_s64(value + 500, 1000);
	return -(int)div_s64(-value + 500, 1000);
}

void shared_v4l2_control_reset(struct shared_v4l2_control_state *state)
{
	memset(state, 0, sizeof(*state));
}

void shared_v4l2_control_demand_reset(struct shared_v4l2_demand_state *state)
{
	memset(state, 0, sizeof(*state));
}

int shared_v4l2_control_confirm_demand(struct shared_v4l2_demand_state *state,
				     int demand, int limit)
{
	int target = 0;
	int i;

	limit = max(limit, 0);
	state->recent[state->next] = clamp(demand, 0, limit);
	state->next = (state->next + 1) % SHARED_V4L2_DEMAND_CONFIRM_ROUNDS;
	for (i = 0; i < SHARED_V4L2_DEMAND_CONFIRM_ROUNDS; i++)
		target = max(target, state->recent[i]);
	/* A changed capacity bound also applies to the retained observations. */
	return min(target, limit);
}

int shared_v4l2_control_backlog_demand(int observed, int holder, int limit)
{
	int history;

	limit = max(limit, 0);
	history = clamp(observed, 0, limit);
	/* Clamp before adding, including callers with large/invalid input. */
	return history + clamp(holder, 0, limit - history);
}

void shared_v4l2_control_step(struct shared_v4l2_control_state *state,
			      const struct shared_v4l2_control_config *config,
			      int demand, int capacity,
			      struct shared_v4l2_control_result *result)
{
	s32 error = (demand - capacity) * 1000;
	s32 integral = state->integral_x1000 + error;
	s64 output_raw;
	s64 output_x1000;
	int step;

	integral = clamp_t(s32, integral,
			   -abs(config->integral_limit_x1000),
			   abs(config->integral_limit_x1000));
	/* Exact tracking needs no stored actuation. An integral opposing a
	 * changed error direction must not delay the change.
	 */
	if (error == 0 || (error < 0 && integral > 0) ||
	    (error > 0 && integral < 0))
		integral = 0;
	output_raw = (s64)config->kp_x1000 * error +
		     (s64)config->ki_x1000 * integral;
	output_x1000 = div_s64(output_raw, 1000);
	step = control_round_x1000(output_x1000);
	step = clamp_t(int, step, -config->max_step, config->max_step);
	state->integral_x1000 = integral;

	*result = (struct shared_v4l2_control_result) {
		.step = step,
		.error_x1000 = error,
		.integral_x1000 = integral,
		.output_x1000 = output_x1000,
	};
}
