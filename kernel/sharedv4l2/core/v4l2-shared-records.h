/* SPDX-License-Identifier: GPL-2.0 */
#ifndef V4L2_SHARED_RECORDS_H
#define V4L2_SHARED_RECORDS_H

#include <linux/timekeeping.h>
#include <linux/types.h>
#include <trace/events/v4l2_shared.h>

/* Stable trace-schema writers shared by the adapter's data-path sections. */
static inline void adapter_rec_producer(u8 event, u32 seq, int buf_idx,
					u64 ktime_ns)
{
	trace_v4l2_shared_frame(event, -1, 0, seq, buf_idx,
				V4L2_SHARED_BACKING_NONE,
				V4L2_SHARED_COPY_NONE, 0, -1, ktime_ns);
}

static inline void adapter_rec_dq_return(int fd_id, int pid, u32 head_seq,
					 int buf_idx, u8 backing, int user_idx,
					 u32 bytes, u64 ktime_ns)
{
	trace_v4l2_shared_frame(V4L2_SHARED_EV_DQ_RETURN, fd_id, pid, head_seq,
				buf_idx, backing, V4L2_SHARED_COPY_NONE, bytes,
				user_idx, ktime_ns);
}

static inline void adapter_rec_user_return(u8 event, int fd_id, int pid,
					   u32 seq, int buf_idx, u8 backing,
					   int user_idx, u64 ktime_ns)
{
	trace_v4l2_shared_frame(event, fd_id, pid, seq, buf_idx, backing,
				V4L2_SHARED_COPY_NONE, 0, user_idx, ktime_ns);
}

static inline void adapter_rec_copy(u8 event, u32 seq, int buf_idx,
				    int fd_id, int pid, u8 copy_reason,
				    u32 copy_bytes)
{
	if (!trace_v4l2_shared_frame_enabled())
		return;
	trace_v4l2_shared_frame(event, fd_id, pid, seq, buf_idx,
				V4L2_SHARED_BACKING_NONE, copy_reason,
				copy_bytes, -1, ktime_get_ns());
}

static inline void adapter_rec_history_outcome(int fd_id, int pid,
						u8 event, u32 seq)
{
	trace_v4l2_shared_frame(event, fd_id, pid, seq, -1,
				V4L2_SHARED_BACKING_NONE,
				V4L2_SHARED_COPY_NONE, 0, -1, ktime_get_ns());
}

static inline void adapter_rec_request_head(int fd_id, int pid,
					     u8 event, u32 seq)
{
	trace_v4l2_shared_frame(event, fd_id, pid, seq, -1,
				V4L2_SHARED_BACKING_NONE,
				V4L2_SHARED_COPY_NONE, 0, -1, ktime_get_ns());
}

#endif /* V4L2_SHARED_RECORDS_H */
