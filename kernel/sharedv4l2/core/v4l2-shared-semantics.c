// SPDX-License-Identifier: GPL-2.0
/* Consumer delivery obligations and off-window backlog for SharedV4L2. */

#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/string.h>

#include "v4l2-shared-semantics.h"

static void semantics_fail_locked(struct shared_v4l2_semantics *semantics,
				  u32 seq, int error)
{
	if (!semantics->bounded_history || semantics->preservation_errno)
		return;
	semantics->preservation_seq = seq;
	semantics->preservation_failures++;
	WRITE_ONCE(semantics->preservation_errno, error < 0 ? error : -EIO);
}

static u32 semantics_total_locked(const struct shared_v4l2_semantics *semantics)
{
	return semantics->ghost.count + semantics->held_obligations;
}

static bool semantics_seen_locked(const struct shared_v4l2_semantics *semantics,
				  u32 seq)
{
	return (semantics->ghost.admitted || semantics->ghost.skipped_full) &&
	       seq <= semantics->ghost.last_seq;
}

void shared_v4l2_semantics_set_bounded(struct shared_v4l2_semantics *semantics,
				      bool enabled)
{
	unsigned long flags;

	spin_lock_irqsave(&semantics->ghost.lock, flags);
	WRITE_ONCE(semantics->bounded_history, enabled);
	spin_unlock_irqrestore(&semantics->ghost.lock, flags);
}

bool shared_v4l2_semantics_bounded(const struct shared_v4l2_semantics *semantics)
{
	return READ_ONCE(semantics->bounded_history);
}

int shared_v4l2_semantics_error(const struct shared_v4l2_semantics *semantics)
{
	return shared_v4l2_semantics_bounded(semantics) ?
		READ_ONCE(semantics->preservation_errno) : 0;
}

void shared_v4l2_semantics_fail(struct shared_v4l2_semantics *semantics,
			       u32 seq, int error)
{
	unsigned long flags;

	spin_lock_irqsave(&semantics->ghost.lock, flags);
	semantics_fail_locked(semantics, seq, error);
	spin_unlock_irqrestore(&semantics->ghost.lock, flags);
}

bool shared_v4l2_semantics_fail_pending(struct shared_v4l2_semantics *semantics,
				      u32 fallback, u32 seq, int error)
{
	unsigned long flags;
	bool pending;

	spin_lock_irqsave(&semantics->ghost.lock, flags);
	pending = semantics->bounded_history &&
		shared_v4l2_ghost_contains_locked(&semantics->ghost,
			shared_v4l2_semantics_capacity(semantics, fallback), seq);
	if (pending)
		semantics_fail_locked(semantics, seq, error);
	spin_unlock_irqrestore(&semantics->ghost.lock, flags);
	return pending;
}

/* The Ghost lock makes queue membership and off-window tracking atomic. */
static bool semantics_remove_offwindow(struct shared_v4l2_semantics *semantics,
				      u32 seq)
{
	u32 i;

	for (i = 0; i < semantics->offwindow_count; i++) {
		if (semantics->offwindow_seq[i] != seq)
			continue;
		semantics->offwindow_count--;
		semantics->offwindow_seq[i] =
			semantics->offwindow_seq[semantics->offwindow_count];
		return true;
	}
	return false;
}

static void semantics_note_offwindow(struct shared_v4l2_semantics *semantics,
				    u32 capacity, u32 seq)
{
	u32 i;

	for (i = 0; i < semantics->offwindow_count; i++) {
		if (semantics->offwindow_seq[i] == seq)
			return;
	}
	if (semantics->offwindow_count >= capacity ||
	    semantics->offwindow_count >= SHARED_V4L2_GHOST_MAX_ENTRIES)
		return;
	semantics->offwindow_seq[semantics->offwindow_count++] = seq;
	semantics->offwindow_peak = max(semantics->offwindow_peak,
				       semantics->offwindow_count);
}

static void semantics_pop_locked(
			struct shared_v4l2_semantics *semantics,
			u32 fallback,
			struct shared_v4l2_semantic_pop_result *result)
{
	u32 capacity = shared_v4l2_semantics_capacity(semantics, fallback);

