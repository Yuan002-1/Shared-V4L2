/* SPDX-License-Identifier: GPL-2.0 */
#ifndef V4L2_SHARED_INVARIANTS_H
#define V4L2_SHARED_INVARIANTS_H

struct dentry;

enum shared_v4l2_invariant {
	SHARED_V4L2_INV_REFCNT_UNDERFLOW = 0,
	SHARED_V4L2_INV_REFCNT_NONZERO_ON_REUSE,
	SHARED_V4L2_INV_REFCNT_FORCE_DROPPED,
	SHARED_V4L2_INV_LIFECYCLE_UNEXPECTED,
	SHARED_V4L2_INV_PRODUCER_SEQ_REGRESSION,
	SHARED_V4L2_INV_ROUTE_UNEXPECTED,
	SHARED_V4L2_INV_STAMP_FAILURE,
	SHARED_V4L2_INV_STAMP_READBACK_FAILURE,
	SHARED_V4L2_INV_COUNT,
};

void shared_v4l2_invariants_reset(void);
void shared_v4l2_invariant_inc(enum shared_v4l2_invariant invariant);
void shared_v4l2_invariant_add(enum shared_v4l2_invariant invariant,
			       long long value);
void shared_v4l2_invariants_create_debugfs(struct dentry *parent);
void shared_v4l2_invariants_log_summary(void);

#endif /* V4L2_SHARED_INVARIANTS_H */
