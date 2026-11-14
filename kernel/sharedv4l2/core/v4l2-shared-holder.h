/* SPDX-License-Identifier: GPL-2.0 */
#ifndef V4L2_SHARED_HOLDER_H
#define V4L2_SHARED_HOLDER_H

#include <linux/types.h>

#include "v4l2-shared-user-buffer.h"

/* Per-consumer RTO estimate and hysteresis for post-DQBUF holders. */
struct shared_v4l2_holder {
	u64 hold_rto_srtt_ns;
	u64 hold_rto_var_ns;
	u64 hold_rto_samples;
	u32 risk_high_run;
	u32 risk_low_run;
	bool risk;
};

struct shared_v4l2_holder_risk_config {
	bool tracking_enabled;
	u32 enter_generations;
	u32 enter_samples;
	u32 recover_samples;
};

enum shared_v4l2_holder_control_action {
	SHARED_V4L2_HOLDER_CONTROL_NONE = 0,
	SHARED_V4L2_HOLDER_CONTROL_KEEP_SHORT_LEASE,
	SHARED_V4L2_HOLDER_CONTROL_SNAPSHOT,
};

struct shared_v4l2_holder_lease_config {
	bool control_enabled;
	bool new_hw_pin;
	bool gate_enabled;
	u32 horizon_buffers;
	u64 frame_period_ns;
	int pinned_slots;
	int max_pinned_slots;
};

struct shared_v4l2_holder_lease_decision {
	bool lease_valid;
	u64 estimate_ns;
	u64 lease_budget_ns;
};

struct shared_v4l2_holder_delivery {
	u32 producer_seq;
	u64 dq_ns;
};

void shared_v4l2_holder_reset(struct shared_v4l2_holder *holder);
void shared_v4l2_holder_record_sample(
			struct shared_v4l2_holder *holder,
			enum shared_v4l2_user_backing_kind backing_kind,
			u64 hold_ns, u32 hold_generations,
			const struct shared_v4l2_holder_risk_config *config);
u32 shared_v4l2_holder_reserve(bool tracking_enabled, bool risk,
			int limit, int max_in_flight, int max_pinned_slots);
enum shared_v4l2_holder_control_action
shared_v4l2_holder_decide_lease(
			const struct shared_v4l2_holder *holder,
			const struct shared_v4l2_holder_lease_config *config,
			struct shared_v4l2_holder_lease_decision *decision);
bool shared_v4l2_holder_record_delivery(
			struct shared_v4l2_user_buffer_state *state,
			const struct shared_v4l2_holder_delivery *delivery);
bool shared_v4l2_holder_take_snapshot(
			struct shared_v4l2_user_buffer_state *state,
			struct shared_v4l2_holder_snapshot *snapshot);

#endif /* V4L2_SHARED_HOLDER_H */
