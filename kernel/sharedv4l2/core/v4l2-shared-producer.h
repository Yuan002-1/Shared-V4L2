/* SPDX-License-Identifier: GPL-2.0 */
#ifndef V4L2_SHARED_PRODUCER_H
#define V4L2_SHARED_PRODUCER_H

#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/types.h>
#include <linux/videodev2.h>
#include <media/v4l2-dev.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-shared-adapter.h>
#include <media/videobuf2-core.h>

struct shared_v4l2_producer_config {
	struct video_device *vdev;
	const struct v4l2_ioctl_ops *ioctl_ops;
	struct mutex *stream_mutex;
	atomic_t *streaming_count;
	atomic_t *consumer_stream_count;
	int *buffer_count;
	bool *bypass;
	bool *stamp_enabled;
	unsigned int *stamp_mode;
	bool *fixed_private_copy;
	bool *verbose;
	bool *route_trace;
	struct v4l2_format *format;
	bool *format_valid;
	struct v4l2_streamparm *parm;
	bool *parm_valid;
};

struct shared_v4l2_producer_ops {
	void *owner;
	void (*admit_all)(void *owner, u32 seq);
	void (*wake_consumers)(void *owner, bool frame_completion, u32 seq);
	void (*pre_eviction)(void *owner, const struct v4l2_buffer *meta,
			     const void *data, size_t size, bool headroom_pressure);
	void (*fixed_publish_all)(void *owner, const struct v4l2_buffer *meta,
				  const void *data, size_t size);
};

void shared_v4l2_producer_init(
				const struct shared_v4l2_producer_config *config,
				const struct shared_v4l2_producer_ops *ops);
/* Exposed vb2 driver lock, or NULL for internally locked drivers such as UVC. */
struct mutex *shared_v4l2_producer_queue_lock(void);
/* The adapter holds the exposed queue lock and its session mutex for exit. */
void shared_v4l2_producer_exit(void);
/* Driver-provided binding, never inferred from an arriving completion. */
int shared_v4l2_producer_bind_capture_queue(struct video_device *vdev,
					 struct vb2_queue *queue);

/* The adapter keeps its session mutex from successful begin through end.
 * Only the owning source task may defer completion work during this scope.
 */
bool shared_v4l2_producer_source_work_begin(struct video_device *vdev,
					  struct vb2_queue *queue,
					  const struct v4l2_shared_source_ops *ops,
					  void *private);
bool shared_v4l2_producer_source_work_end(struct video_device *vdev,
					struct vb2_queue *queue);
/* Separate symbol for measurement; returns the number actually dequeued. */
int shared_v4l2_producer_inline_drain(void);

void shared_v4l2_producer_prepare_internal_open(void);
bool shared_v4l2_producer_consume_internal_open(struct video_device *vdev);
void shared_v4l2_producer_cancel_internal_open(void);
bool shared_v4l2_producer_started(void);

/* Caller holds the exposed queue lock, if any, then the adapter session mutex.
 * Returns zero only once the current attached device's producer is streaming.
 */
int shared_v4l2_producer_startup_locked(struct v4l2_format *hint_fmt);
void shared_v4l2_producer_shutdown_locked(void);
void shared_v4l2_producer_holder_put(int index);
void shared_v4l2_producer_evict_to_target(void);

void shared_v4l2_producer_vb2_cancel(struct vb2_queue *queue, bool begin);
void shared_v4l2_producer_vb2_prestamp(struct vb2_buffer *vb,
				    unsigned int completion_state);
void shared_v4l2_producer_vb2_done(struct vb2_buffer *vb);

#endif /* V4L2_SHARED_PRODUCER_H */