	memset(result, 0, sizeof(*result));
	result->depth_before = semantics->ghost.valid ?
		semantics->ghost.count : 0;
	result->popped = shared_v4l2_ghost_pop_locked(&semantics->ghost,
						     capacity, &result->seq);
	if (!result->popped)
		return;
	result->observed = semantics_remove_offwindow(semantics, result->seq);
}

void shared_v4l2_semantics_init(struct shared_v4l2_semantics *semantics)
{
	memset(semantics, 0, sizeof(*semantics));
	shared_v4l2_ghost_init(&semantics->ghost);
}

void shared_v4l2_semantics_reset(struct shared_v4l2_semantics *semantics)
{
	unsigned long flags;

	spin_lock_irqsave(&semantics->ghost.lock, flags);
	semantics->offwindow_count = 0;
	semantics->offwindow_peak = 0;
	shared_v4l2_ghost_reset_locked(&semantics->ghost);
	semantics->zero_hits = 0;
	semantics->history_hits = 0;
	semantics->holder_hits = 0;
	semantics->misses = 0;
	semantics->zero_bytes = 0;
	semantics->history_bytes = 0;
	semantics->holder_bytes = 0;
	memset(semantics->held_valid, 0, sizeof(semantics->held_valid));
	semantics->held_obligations = 0;
	semantics->peak_obligations = 0;
	semantics->preservation_failures = 0;
	semantics->preservation_seq = 0;
	WRITE_ONCE(semantics->preservation_errno, 0);
	spin_unlock_irqrestore(&semantics->ghost.lock, flags);
}

void shared_v4l2_semantics_set_capacity(
				 struct shared_v4l2_semantics *semantics,
				 u32 capacity)
{
	unsigned long flags;

	spin_lock_irqsave(&semantics->ghost.lock, flags);
	if (semantics->bounded_history && semantics_total_locked(semantics) &&
	    capacity != semantics->ghost.capacity) {
		semantics_fail_locked(semantics, semantics->ghost.head_seq, -EBUSY);
		spin_unlock_irqrestore(&semantics->ghost.lock, flags);
		return;
	}
	shared_v4l2_ghost_set_capacity(&semantics->ghost, capacity);
	spin_unlock_irqrestore(&semantics->ghost.lock, flags);
}

u32 shared_v4l2_semantics_capacity(
				 const struct shared_v4l2_semantics *semantics,
				 u32 fallback)
{
	return shared_v4l2_ghost_capacity(&semantics->ghost, fallback);
}

bool shared_v4l2_semantics_peek(struct shared_v4l2_semantics *semantics,
				u32 fallback, u32 *seq)
{
	return shared_v4l2_ghost_peek(&semantics->ghost,
		shared_v4l2_semantics_capacity(semantics, fallback), seq);
}

u32 shared_v4l2_semantics_count(struct shared_v4l2_semantics *semantics)
{
	return shared_v4l2_ghost_count(&semantics->ghost);
}

bool shared_v4l2_semantics_contains(struct shared_v4l2_semantics *semantics,
				    u32 fallback, u32 seq)
{
	unsigned long flags;
	bool found;

	spin_lock_irqsave(&semantics->ghost.lock, flags);
	found = shared_v4l2_ghost_contains_locked(&semantics->ghost,
		shared_v4l2_semantics_capacity(semantics, fallback), seq);
	spin_unlock_irqrestore(&semantics->ghost.lock, flags);
	return found;
}

bool shared_v4l2_semantics_can_admit(struct shared_v4l2_semantics *semantics,
				     u32 fallback, u32 seq)
{
	unsigned long flags;
	bool can_admit;

	spin_lock_irqsave(&semantics->ghost.lock, flags);
	can_admit = shared_v4l2_ghost_can_admit_locked(&semantics->ghost,
		shared_v4l2_semantics_capacity(semantics, fallback), seq);
	if (semantics->bounded_history)
		can_admit = can_admit && !semantics->preservation_errno &&
			!semantics_seen_locked(semantics, seq) &&
			semantics_total_locked(semantics) <
			shared_v4l2_semantics_capacity(semantics, fallback);
	spin_unlock_irqrestore(&semantics->ghost.lock, flags);
	return can_admit;
}

