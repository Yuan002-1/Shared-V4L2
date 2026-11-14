/* SPDX-License-Identifier: GPL-2.0 */
#ifndef V4L2_SHARED_ADAPTER_H
#define V4L2_SHARED_ADAPTER_H

#include <linux/kconfig.h>
#include <linux/types.h>

struct vb2_buffer;
struct vb2_queue;
struct v4l2_buffer;
struct video_device;

#define V4L2_SHARED_CONTROL_CLOCK_DQ	0

/*
 * One control-window observation, passed by pointer to the v4l2_shared_control
 * tracepoint.  TRACE_EVENT cannot take this many scalar arguments (the BPF
 * argument-cast macros stop at twelve), and grouping them also keeps the
 * controller state a single object at the call site.
 */
struct v4l2_shared_control_record {
	u64 window;		/* control windows elapsed on this fd */
	/*
	 * Kernel monotonic clock at actuation.  Required, not merely useful: the
	 * ring buffer's own timestamp is per-CPU TSC, and the controller runs in
	 * consumer context while frames complete in interrupt context, so a
	 * control record and the frame events it must be aligned against are
	 * written from different CPUs.  Deriving a control timestamp from the
	 * ftrace prefix therefore misplaces the record by the inter-CPU skew,
	 * which is on the order of whole control windows and silently corrupts
	 * the capacity-versus-oracle comparison.
	 */
	u64 ktime_ns;
	u64 interval_ns;	/* observed period; the controller can be late */
	int fd_id;
	int pid;
	int d_hist;		/* off-window Ghost count peak */
	int d_hold;		/* holder reservation */
	int r_slot;		/* bounded off-window Ghost demand */
	int raw_demand;		/* bounded history plus holder demand this round */
	int pi_target;		/* maximum raw demand over the last three rounds */
	int slot_full_misses;	/* policy-full live evictions this window */
	int history_hits; /* private-history DQ returns this window */
	int c_before;		/* capacity entering this window */
	int c_after;		/* capacity after actuation */
	int used;		/* slots actually occupied */
	int safety;		/* safety-floor contribution */
	int error_x1000;
	int integral_x1000;
	int step;		/* requested signed delta; may differ from c_after-c_before */
	u8 control_clock;	/* V4L2_SHARED_CONTROL_CLOCK_* */
};

/* Error-only DQBUF diagnostic, enabled by its tracepoint rather than a policy. */
struct v4l2_shared_dq_retry_record {
	int fd_id;
	int owner_pid;
	int tgid;
	int pid;
	int retval;
	u32 reason;
	u32 queued;
	u32 fifo_depth;
	u32 head_valid;
	u32 head_seq;
	u32 skipped;
	u64 request_id;
	u64 ktime_ns;
};

typedef void (*v4l2_shared_adapter_vb2_done_cb)(struct vb2_buffer *vb);

void v4l2_shared_adapter_register_vb2_done_hook(
	v4l2_shared_adapter_vb2_done_cb cb);
void v4l2_shared_adapter_unregister_vb2_done_hook(
	v4l2_shared_adapter_vb2_done_cb cb);
void v4l2_shared_adapter_vb2_buffer_done(struct vb2_buffer *vb);

/*
 * Second, earlier vb2 completion hook, used only to write the frame-tail
 * completion stamp (protocol 6.1.1).  It is deliberately not the hook above:
 * that one runs after the buffer has entered done_list and after done_lock has
 * been dropped, at which point a vb2_dqbuf on another CPU may already have
 * handed the buffer to userspace.  A t0 written there could land in a frame the
 * application is already reading.
 */
typedef void (*v4l2_shared_adapter_vb2_prestamp_cb)(struct vb2_buffer *vb,
						unsigned int completion_state);

void v4l2_shared_adapter_register_vb2_prestamp_hook(
	v4l2_shared_adapter_vb2_prestamp_cb cb);
void v4l2_shared_adapter_unregister_vb2_prestamp_hook(
	v4l2_shared_adapter_vb2_prestamp_cb cb);
void v4l2_shared_adapter_vb2_prestamp(struct vb2_buffer *vb,
				    unsigned int completion_state);

/* Explicit queue cancellation scope, independent of q->streaming/vb->state. */
typedef void (*v4l2_shared_adapter_vb2_cancel_cb)(struct vb2_queue *queue,
					      bool begin);

void v4l2_shared_adapter_register_vb2_cancel_hook(
	v4l2_shared_adapter_vb2_cancel_cb cb);
void v4l2_shared_adapter_unregister_vb2_cancel_hook(
	v4l2_shared_adapter_vb2_cancel_cb cb);
void v4l2_shared_adapter_vb2_cancel(struct vb2_queue *queue, bool begin);

#if IS_ENABLED(CONFIG_VIDEO_DEV)
/* Driver-owned nonblocking vb2 operations.  The driver keeps its private
 * queue lock private: each callback tries that lock and returns -EBUSY on
 * contention, without waiting for a STREAMOFF which may drain this work.
 */
struct v4l2_shared_source_ops {
	int (*try_dqbuf)(void *private, struct v4l2_buffer *buffer);
	int (*try_qbuf)(void *private, struct v4l2_buffer *buffer);
};

bool v4l2_shared_adapter_source_work_begin(struct video_device *vdev,
					 struct vb2_queue *queue,
					 const struct v4l2_shared_source_ops *ops,
					 void *private);
void v4l2_shared_adapter_source_work_end(struct video_device *vdev,
				       struct vb2_queue *queue);
void v4l2_shared_adapter_bind_capture_queue(struct video_device *vdev,
					  struct vb2_queue *queue);
int v4l2_shared_adapter_try_attach(struct video_device *vdev);
void v4l2_shared_adapter_detach(struct video_device *vdev);
#else
static inline int v4l2_shared_adapter_try_attach(struct video_device *vdev)
{
	return 0;
}

static inline void v4l2_shared_adapter_detach(struct video_device *vdev)
{
}
#endif

#endif /* V4L2_SHARED_ADAPTER_H */
