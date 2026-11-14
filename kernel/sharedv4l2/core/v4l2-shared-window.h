/* SPDX-License-Identifier: GPL-2.0 */
#ifndef V4L2_SHARED_WINDOW_H
#define V4L2_SHARED_WINDOW_H

#include <linux/types.h>
#include <linux/videodev2.h>

#include "v4l2-shared-ghost.h"

#define SHARED_V4L2_WINDOW_MAX_ENTRIES SHARED_V4L2_GHOST_MAX_ENTRIES

enum shared_v4l2_window_holder_result {
	SHARED_V4L2_WINDOW_HOLDER_OK = 0,
	SHARED_V4L2_WINDOW_HOLDER_NOT_RESIDENT,
	SHARED_V4L2_WINDOW_HOLDER_HEADROOM,
};

struct shared_v4l2_window_frame {
	struct v4l2_buffer meta;
	void *data;
	int index;
	/* Latched at eviction claim; identical protection for every consumer. */
	bool headroom_pressure;
};

void shared_v4l2_window_init(void);
void shared_v4l2_window_reset(int count);
int shared_v4l2_window_count(void);
/* Original backing extents; includes queued/nonresident capture slots. */
int shared_v4l2_window_allocation_snapshot(u32 *lengths, u32 capacity);
int shared_v4l2_window_headroom(void);
int shared_v4l2_window_resident_target(void);
int shared_v4l2_window_pinned_slots(void);

bool shared_v4l2_window_latest_sequence(u32 *seq);
bool shared_v4l2_window_seq_resident(u32 seq, int *resident_idx);
bool shared_v4l2_window_seq_eviction_in_progress(u32 seq);
u32 shared_v4l2_window_snapshot_resident_sequences(u32 *seqs, u32 capacity);

enum shared_v4l2_window_holder_result
shared_v4l2_window_holder_get(u32 seq, int *idx, bool *new_pin);
bool shared_v4l2_window_holder_put(int idx);

void shared_v4l2_window_cache_meta(int idx, const struct v4l2_buffer *meta);
bool shared_v4l2_window_get_meta(int idx, struct v4l2_buffer *meta);
bool shared_v4l2_window_apply_offset(int idx, struct v4l2_buffer *meta);
void *shared_v4l2_window_data(int idx);
int shared_v4l2_window_find_offset(unsigned long pgoff);

void shared_v4l2_window_complete(int idx, const struct v4l2_buffer *meta,
				 void *data);
void shared_v4l2_window_mark_queued(int idx);
void shared_v4l2_window_mark_resident(int idx,
				      const struct v4l2_buffer *meta);
bool shared_v4l2_window_snapshot_held(int idx, u32 seq,
				      struct shared_v4l2_window_frame *frame);
bool shared_v4l2_window_get_held_delivery(int idx, u32 seq,
					 struct v4l2_buffer *meta);
bool shared_v4l2_window_snapshot_unheld(int idx, u32 seq,
					struct shared_v4l2_window_frame *frame);
bool shared_v4l2_window_snapshot(int idx,
				 struct shared_v4l2_window_frame *frame);

bool shared_v4l2_window_begin_unheld_eviction(
				int idx, u32 seq,
				struct shared_v4l2_window_frame *frame);
bool shared_v4l2_window_begin_oldest_eviction(
				struct shared_v4l2_window_frame *frame);
int shared_v4l2_window_finish_eviction(int idx);

/* Claim the first ready slot at or after start_idx; return its index or -1. */
int shared_v4l2_window_claim_next_requeue(int start_idx,
					struct v4l2_buffer *meta);
void shared_v4l2_window_finish_requeue(int idx, bool success);

#endif /* V4L2_SHARED_WINDOW_H */
