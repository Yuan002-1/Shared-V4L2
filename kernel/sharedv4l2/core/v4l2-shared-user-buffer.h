/* SPDX-License-Identifier: GPL-2.0 */
#ifndef V4L2_SHARED_USER_BUFFER_H
#define V4L2_SHARED_USER_BUFFER_H

#include <linux/spinlock.h>
#include <linux/types.h>

#include "v4l2-shared-ghost.h"

enum shared_v4l2_user_backing_kind {
	SHARED_V4L2_USER_BACKING_NONE = 0,
	SHARED_V4L2_USER_BACKING_HW,
	SHARED_V4L2_USER_BACKING_PRIVATE,
};

struct shared_v4l2_user_buffer_state {
	bool queued;
	bool transition;
	enum shared_v4l2_user_backing_kind backing_kind;
	int backing_idx;
	bool holder_valid;
	u32 holder_producer_seq;
	u64 holder_dq_ns;
};

struct shared_v4l2_holder_snapshot {
	enum shared_v4l2_user_backing_kind backing_kind;
	u32 producer_seq;
	u64 dq_ns;
};

struct shared_v4l2_user_buffer_queue {
	spinlock_t lock; /* serializes queued/backing transitions */
	/* One bit per queued, non-transitioning slot, protected by lock. */
	unsigned long ready_mask;
	int next_idx;
	struct shared_v4l2_user_buffer_state
		buffers[SHARED_V4L2_GHOST_MAX_ENTRIES];
};

void shared_v4l2_user_queue_init(struct shared_v4l2_user_buffer_queue *queue);
void
shared_v4l2_user_queue_reset_locked(struct shared_v4l2_user_buffer_queue *queue);
void shared_v4l2_user_buffer_clear_holder_locked(struct shared_v4l2_user_buffer_state *state);
bool
shared_v4l2_user_queue_available_locked(struct shared_v4l2_user_buffer_queue *queue,
					int count);
bool shared_v4l2_user_queue_available(struct shared_v4l2_user_buffer_queue *queue,
				      int count);
int shared_v4l2_user_queue_claim(struct shared_v4l2_user_buffer_queue *queue,
				 int count, int hardware_count, int preferred,
				 bool prefer_private);
void shared_v4l2_user_queue_commit(struct shared_v4l2_user_buffer_queue *queue,
				   int idx,
				   enum shared_v4l2_user_backing_kind kind,
				   int backing_idx);
bool shared_v4l2_user_queue_rollback(struct shared_v4l2_user_buffer_queue *queue,
				     int count, int idx);
int
shared_v4l2_user_queue_begin_return(struct shared_v4l2_user_buffer_queue *queue,
				    int count, int idx,
				    enum shared_v4l2_user_backing_kind *kind,
				    int *backing_idx);
void shared_v4l2_user_queue_cancel_return(
				struct shared_v4l2_user_buffer_queue *queue, int idx);
bool
shared_v4l2_user_queue_finish_return(struct shared_v4l2_user_buffer_queue *queue,
				     int count, int idx);

#endif /* V4L2_SHARED_USER_BUFFER_H */
