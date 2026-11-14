// SPDX-License-Identifier: GPL-2.0
/* SharedV4L2 safety counters and their export schema. */

#include <linux/atomic.h>
#include <linux/debugfs.h>
#include <linux/kernel.h>
#include <linux/seq_file.h>

#include "v4l2-shared-invariants.h"

static const char * const invariant_names[SHARED_V4L2_INV_COUNT] = {
	[SHARED_V4L2_INV_REFCNT_UNDERFLOW] = "refcnt_underflow",
	[SHARED_V4L2_INV_REFCNT_NONZERO_ON_REUSE] = "refcnt_nonzero_on_reuse",
	[SHARED_V4L2_INV_REFCNT_FORCE_DROPPED] = "refcnt_force_dropped",
	[SHARED_V4L2_INV_LIFECYCLE_UNEXPECTED] = "lifecycle_unexpected",
	[SHARED_V4L2_INV_PRODUCER_SEQ_REGRESSION] = "producer_seq_regression",
	[SHARED_V4L2_INV_ROUTE_UNEXPECTED] = "route_unexpected",
	[SHARED_V4L2_INV_STAMP_FAILURE] = "stamp_failures",
	[SHARED_V4L2_INV_STAMP_READBACK_FAILURE] = "stamp_readback_failures",
};

static atomic64_t invariant_counts[SHARED_V4L2_INV_COUNT];

void shared_v4l2_invariants_reset(void)
{
	int i;

	for (i = 0; i < SHARED_V4L2_INV_COUNT; i++)
		atomic64_set(&invariant_counts[i], 0);
}

void shared_v4l2_invariant_inc(enum shared_v4l2_invariant invariant)
{
	if (WARN_ON_ONCE(invariant < 0 || invariant >= SHARED_V4L2_INV_COUNT))
		return;
	atomic64_inc(&invariant_counts[invariant]);
}

void shared_v4l2_invariant_add(enum shared_v4l2_invariant invariant,
			       long long value)
{
	if (WARN_ON_ONCE(invariant < 0 || invariant >= SHARED_V4L2_INV_COUNT))
		return;
	atomic64_add(value, &invariant_counts[invariant]);
}

static u64 shared_v4l2_invariants_total(void)
{
	u64 total = 0;
	int i;

	for (i = 0; i < SHARED_V4L2_INV_COUNT; i++)
		total += atomic64_read(&invariant_counts[i]);
	return total;
}

static int shared_v4l2_invariants_show(struct seq_file *file, void *unused)
{
	int i;

	for (i = 0; i < SHARED_V4L2_INV_COUNT; i++)
		seq_printf(file, "%s %lld\n", invariant_names[i],
			   atomic64_read(&invariant_counts[i]));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(shared_v4l2_invariants);

void shared_v4l2_invariants_create_debugfs(struct dentry *parent)
{
	debugfs_create_file("invariants", 0400, parent, NULL,
			    &shared_v4l2_invariants_fops);
}

void shared_v4l2_invariants_log_summary(void)
{
	pr_info("[shared_v4l2_invariants] event=summary total=%llu refcnt_underflow=%lld refcnt_nonzero_on_reuse=%lld refcnt_force_dropped=%lld lifecycle_unexpected=%lld producer_seq_regression=%lld route_unexpected=%lld stamp_failures=%lld stamp_readback_failures=%lld\n",
		shared_v4l2_invariants_total(),
		atomic64_read(&invariant_counts[SHARED_V4L2_INV_REFCNT_UNDERFLOW]),
		atomic64_read(&invariant_counts[SHARED_V4L2_INV_REFCNT_NONZERO_ON_REUSE]),
		atomic64_read(&invariant_counts[SHARED_V4L2_INV_REFCNT_FORCE_DROPPED]),
		atomic64_read(&invariant_counts[SHARED_V4L2_INV_LIFECYCLE_UNEXPECTED]),
		atomic64_read(&invariant_counts[SHARED_V4L2_INV_PRODUCER_SEQ_REGRESSION]),
		atomic64_read(&invariant_counts[SHARED_V4L2_INV_ROUTE_UNEXPECTED]),
		atomic64_read(&invariant_counts[SHARED_V4L2_INV_STAMP_FAILURE]),
		atomic64_read(&invariant_counts[SHARED_V4L2_INV_STAMP_READBACK_FAILURE]));
}
