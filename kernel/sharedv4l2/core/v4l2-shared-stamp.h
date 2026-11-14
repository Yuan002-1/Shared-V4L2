/* SPDX-License-Identifier: GPL-2.0 */
#ifndef V4L2_SHARED_STAMP_H
#define V4L2_SHARED_STAMP_H

#include <linux/types.h>

struct vb2_buffer;

#define SHARED_V4L2_STAMP_SIZE		24
#define SHARED_V4L2_STAMP_MAGIC		"V4L2STMP"
#define SHARED_V4L2_STAMP_YUYV_MAGIC	"V4L2YUV1"
#define SHARED_V4L2_STAMP_APPEND		0
#define SHARED_V4L2_STAMP_YUYV_INBAND	1
#define SHARED_V4L2_STAMP_YUYV_BYTES	614400
#define SHARED_V4L2_STAMP_MAGIC_LEN	8
#define SHARED_V4L2_STAMP_CSUM_K1	0x324C3456u
#define SHARED_V4L2_STAMP_CSUM_K2	0x504D5453u

int shared_v4l2_stamp_write_mode(struct vb2_buffer *vb, unsigned int mode);
bool shared_v4l2_stamp_read(struct vb2_buffer *vb, u64 *ktime_ns);

#endif /* V4L2_SHARED_STAMP_H */