u64 shared_v4l2_semantics_begin_request(
				 struct shared_v4l2_semantics *semantics)
{
	unsigned long flags;
	u64 request;

	spin_lock_irqsave(&semantics->ghost.lock, flags);
	request = ++semantics->ghost.dq_requests;
	spin_unlock_irqrestore(&semantics->ghost.lock, flags);
	return request;
}

enum shared_v4l2_ghost_admit_result
shared_v4l2_semantics_admit(struct shared_v4l2_semantics *semantics,
			    u32 fallback, u32 seq, u32 *count_after)
{
	unsigned long flags;
	enum shared_v4l2_ghost_admit_result result;

	spin_lock_irqsave(&semantics->ghost.lock, flags);
	if (semantics->bounded_history) {
		if (count_after)
			*count_after = semantics->ghost.count;
		if (semantics->preservation_errno ||
		    semantics_seen_locked(semantics, seq)) {
			result = SHARED_V4L2_GHOST_DUPLICATE;
			goto out;
		}
		if (semantics_total_locked(semantics) >=
		    shared_v4l2_semantics_capacity(semantics, fallback)) {
			shared_v4l2_ghost_note_full_locked(&semantics->ghost,
				seq, count_after);
			result = SHARED_V4L2_GHOST_FULL;
			goto out;
		}
	}
	result = shared_v4l2_ghost_admit_locked(&semantics->ghost,
		shared_v4l2_semantics_capacity(semantics, fallback), seq,
		count_after);
	if (semantics->bounded_history)
		semantics->peak_obligations = max(semantics->peak_obligations,
			semantics_total_locked(semantics));
out:
	spin_unlock_irqrestore(&semantics->ghost.lock, flags);
	return result;
}

bool shared_v4l2_semantics_note_full(
			    struct shared_v4l2_semantics *semantics,
			    u32 seq, u32 *count_after)
{
	unsigned long flags;
	bool noted;

	spin_lock_irqsave(&semantics->ghost.lock, flags);
	if (semantics->bounded_history &&
	    (semantics->preservation_errno || semantics_seen_locked(semantics, seq))) {
		noted = false;
		if (count_after)
			*count_after = semantics->ghost.count;
	} else {
		noted = shared_v4l2_ghost_note_full_locked(&semantics->ghost, seq,
							   count_after);
	}
	spin_unlock_irqrestore(&semantics->ghost.lock, flags);
	return noted;
}

bool shared_v4l2_semantics_note_eviction(
			    struct shared_v4l2_semantics *semantics,
			    u32 fallback, u32 seq)
{
	unsigned long flags;
	bool found;

	spin_lock_irqsave(&semantics->ghost.lock, flags);
	found = shared_v4l2_ghost_contains_locked(&semantics->ghost,
		shared_v4l2_semantics_capacity(semantics, fallback), seq);
	if (found)
		semantics_note_offwindow(semantics,
			shared_v4l2_semantics_capacity(semantics, fallback), seq);
	spin_unlock_irqrestore(&semantics->ghost.lock, flags);
	return found;
}

