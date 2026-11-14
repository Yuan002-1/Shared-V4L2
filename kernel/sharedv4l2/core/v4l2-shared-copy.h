/* SPDX-License-Identifier: GPL-2.0 */
#ifndef V4L2_SHARED_COPY_H
#define V4L2_SHARED_COPY_H

#include <linux/sched.h>
#include <linux/types.h>

#include "v4l2-shared-history.h"
#include "v4l2-shared-semantics.h"

/*
 * Narrow per-consumer view used by the private-backing data path.  The
 * adapter owns the fd and its lifetime; this module only owns decisions and
 * state transitions that materialize image payload into private backing.
 */
struct shared_v4l2_copy_client {
	struct shared_v4l2_history *history;
	struct shared_v4l2_semantics *semantics;
	u32 semantic_capacity;
	int capacity_limit;
	size_t configured_frame_size;
	int fd_id;
	pid_t pid;
	const char *comm;
	void *owner;
	bool (*admit)(void *owner, u32 seq, bool emit_trace);
	void (*admit_skip_full)(void *owner, u32 seq);
	/* Called without history->lock, while the source remains EVICTING. */
	void (*pre_eviction)(const struct v4l2_buffer *meta, const void *src,
			     size_t nbytes, bool headroom_pressure);
	bool verbose;
	bool route_trace;
};

struct shared_v4l2_copy_eviction_config {
	bool headroom_pressure;
};

void shared_v4l2_copy_reclaim_nonlive(
				struct shared_v4l2_copy_client *client);

bool shared_v4l2_copy_fixed_publish(
				struct shared_v4l2_copy_client *client,
				const struct v4l2_buffer *meta,
				const void *src, size_t nbytes);

int shared_v4l2_copy_snapshot_held(
				struct shared_v4l2_copy_client *client,
				int hw_idx, u32 seq, bool *wake);

int shared_v4l2_copy_headroom_fallback(
				struct shared_v4l2_copy_client *client,
				int hw_idx, u32 seq, bool *wake);

bool shared_v4l2_copy_on_eviction(
				struct shared_v4l2_copy_client *client,
				const struct shared_v4l2_copy_eviction_config *config,
				const struct v4l2_buffer *meta,
				const void *src, size_t nbytes);

#endif /* V4L2_SHARED_COPY_H */
