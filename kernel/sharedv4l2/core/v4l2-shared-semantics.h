/* SPDX-License-Identifier: GPL-2.0 */
#ifndef V4L2_SHARED_SEMANTICS_H
#define V4L2_SHARED_SEMANTICS_H

#include <linux/types.h>

#include "v4l2-shared-ghost.h"

/*
 * Per-consumer delivery semantics.  Ghost records payload-free obligations;
 * off-window records track admitted frames no longer in shared storage;
 * the counters describe how those obligations were ultimately served.
 */
struct shared_v4l2_semantics {
	struct shared_v4l2_ghost_queue ghost;
	/* Metadata only; protected by ghost.lock. */
	u32 offwindow_seq[SHARED_V4L2_GHOST_MAX_ENTRIES];
	u32 offwindow_count;
	u32 offwindow_peak;
	/* Opt-in total-slot budget, also protected by ghost.lock. */
	bool bounded_history;
	bool held_valid[SHARED_V4L2_GHOST_MAX_ENTRIES];
	u32 held_obligations;
	u32 peak_obligations;
	u64 preservation_failures;
	int preservation_errno;
	u32 preservation_seq;

	u64 zero_hits;
	u64 history_hits;
	u64 holder_hits;
	u64 misses;
	u64 zero_bytes;
	u64 history_bytes;
	u64 holder_bytes;
};

enum shared_v4l2_semantic_delivery {
	SHARED_V4L2_SEMANTIC_ZERO,
	SHARED_V4L2_SEMANTIC_HISTORY,
	SHARED_V4L2_SEMANTIC_HOLDER,
};

struct shared_v4l2_semantic_pop_result {
	bool popped;
	bool observed;
	u32 seq;
	u32 depth_before;
};

struct shared_v4l2_semantic_stats {
	u32 ghost_depth;
	u32 offwindow_count;
	u64 admitted;
	u64 skipped_full;
	u64 zero_hits;
	u64 history_hits;
	u64 holder_hits;
	u64 misses;
	/* Compatibility field for consumer_service/trace schemas; always zero. */
	u64 expiry_stalls;
	u64 zero_bytes;
	u64 history_bytes;
	u64 holder_bytes;
	u64 resyncs;
	u64 resync_frames;
	u64 dq_requests;
	bool bounded_history;
	u32 held_obligations;
	u32 total_obligations;
	u32 peak_obligations;
	u64 preservation_failures;
	int preservation_errno;
	u32 preservation_seq;
};

void shared_v4l2_semantics_init(struct shared_v4l2_semantics *semantics);
void shared_v4l2_semantics_reset(struct shared_v4l2_semantics *semantics);
/* Set only while the consumer is quiescent, after REQBUFS reset. */
void shared_v4l2_semantics_set_bounded(struct shared_v4l2_semantics *semantics,
				      bool enabled);
bool shared_v4l2_semantics_bounded(const struct shared_v4l2_semantics *semantics);
int shared_v4l2_semantics_error(const struct shared_v4l2_semantics *semantics);
void shared_v4l2_semantics_fail(struct shared_v4l2_semantics *semantics,
			       u32 seq, int error);
/* Eviction can race with delivery: fail only if this obligation is pending. */
bool shared_v4l2_semantics_fail_pending(struct shared_v4l2_semantics *semantics,
				      u32 fallback, u32 seq, int error);
/* Mapping succeeds before this atomic pending-to-held transfer. */
int shared_v4l2_semantics_transfer(struct shared_v4l2_semantics *semantics,
				  u32 fallback, int user_idx, u32 expected_seq,
				  enum shared_v4l2_semantic_delivery delivery,
				  u32 bytes,
				  struct shared_v4l2_semantic_pop_result *result);
/* Call only after successful backing release, before making user_idx ready. */
int shared_v4l2_semantics_release(struct shared_v4l2_semantics *semantics,
				 int user_idx);
void shared_v4l2_semantics_set_capacity(
				 struct shared_v4l2_semantics *semantics,
				 u32 capacity);
u32 shared_v4l2_semantics_capacity(
				 const struct shared_v4l2_semantics *semantics,
				 u32 fallback);

bool shared_v4l2_semantics_peek(struct shared_v4l2_semantics *semantics,
				u32 fallback, u32 *seq);
u32 shared_v4l2_semantics_count(struct shared_v4l2_semantics *semantics);
bool shared_v4l2_semantics_contains(struct shared_v4l2_semantics *semantics,
				    u32 fallback, u32 seq);
bool shared_v4l2_semantics_can_admit(struct shared_v4l2_semantics *semantics,
				     u32 fallback, u32 seq);
u64 shared_v4l2_semantics_begin_request(
				 struct shared_v4l2_semantics *semantics);

enum shared_v4l2_ghost_admit_result
shared_v4l2_semantics_admit(struct shared_v4l2_semantics *semantics,
			    u32 fallback, u32 seq, u32 *count_after);
bool shared_v4l2_semantics_note_full(
			    struct shared_v4l2_semantics *semantics,
			    u32 seq, u32 *count_after);
bool shared_v4l2_semantics_note_eviction(
			    struct shared_v4l2_semantics *semantics,
			    u32 fallback, u32 seq);
bool shared_v4l2_semantics_resync_if_empty(
			    struct shared_v4l2_semantics *semantics,
			    u32 fallback, const u32 *seqs, u32 count,
			    u32 *admitted);

void shared_v4l2_semantics_pop(struct shared_v4l2_semantics *semantics,
			       u32 fallback,
			       struct shared_v4l2_semantic_pop_result *result);
void shared_v4l2_semantics_pop_zero(
			       struct shared_v4l2_semantics *semantics,
			       u32 fallback, u32 bytes,
			       struct shared_v4l2_semantic_pop_result *result);

u32 shared_v4l2_semantics_take_peak(struct shared_v4l2_semantics *semantics);

void shared_v4l2_semantics_account_delivery(
			       struct shared_v4l2_semantics *semantics,
			       enum shared_v4l2_semantic_delivery delivery,
			       u32 bytes);
void shared_v4l2_semantics_account_miss(
			       struct shared_v4l2_semantics *semantics);
void shared_v4l2_semantics_snapshot(
			       struct shared_v4l2_semantics *semantics,
			       struct shared_v4l2_semantic_stats *stats);

#endif /* V4L2_SHARED_SEMANTICS_H */