bool shared_v4l2_semantics_resync_if_empty(
			    struct shared_v4l2_semantics *semantics,
			    u32 fallback, const u32 *seqs, u32 count,
			    u32 *admitted)
{
	unsigned long flags;
	u32 capacity;
	u32 accepted;

	spin_lock_irqsave(&semantics->ghost.lock, flags);
	if (semantics->ghost.valid || semantics->ghost.count > 0 || !count) {
		spin_unlock_irqrestore(&semantics->ghost.lock, flags);
		return false;
	}
	capacity = shared_v4l2_semantics_capacity(semantics, fallback);
	if (semantics->bounded_history) {
		u32 i;

		accepted = 0;
		if (!semantics->preservation_errno) {
			for (i = 0; i < count; i++) {
				if (semantics_seen_locked(semantics, seqs[i]))
					continue;
				if (semantics_total_locked(semantics) >= capacity)
					break;
				shared_v4l2_ghost_admit_locked(&semantics->ghost,
					capacity, seqs[i], NULL);
				accepted++;
			}
		}
		if (accepted) {
			semantics->ghost.resyncs++;
			semantics->ghost.resync_frames += accepted;
			semantics->peak_obligations = max(semantics->peak_obligations,
				semantics_total_locked(semantics));
		}
		spin_unlock_irqrestore(&semantics->ghost.lock, flags);
		*admitted = accepted;
		return accepted != 0;
	}
	accepted = min(count, capacity);
	/* The round peak survives resync until the next control settlement. */
	semantics->offwindow_count = 0;
	shared_v4l2_ghost_resync_locked(&semantics->ghost, seqs, accepted);
	spin_unlock_irqrestore(&semantics->ghost.lock, flags);
	*admitted = accepted;
	return true;
}

void shared_v4l2_semantics_pop(struct shared_v4l2_semantics *semantics,
			       u32 fallback,
			       struct shared_v4l2_semantic_pop_result *result)
{
	unsigned long flags;

	spin_lock_irqsave(&semantics->ghost.lock, flags);
	/* In bounded mode an obligation can only transfer, never disappear. */
	if (semantics->bounded_history) {
		memset(result, 0, sizeof(*result));
		semantics_fail_locked(semantics, semantics->ghost.head_seq, -EIO);
		spin_unlock_irqrestore(&semantics->ghost.lock, flags);
		return;
	}
	semantics_pop_locked(semantics, fallback, result);
	spin_unlock_irqrestore(&semantics->ghost.lock, flags);
}

void shared_v4l2_semantics_pop_zero(
			       struct shared_v4l2_semantics *semantics,
			       u32 fallback, u32 bytes,
			       struct shared_v4l2_semantic_pop_result *result)
{
	unsigned long flags;

	spin_lock_irqsave(&semantics->ghost.lock, flags);
	if (semantics->bounded_history) {
		memset(result, 0, sizeof(*result));
		semantics_fail_locked(semantics, semantics->ghost.head_seq, -EIO);
		spin_unlock_irqrestore(&semantics->ghost.lock, flags);
		return;
	}
	semantics_pop_locked(semantics, fallback, result);
	semantics->zero_hits++;
	semantics->zero_bytes += bytes;
	spin_unlock_irqrestore(&semantics->ghost.lock, flags);
}

static void semantics_account_locked(struct shared_v4l2_semantics *semantics,
				      enum shared_v4l2_semantic_delivery delivery,
				      u32 bytes)
{
	switch (delivery) {
	case SHARED_V4L2_SEMANTIC_ZERO:
		semantics->zero_hits++;
		semantics->zero_bytes += bytes;
		break;
	case SHARED_V4L2_SEMANTIC_HISTORY:
		semantics->history_hits++;
		semantics->history_bytes += bytes;
		break;
	case SHARED_V4L2_SEMANTIC_HOLDER:
		semantics->holder_hits++;
		semantics->holder_bytes += bytes;
		break;
	}
}

int shared_v4l2_semantics_transfer(struct shared_v4l2_semantics *semantics,
				  u32 fallback, int user_idx, u32 expected_seq,
				  enum shared_v4l2_semantic_delivery delivery,
				  u32 bytes,
				  struct shared_v4l2_semantic_pop_result *result)
{
	unsigned long flags;
	u32 capacity;
	int error = 0;

	memset(result, 0, sizeof(*result));
	spin_lock_irqsave(&semantics->ghost.lock, flags);
	capacity = shared_v4l2_semantics_capacity(semantics, fallback);
	if (!semantics->bounded_history) {
		error = -EINVAL;
		goto out;
	}
	if (semantics->preservation_errno) {
		error = semantics->preservation_errno;
		goto out;
	}
	if (user_idx < 0 || (u32)user_idx >= capacity ||
	    semantics->held_valid[user_idx] ||
	    !semantics->ghost.valid || !semantics->ghost.count ||
	    semantics->ghost.head_seq != expected_seq ||
	    semantics_total_locked(semantics) > capacity) {
		semantics_fail_locked(semantics, expected_seq, -EIO);
		error = -EIO;
		goto out;
	}
	/* Publisher admission cannot observe a transient free credit here. */
	semantics_pop_locked(semantics, fallback, result);
	semantics->held_valid[user_idx] = true;
	semantics->held_obligations++;
	semantics_account_locked(semantics, delivery, bytes);
out:
	spin_unlock_irqrestore(&semantics->ghost.lock, flags);
	return error;
}

