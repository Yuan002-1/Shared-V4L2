/* SPDX-License-Identifier: GPL-2.0 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM v4l2_shared

#if !defined(_TRACE_V4L2_SHARED_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_V4L2_SHARED_H

#include <linux/tracepoint.h>
#include <media/v4l2-shared-adapter.h>

/*
 * Structured event stream for the Shared V4L2 adapter evaluation.
 *
 * The numeric constants are part of the frozen record schema: the offline
 * oracle replay and the aggregation stage decode them.  Append new values,
 * never renumber existing ones.
 */

#define V4L2_SHARED_EV_PRODUCE			0
#define V4L2_SHARED_EV_EVICT			1
#define V4L2_SHARED_EV_ADMIT			2
#define V4L2_SHARED_EV_ADMIT_SKIP_FULL		3
#define V4L2_SHARED_EV_DQ_REQUEST		4
#define V4L2_SHARED_EV_DQ_RETURN		5
#define V4L2_SHARED_EV_DQ_SKIP			6
/*
 * EV_QBUF does not mean "the application gave the buffer back".  It marks a
 * holder-snapshot copy that happens at QBUF time and carries user_idx == -1,
 * so it cannot be paired with a delivery.  Buffer return is EV_USER_RETURN
 * (the application queued it back) and EV_USER_RECLAIM (release() took it back
 * while the application still held it); protocol conditions 3 and 6 need both.
 */
#define V4L2_SHARED_EV_QBUF			7
#define V4L2_SHARED_EV_RESYNC			8
#define V4L2_SHARED_EV_USER_RETURN		9
#define V4L2_SHARED_EV_USER_RECLAIM		10
#define V4L2_SHARED_EV_ROUTE_SOURCE_DQ		11
#define V4L2_SHARED_EV_COPY			12
#define V4L2_SHARED_EV_HISTORY_CONFIRM		13
#define V4L2_SHARED_EV_HISTORY_DELIVER		14
#define V4L2_SHARED_EV_HISTORY_EXPIRE		15
#define V4L2_SHARED_EV_REQUEST_HEAD_CONFIRM	16
#define V4L2_SHARED_EV_REQUEST_HEAD_DELIVER	17
#define V4L2_SHARED_EV_REQUEST_HEAD_EXPIRE	18
#define V4L2_SHARED_EV_CAMERA_COMPLETE		28
#define V4L2_SHARED_EV_ROUTE_ACQUIRE		29
#define V4L2_SHARED_EV_ROUTE_PUBLISH		30

/* Negative user_idx discriminators carried by EV_DQ_SKIP records. */
#define V4L2_SHARED_SKIP_EXPIRED		-1
#define V4L2_SHARED_SKIP_SAMPLING		-4

/* Append-only DQBUF retry reasons.  These are not frame or copy events. */
#define V4L2_SHARED_DQ_RETRY_WAIT_NO_USER_SLOT	1
#define V4L2_SHARED_DQ_RETRY_WAIT_EMPTY		2
#define V4L2_SHARED_DQ_RETRY_WAIT_EMPTY_AFTER_EXPIRY	3
#define V4L2_SHARED_DQ_RETRY_HEADROOM_NO_PRIVATE_SLOT	4
#define V4L2_SHARED_DQ_RETRY_CLAIM_HW_NO_SLOT	5
#define V4L2_SHARED_DQ_RETRY_CLAIM_PRIVATE_NO_SLOT	6
#define V4L2_SHARED_DQ_RETRY_HELD_DELIVERY_CHANGED	7
#define V4L2_SHARED_DQ_RETRY_REMAP_HW_ERROR		8
#define V4L2_SHARED_DQ_RETRY_REMAP_PRIVATE_ERROR	9

