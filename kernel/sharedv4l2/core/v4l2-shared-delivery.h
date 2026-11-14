/* SPDX-License-Identifier: GPL-2.0 */
#ifndef V4L2_SHARED_DELIVERY_H
#define V4L2_SHARED_DELIVERY_H

#include <linux/atomic.h>
#include <linux/fs.h>
#include <linux/sched.h>
#include <linux/types.h>
#include <linux/wait.h>
#include <linux/videodev2.h>

#include "v4l2-shared-cadence.h"
#include "v4l2-shared-copy.h"
#include "v4l2-shared-history.h"
#include "v4l2-shared-holder.h"
#include "v4l2-shared-semantics.h"
#include "v4l2-shared-user-buffer.h"

/*
 * Adapter-owned operations that cross the delivery boundary.  The delivery
 * module owns DQBUF routing; the adapter retains VMA, producer and per-fd
 * lifetime ownership.
 */
struct shared_v4l2_delivery_ops {
	/* Optional paired callbacks around blocking waits, never around routing. */
	void (*wait_prepare)(void *owner);
	void (*wait_finish)(void *owner);
	void (*release_history_mapping)(void *owner, int user_idx);
	/* Required by bounded mode: >0 released, 0 absent, <0 backing still owned. */
	int (*release_history_mapping_checked)(void *owner, int user_idx);
	int (*unbind)(void *owner, int user_idx);
	int (*remap_to_hw)(void *owner, int user_idx, int hw_idx);
	int (*remap_to_private)(void *owner, int user_idx, void *data,
				 size_t size);
	void (*holder_put)(void *owner, int hw_idx);
	void (*holder_note_qbuf)(void *owner, int user_idx);
	void (*evict_to_target)(void *owner);
	enum shared_v4l2_holder_control_action
	(*holder_control_decide)(void *owner, bool new_hw_pin,
				 struct shared_v4l2_holder_lease_decision *decision);
	void (*history_observe_success)(void *owner, u32 history_used, u32 skipped);
	void (*history_control_after_dq)(void *owner, const struct v4l2_buffer *meta);
	void (*holder_note_dq)(void *owner, const struct v4l2_buffer *meta);
	bool (*resync_to_hw_window)(void *owner, u32 after_seq,
				    u32 *oldest_seq, u32 *newest_seq,
				    u32 *admitted);
};

struct shared_v4l2_delivery_client {
	void *owner;
	struct file *file;
	wait_queue_head_t *waitq;
	bool *streaming;
	atomic_t *streaming_count;
	int buf_count;
	int hardware_count;
	u32 semantic_capacity;
	unsigned long shadow_pgoff_base;
	int fd_id;
	pid_t pid;
	const char *comm;

	struct shared_v4l2_cadence *stats;
	struct shared_v4l2_semantics *semantics;
	struct shared_v4l2_user_buffer_queue *user_queue;
	struct shared_v4l2_history *history;
	struct shared_v4l2_copy_client copy;
	const struct shared_v4l2_delivery_ops *ops;

	bool fixed_private_copy;
	bool verbose;
	bool route_trace;
};

int shared_v4l2_delivery_dqbuf(struct shared_v4l2_delivery_client *client,
			       struct v4l2_buffer *buffer);
int shared_v4l2_delivery_qbuf(struct shared_v4l2_delivery_client *client,
			      struct v4l2_buffer *buffer);

#endif /* V4L2_SHARED_DELIVERY_H */