int shared_v4l2_semantics_release(struct shared_v4l2_semantics *semantics,
				 int user_idx)
{
	unsigned long flags;
	int error = 0;

	spin_lock_irqsave(&semantics->ghost.lock, flags);
	if (!semantics->bounded_history)
		goto out;
	if (user_idx < 0 || user_idx >= SHARED_V4L2_GHOST_MAX_ENTRIES ||
	    !semantics->held_valid[user_idx] || !semantics->held_obligations) {
		semantics_fail_locked(semantics, 0, -EIO);
		error = -EIO;
		goto out;
	}
	/* Cleanup QBUF remains legal after a different obligation has failed. */
	semantics->held_valid[user_idx] = false;
	semantics->held_obligations--;
out:
	spin_unlock_irqrestore(&semantics->ghost.lock, flags);
	return error;
}

u32 shared_v4l2_semantics_take_peak(struct shared_v4l2_semantics *semantics)
{
	unsigned long flags;
	u32 peak;

	spin_lock_irqsave(&semantics->ghost.lock, flags);
	peak = max(semantics->offwindow_peak, semantics->offwindow_count);
	/* Existing obligations remain demand in the following control round. */
	semantics->offwindow_peak = semantics->offwindow_count;
	spin_unlock_irqrestore(&semantics->ghost.lock, flags);
	return peak;
}

void shared_v4l2_semantics_account_delivery(
			       struct shared_v4l2_semantics *semantics,
			       enum shared_v4l2_semantic_delivery delivery,
			       u32 bytes)
{
	unsigned long flags;

	spin_lock_irqsave(&semantics->ghost.lock, flags);
	semantics_account_locked(semantics, delivery, bytes);
	spin_unlock_irqrestore(&semantics->ghost.lock, flags);
}

void shared_v4l2_semantics_account_miss(
			       struct shared_v4l2_semantics *semantics)
{
	unsigned long flags;

	spin_lock_irqsave(&semantics->ghost.lock, flags);
	semantics->misses++;
	spin_unlock_irqrestore(&semantics->ghost.lock, flags);
}

void shared_v4l2_semantics_snapshot(
			       struct shared_v4l2_semantics *semantics,
			       struct shared_v4l2_semantic_stats *stats)
{
	unsigned long flags;

	spin_lock_irqsave(&semantics->ghost.lock, flags);
	*stats = (struct shared_v4l2_semantic_stats) {
		.ghost_depth = semantics->ghost.count,
		.offwindow_count = semantics->offwindow_count,
		.admitted = semantics->ghost.admitted,
		.skipped_full = semantics->ghost.skipped_full,
		.zero_hits = semantics->zero_hits,
		.history_hits = semantics->history_hits,
		.holder_hits = semantics->holder_hits,
		.misses = semantics->misses,
		.expiry_stalls = 0,
		.zero_bytes = semantics->zero_bytes,
		.history_bytes = semantics->history_bytes,
		.holder_bytes = semantics->holder_bytes,
		.resyncs = semantics->ghost.resyncs,
		.resync_frames = semantics->ghost.resync_frames,
		.dq_requests = semantics->ghost.dq_requests,
		.bounded_history = semantics->bounded_history,
		.held_obligations = semantics->held_obligations,
		.total_obligations = semantics_total_locked(semantics),
		.peak_obligations = semantics->peak_obligations,
		.preservation_failures = semantics->preservation_failures,
		.preservation_errno = semantics->preservation_errno,
		.preservation_seq = semantics->preservation_seq,
	};
	spin_unlock_irqrestore(&semantics->ghost.lock, flags);
}