#define V4L2_SHARED_EVENT_NAMES						\
	{ V4L2_SHARED_EV_PRODUCE,		"produce" },		\
	{ V4L2_SHARED_EV_EVICT,			"evict" },		\
	{ V4L2_SHARED_EV_ADMIT,			"admit" },		\
	{ V4L2_SHARED_EV_ADMIT_SKIP_FULL,	"admit_skip_full" },	\
	{ V4L2_SHARED_EV_DQ_REQUEST,		"dq_request" },		\
	{ V4L2_SHARED_EV_DQ_RETURN,		"dq_return" },		\
	{ V4L2_SHARED_EV_DQ_SKIP,		"dq_skip" },		\
	{ V4L2_SHARED_EV_QBUF,			"qbuf" },		\
	{ V4L2_SHARED_EV_RESYNC,		"resync" },		\
	{ V4L2_SHARED_EV_USER_RETURN,		"user_return" },	\
	{ V4L2_SHARED_EV_USER_RECLAIM,		"user_reclaim" },	\
	{ V4L2_SHARED_EV_ROUTE_SOURCE_DQ,	"route_source_dq" },	\
	{ V4L2_SHARED_EV_COPY,			"copy" },		\
	{ V4L2_SHARED_EV_HISTORY_CONFIRM,	"history_confirm" },	\
	{ V4L2_SHARED_EV_HISTORY_DELIVER,	"history_deliver" },	\
	{ V4L2_SHARED_EV_HISTORY_EXPIRE,	"history_expire" },	\
	{ V4L2_SHARED_EV_REQUEST_HEAD_CONFIRM,	"request_head_confirm" }, \
	{ V4L2_SHARED_EV_REQUEST_HEAD_DELIVER,	"request_head_deliver" }, \
	{ V4L2_SHARED_EV_REQUEST_HEAD_EXPIRE,	"request_head_expire" }, \
	{ V4L2_SHARED_EV_CAMERA_COMPLETE,	"camera_complete" }, \
	{ V4L2_SHARED_EV_ROUTE_ACQUIRE,		"route_acquire" }, \
	{ V4L2_SHARED_EV_ROUTE_PUBLISH,		"route_publish" }

#define V4L2_SHARED_BACKING_NONE		0
#define V4L2_SHARED_BACKING_HW			1
#define V4L2_SHARED_BACKING_HISTORY		2
#define V4L2_SHARED_BACKING_HOLDER		3

#define V4L2_SHARED_BACKING_NAMES					\
	{ V4L2_SHARED_BACKING_NONE,	"none" },			\
	{ V4L2_SHARED_BACKING_HW,	"hw" },				\
	{ V4L2_SHARED_BACKING_HISTORY,	"private_history" },		\
	{ V4L2_SHARED_BACKING_HOLDER,	"holder_private" }

/* Distinguish policy history copies, safety copies, and full-copy ablation. */
#define V4L2_SHARED_COPY_NONE			0
#define V4L2_SHARED_COPY_POLICY_HISTORY		1
#define V4L2_SHARED_COPY_HOLDER_SNAPSHOT	2
#define V4L2_SHARED_COPY_HEADROOM_FALLBACK	3
#define V4L2_SHARED_COPY_FIXED_EAGER		4

#define V4L2_SHARED_COPY_NAMES						\
	{ V4L2_SHARED_COPY_NONE,		"none" },		\
	{ V4L2_SHARED_COPY_POLICY_HISTORY,	"policy_history" },	\
	{ V4L2_SHARED_COPY_HOLDER_SNAPSHOT,	"holder_snapshot" },	\
	{ V4L2_SHARED_COPY_HEADROOM_FALLBACK,	"headroom_fallback" },	\
	{ V4L2_SHARED_COPY_FIXED_EAGER,		"fixed_eager" }

