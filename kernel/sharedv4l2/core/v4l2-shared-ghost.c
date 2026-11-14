// SPDX-License-Identifier: GPL-2.0
/* Payload-free per-consumer delivery queue for SharedV4L2. */

#include <linux/kernel.h>
#include <linux/string.h>

#include "v4l2-shared-ghost.h"

void shared_v4l2_ghost_init(struct shared_v4l2_ghost_queue *ghost)
{
	memset(ghost, 0, sizeof(*ghost));
	spin_lock_init(&ghost->lock);
}

void shared_v4l2_ghost_reset_locked(struct shared_v4l2_ghost_queue *ghost)
{
	u32 capacity = ghost->capacity;

	memset(ghost->seq, 0, sizeof(ghost->seq));
	ghost->head_pos = 0;
	ghost->head_seq = 0;
	ghost->last_seq = 0;
	ghost->count = 0;
	ghost->valid = false;
	ghost->admitted = 0;
	ghost->skipped_full = 0;
	ghost->resyncs = 0;
	ghost->resync_frames = 0;
	ghost->dq_requests = 0;
	ghost->capacity = capacity;
}

void shared_v4l2_ghost_set_capacity(struct shared_v4l2_ghost_queue *ghost,
				    u32 capacity)
{
	WRITE_ONCE(ghost->capacity,
		   min_t(u32, capacity, SHARED_V4L2_GHOST_MAX_ENTRIES));
}

u32 shared_v4l2_ghost_capacity(const struct shared_v4l2_ghost_queue *ghost,
			       u32 fallback)
{
	u32 capacity = READ_ONCE(ghost->capacity);

	if (!capacity)
		capacity = fallback;
	return clamp_t(u32, capacity, 1, SHARED_V4L2_GHOST_MAX_ENTRIES);
}

bool shared_v4l2_ghost_position_locked(const struct shared_v4l2_ghost_queue *ghost,
				       u32 capacity, u32 seq, u32 *position)
{
	u32 pos;
	u32 i;

	if (!ghost->valid || !ghost->count || !capacity)
		return false;

	/* Capacity changes can leave the old head outside the current ring. */
	pos = ghost->head_pos;
	if (pos >= capacity)
		pos %= capacity;
	for (i = 0; i < ghost->count && i < capacity; i++) {
		if (ghost->seq[pos] == seq) {
			if (position)
				*position = i;
			return true;
		}
		if (++pos == capacity)
			pos = 0;
	}
	return false;
}

bool shared_v4l2_ghost_contains_locked(const struct shared_v4l2_ghost_queue *ghost,
				       u32 capacity, u32 seq)
{
	return shared_v4l2_ghost_position_locked(ghost, capacity, seq, NULL);
}

bool shared_v4l2_ghost_peek(struct shared_v4l2_ghost_queue *ghost,
			    u32 capacity, u32 *seq)
{
	unsigned long flags;
	bool found = false;

	spin_lock_irqsave(&ghost->lock, flags);
	if (ghost->valid && ghost->count) {
		*seq = ghost->seq[ghost->head_pos % capacity];
		found = true;
	}
	spin_unlock_irqrestore(&ghost->lock, flags);
	return found;
}

u32 shared_v4l2_ghost_count(struct shared_v4l2_ghost_queue *ghost)
{
	unsigned long flags;
	u32 count = 0;

	spin_lock_irqsave(&ghost->lock, flags);
	if (ghost->valid)
		count = ghost->count;
	spin_unlock_irqrestore(&ghost->lock, flags);
	return count;
}

bool shared_v4l2_ghost_pop_locked(struct shared_v4l2_ghost_queue *ghost,
				  u32 capacity, u32 *seq)
{
	u32 pos;

	if (!ghost->valid || !ghost->count)
		return false;

	pos = ghost->head_pos % capacity;
	if (seq)
		*seq = ghost->seq[pos];
	ghost->head_pos = (ghost->head_pos + 1) % capacity;
	ghost->count--;
	if (ghost->count) {
		pos = ghost->head_pos % capacity;
		ghost->head_seq = ghost->seq[pos];
	} else {
		ghost->valid = false;
		ghost->head_seq = 0;
	}
	return true;
}

enum shared_v4l2_ghost_admit_result
shared_v4l2_ghost_admit_locked(struct shared_v4l2_ghost_queue *ghost,
			       u32 capacity, u32 seq, u32 *count_after)
{
	u32 tail;

	if (!ghost->valid) {
		ghost->seq[0] = seq;
		ghost->head_pos = 0;
		ghost->head_seq = seq;
		ghost->last_seq = seq;
		ghost->count = 1;
		ghost->valid = true;
		ghost->admitted++;
		if (count_after)
			*count_after = 1;
		return SHARED_V4L2_GHOST_ADMITTED;
	}

	if (seq <= ghost->last_seq)
		return SHARED_V4L2_GHOST_DUPLICATE;

	if (ghost->count >= capacity) {
		ghost->last_seq = seq;
		ghost->skipped_full++;
		if (count_after)
			*count_after = ghost->count;
		return SHARED_V4L2_GHOST_FULL;
	}

	tail = (ghost->head_pos + ghost->count) % capacity;
	ghost->seq[tail] = seq;
	ghost->count++;
	ghost->valid = true;
	ghost->last_seq = seq;
	ghost->admitted++;
	if (count_after)
		*count_after = ghost->count;
	return SHARED_V4L2_GHOST_ADMITTED;
}

bool shared_v4l2_ghost_note_full_locked(struct shared_v4l2_ghost_queue *ghost,
					u32 seq, u32 *count_after)
{
	if (ghost->valid && seq <= ghost->last_seq)
		return false;
	ghost->last_seq = seq;
	ghost->skipped_full++;
	if (count_after)
		*count_after = ghost->count;
	return true;
}

bool shared_v4l2_ghost_can_admit_locked(const struct shared_v4l2_ghost_queue *ghost,
					u32 capacity, u32 seq)
{
	return (!ghost->valid || seq > ghost->last_seq) &&
	       ghost->count < capacity;
}

void shared_v4l2_ghost_resync_locked(struct shared_v4l2_ghost_queue *ghost,
				     const u32 *seqs, u32 count)
{
	u32 i;

	for (i = 0; i < count; i++)
		ghost->seq[i] = seqs[i];
	ghost->head_pos = 0;
	ghost->head_seq = seqs[0];
	ghost->last_seq = seqs[count - 1];
	ghost->count = count;
	ghost->valid = true;
	ghost->admitted += count;
	ghost->resyncs++;
	ghost->resync_frames += count;
}
