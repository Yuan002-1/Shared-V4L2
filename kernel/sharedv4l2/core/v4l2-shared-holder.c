// SPDX-License-Identifier: GPL-2.0
#include <linux/kernel.h>
#include <linux/string.h>

#include "v4l2-shared-holder.h"

void shared_v4l2_holder_reset(struct shared_v4l2_holder *holder)
{
	if (holder)
		memset(holder, 0, sizeof(*holder));
}

void shared_v4l2_holder_record_sample(
			struct shared_v4l2_holder *holder,
			enum shared_v4l2_user_backing_kind backing_kind,
			u64 hold_ns, u32 hold_generations,
			const struct shared_v4l2_holder_risk_config *config)
{
	if (!holder || !config)
		return;

	/* Private copies and immediate returns do not predict hardware leases. */
	if (backing_kind == SHARED_V4L2_USER_BACKING_HW && hold_generations > 0) {
		if (holder->hold_rto_samples == 0) {
			holder->hold_rto_srtt_ns = hold_ns;
			holder->hold_rto_var_ns = hold_ns / 2;
		} else {
			u64 old_srtt = holder->hold_rto_srtt_ns;
			u64 deviation = hold_ns > old_srtt ?
				hold_ns - old_srtt : old_srtt - hold_ns;

			holder->hold_rto_var_ns =
				(holder->hold_rto_var_ns * 3 + deviation) / 4;
			holder->hold_rto_srtt_ns =
				(old_srtt * 7 + hold_ns) / 8;
		}
		holder->hold_rto_samples++;
	}

	if (config->tracking_enabled) {
		if (hold_generations >= config->enter_generations) {
			if (holder->risk_high_run < config->enter_samples)
				holder->risk_high_run++;
			holder->risk_low_run = 0;
			if (holder->risk_high_run >= config->enter_samples)
				holder->risk = true;
		} else if (hold_generations == 0) {
			if (holder->risk_low_run < config->recover_samples)
				holder->risk_low_run++;
			holder->risk_high_run = 0;
			if (holder->risk_low_run >= config->recover_samples)
				holder->risk = false;
		} else {
			holder->risk_high_run = 0;
			holder->risk_low_run = 0;
		}
	}
}

u32 shared_v4l2_holder_reserve(bool tracking_enabled, bool risk,
			int limit, int max_in_flight, int max_pinned_slots)
{
	int reserve = 0;

	limit = max(limit, 0);
	if (tracking_enabled && risk && max_pinned_slots > 0) {
		/* Occupancy equal to K-H remains a legal hardware-only holder set. */
		reserve = max(0, max(max_in_flight, 1) - max_pinned_slots);
		reserve = min(reserve, limit);
	}
	return reserve;
}

enum shared_v4l2_holder_control_action
shared_v4l2_holder_decide_lease(
			const struct shared_v4l2_holder *holder,
			const struct shared_v4l2_holder_lease_config *config,
			struct shared_v4l2_holder_lease_decision *decision)
{
	if (!decision)
		return SHARED_V4L2_HOLDER_CONTROL_NONE;
	memset(decision, 0, sizeof(*decision));
	if (!holder || !config || !config->new_hw_pin ||
	    !config->control_enabled || !holder->risk)
		return SHARED_V4L2_HOLDER_CONTROL_NONE;

	/* holder_get_seq() already acquired the new pin; equality is legal. */
	if (config->max_pinned_slots <= 0 ||
	    config->pinned_slots <= config->max_pinned_slots)
		return SHARED_V4L2_HOLDER_CONTROL_NONE;
	if (!config->gate_enabled)
		return SHARED_V4L2_HOLDER_CONTROL_SNAPSHOT;

	decision->lease_valid = holder->hold_rto_samples > 0;
	if (holder->hold_rto_var_ns >
	    div_u64(U64_MAX - holder->hold_rto_srtt_ns, 4))
		decision->estimate_ns = U64_MAX;
	else
		decision->estimate_ns = holder->hold_rto_srtt_ns +
					4 * holder->hold_rto_var_ns;

	if (decision->lease_valid && config->frame_period_ns > 0 &&
	    config->horizon_buffers > 0) {
		if (config->frame_period_ns >
		    div_u64(U64_MAX, config->horizon_buffers))
			decision->lease_budget_ns = U64_MAX;
		else
			decision->lease_budget_ns = config->frame_period_ns *
						    config->horizon_buffers;
	} else {
		decision->lease_valid = false;
	}

	/* Equality is deliberately conservative and takes the snapshot path. */
	if (decision->lease_valid &&
	    decision->estimate_ns < decision->lease_budget_ns)
		return SHARED_V4L2_HOLDER_CONTROL_KEEP_SHORT_LEASE;
	return SHARED_V4L2_HOLDER_CONTROL_SNAPSHOT;
}

bool shared_v4l2_holder_record_delivery(
			struct shared_v4l2_user_buffer_state *state,
			const struct shared_v4l2_holder_delivery *delivery)
{
	if (!state || !delivery || state->queued || state->transition ||
	    state->backing_kind == SHARED_V4L2_USER_BACKING_NONE)
		return false;

	state->holder_valid = true;
	state->holder_producer_seq = delivery->producer_seq;
	state->holder_dq_ns = delivery->dq_ns;
	return true;
}

bool shared_v4l2_holder_take_snapshot(
			struct shared_v4l2_user_buffer_state *state,
			struct shared_v4l2_holder_snapshot *snapshot)
{
	if (!state || !snapshot || !state->holder_valid)
		return false;

	*snapshot = (struct shared_v4l2_holder_snapshot) {
		.backing_kind = state->backing_kind,
		.producer_seq = state->holder_producer_seq,
		.dq_ns = state->holder_dq_ns,
	};
	state->holder_valid = false;
	return true;
}