/*
 * One event type for the whole stream.  The protocol requires every route to
 * emit the same schema wherever a metric is compared, and a single enable
 * switch keeps a run from capturing a partial event set.
 *
 * fd_id is the adapter's opener index; pid correlates a consumer with the
 * user-space workload generator.  Producer-side events carry fd_id = -1.
 *
 * ktime_ns carries the kernel monotonic clock explicitly instead of relying on
 * the ring buffer timestamp, whose default clock is per-CPU TSC rather than a
 * monotonic one.  Latency is therefore produce.ktime_ns (the exact frame
 * completion instant recorded by the vb2 done callback) subtracted from
 * dq_return.ktime_ns, with both endpoints on one clock.
 */
/*
 * Default-off, error-only diagnostic.  fd_id is the adapter opener identity,
 * not a userspace file descriptor; pid/tgid identify the actual caller.
 * Queue and FIFO fields are separately locked snapshots, not a transaction.
 */
TRACE_EVENT(v4l2_shared_dq_retry,
	TP_PROTO(const struct v4l2_shared_dq_retry_record *r),
	TP_ARGS(r),
	TP_STRUCT__entry(
		__field(int, fd_id)
		__field(int, owner_pid)
		__field(int, tgid)
		__field(int, pid)
		__field(int, retval)
		__field(u32, reason)
		__field(u32, queued)
		__field(u32, fifo_depth)
		__field(u32, head_valid)
		__field(u32, head_seq)
		__field(u32, skipped)
		__field(u64, request_id)
		__field(u64, ktime_ns)
	),
	TP_fast_assign(
		__entry->fd_id = r->fd_id;
		__entry->owner_pid = r->owner_pid;
		__entry->tgid = r->tgid;
		__entry->pid = r->pid;
		__entry->retval = r->retval;
		__entry->reason = r->reason;
		__entry->queued = r->queued;
		__entry->fifo_depth = r->fifo_depth;
		__entry->head_valid = r->head_valid;
		__entry->head_seq = r->head_seq;
		__entry->skipped = r->skipped;
		__entry->request_id = r->request_id;
		__entry->ktime_ns = r->ktime_ns;
	),
	TP_printk("fd_id=%d owner_pid=%d tgid=%d pid=%d retval=%d reason=%u queued=%u fifo_depth=%u head_valid=%u head_seq=%u skipped=%u request_id=%llu ktime_ns=%llu",
		__entry->fd_id, __entry->owner_pid, __entry->tgid, __entry->pid,
		__entry->retval, __entry->reason, __entry->queued,
		__entry->fifo_depth, __entry->head_valid, __entry->head_seq,
		__entry->skipped, __entry->request_id, __entry->ktime_ns)
);

TRACE_EVENT(v4l2_shared_frame,

	TP_PROTO(u8 event, int fd_id, int pid, u32 seq, int buf_idx,
		 u8 backing, u8 copy_reason, u32 copy_bytes, int user_idx,
		 u64 ktime_ns),

	TP_ARGS(event, fd_id, pid, seq, buf_idx, backing, copy_reason,
		copy_bytes, user_idx, ktime_ns),

	TP_STRUCT__entry(
		__field(u8,	event)
		__field(int,	fd_id)
		__field(int,	pid)
		__field(u32,	seq)
		__field(int,	buf_idx)
		__field(u8,	backing)
		__field(u8,	copy_reason)
		__field(u32,	copy_bytes)
		__field(int,	user_idx)
		__field(u64,	ktime_ns)
	),

	TP_fast_assign(
		__entry->event		= event;
		__entry->fd_id		= fd_id;
		__entry->pid		= pid;
		__entry->seq		= seq;
		__entry->buf_idx	= buf_idx;
		__entry->backing	= backing;
		__entry->copy_reason	= copy_reason;
		__entry->copy_bytes	= copy_bytes;
		__entry->user_idx	= user_idx;
		__entry->ktime_ns	= ktime_ns;
	),

	TP_printk("event=%s fd_id=%d pid=%d seq=%u buf_idx=%d backing=%s copy_reason=%s copy_bytes=%u user_idx=%d ktime_ns=%llu",
		__print_symbolic(__entry->event, V4L2_SHARED_EVENT_NAMES),
		__entry->fd_id, __entry->pid, __entry->seq, __entry->buf_idx,
		__print_symbolic(__entry->backing, V4L2_SHARED_BACKING_NAMES),
		__print_symbolic(__entry->copy_reason, V4L2_SHARED_COPY_NAMES),
		__entry->copy_bytes, __entry->user_idx, __entry->ktime_ns)
);

