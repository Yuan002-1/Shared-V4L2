/* SPDX-License-Identifier: GPL-2.0 */
#ifndef V4L2_SHARED_GHOST_H
#define V4L2_SHARED_GHOST_H

#include <linux/spinlock.h>
#include <linux/types.h>

#define SHARED_V4L2_GHOST_MAX_ENTRIES 32

/*
 * Per-consumer payload-free delivery obligations.  The queue records frame
 * generations only; ownership of HW/private image backing lives elsewhere.
 */
struct shared_v4l2_ghost_queue {
	spinlock_t lock; /* protects every field below */
	u32 seq[SHARED_V4L2_GHOST_MAX_ENTRIES];
	u32 head_pos;
	u32 head_seq;
	u32 last_seq;
	u32 count;
	u32 capacity;
	bool valid;

	u64 admitted;
	u64 skipped_full;
	u64 resyncs;
	u64 resync_frames;
	u64 dq_requests;
};

enum shared_v4l2_ghost_admit_result {
	SHARED_V4L2_GHOST_DUPLICATE,
	SHARED_V4L2_GHOST_ADMITTED,
	SHARED_V4L2_GHOST_FULL,
};

void shared_v4l2_ghost_init(struct shared_v4l2_ghost_queue *ghost);
void shared_v4l2_ghost_reset_locked(struct shared_v4l2_ghost_queue *ghost);
void shared_v4l2_ghost_set_capacity(struct shared_v4l2_ghost_queue *ghost,
				    u32 capacity);
u32 shared_v4l2_ghost_capacity(const struct shared_v4l2_ghost_queue *ghost,
			       u32 fallback);

bool shared_v4l2_ghost_position_locked(const struct shared_v4l2_ghost_queue *ghost,
				       u32 capacity, u32 seq, u32 *position);
bool shared_v4l2_ghost_contains_locked(const struct shared_v4l2_ghost_queue *ghost,
				       u32 capacity, u32 seq);
bool shared_v4l2_ghost_peek(struct shared_v4l2_ghost_queue *ghost,
			    u32 capacity, u32 *seq);
u32 shared_v4l2_ghost_count(struct shared_v4l2_ghost_queue *ghost);

bool shared_v4l2_ghost_pop_locked(struct shared_v4l2_ghost_queue *ghost,
				  u32 capacity, u32 *seq);
enum shared_v4l2_ghost_admit_result
shared_v4l2_ghost_admit_locked(struct shared_v4l2_ghost_queue *ghost,
			       u32 capacity, u32 seq, u32 *count_after);
bool shared_v4l2_ghost_note_full_locked(struct shared_v4l2_ghost_queue *ghost,
					u32 seq, u32 *count_after);
bool shared_v4l2_ghost_can_admit_locked(const struct shared_v4l2_ghost_queue *ghost,
					u32 capacity, u32 seq);
void shared_v4l2_ghost_resync_locked(struct shared_v4l2_ghost_queue *ghost,
				     const u32 *seqs, u32 count);

#endif /* V4L2_SHARED_GHOST_H */