/*
 * One record per control window, carrying the full controller state needed to
 * reproduce a capacity curve and the SASO summaries.
 *
 * d_hist is the observed off-window Ghost peak.  r_slot is that demand
 * bounded by the negotiated capacity; d_hold is the holder reservation.
 * raw_demand is the bounded total before confirmation; pi_target is the
 * maximum total demand across the latest three control rounds. c_before/c_after bracket
 * this window's actuation so churn is countable without differencing rows.
 * interval_ns is the controller's own observed period: it is scheduled from
 * kernel context and can be delayed under load, which is what explains a
 * settling time that grows with background pressure.
 */
TRACE_EVENT(v4l2_shared_control,

	TP_PROTO(const struct v4l2_shared_control_record *r),

	TP_ARGS(r),

	TP_STRUCT__entry(
		__field(u64,	window)
		__field(u64,	ktime_ns)
		__field(u64,	interval_ns)
		__field(int,	fd_id)
		__field(int,	pid)
		__field(int,	d_hist)
		__field(int,	d_hold)
		__field(int,	r_slot)
		__field(int,	raw_demand)
		__field(int,	pi_target)
		__field(int,	slot_full_misses)
		__field(int,	history_hits)
		__field(int,	c_before)
		__field(int,	c_after)
		__field(int,	used)
		__field(int,	safety)
		__field(int,	error_x1000)
		__field(int,	integral_x1000)
		__field(int,	step)
		__field(u8,	control_clock)
	),

	TP_fast_assign(
		__entry->window		= r->window;
		__entry->ktime_ns	= r->ktime_ns;
		__entry->interval_ns	= r->interval_ns;
		__entry->fd_id		= r->fd_id;
		__entry->pid		= r->pid;
		__entry->d_hist		= r->d_hist;
		__entry->d_hold		= r->d_hold;
		__entry->r_slot		= r->r_slot;
		__entry->raw_demand	= r->raw_demand;
		__entry->pi_target	= r->pi_target;
		__entry->slot_full_misses = r->slot_full_misses;
		__entry->history_hits = r->history_hits;
		__entry->c_before	= r->c_before;
		__entry->c_after	= r->c_after;
		__entry->used		= r->used;
		__entry->safety		= r->safety;
		__entry->error_x1000	= r->error_x1000;
		__entry->integral_x1000	= r->integral_x1000;
		__entry->step		= r->step;
		__entry->control_clock	= r->control_clock;
	),

	TP_printk("fd_id=%d pid=%d window=%llu d_hist=%d d_hold=%d r_slot=%d raw_demand=%d pi_target=%d slot_full_misses=%d history_hits=%d c_before=%d c_after=%d used=%d safety=%d error_x1000=%d integral_x1000=%d step=%d control_clock=%u interval_ns=%llu ktime_ns=%llu",
		__entry->fd_id, __entry->pid, __entry->window,
		__entry->d_hist, __entry->d_hold, __entry->r_slot,
		__entry->raw_demand, __entry->pi_target,
		__entry->slot_full_misses, __entry->history_hits,
		__entry->c_before, __entry->c_after, __entry->used,
		__entry->safety, __entry->error_x1000, __entry->integral_x1000,
		__entry->step, __entry->control_clock,
		__entry->interval_ns, __entry->ktime_ns)
);

#endif /* _TRACE_V4L2_SHARED_H */

/* This part must be outside protection */
#include <trace/define_trace.h>
