// SPDX-License-Identifier: GPL-2.0
#include <linux/errno.h>
#include <linux/string.h>
#include <linux/version.h>
#include <media/videobuf2-core.h>
#include <media/videobuf2-v4l2.h>

/* put_unaligned_le*() moved from asm/ to linux/ in 6.12. */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
#include <linux/unaligned.h>
#else
#include <asm/unaligned.h>
#endif

#include "v4l2-shared-stamp.h"

static u32 shared_v4l2_stamp_checksum(u64 ktime_ns, u32 seq)
{
	u32 sum = (u32)(ktime_ns & 0xffffffffU) ^ (u32)(ktime_ns >> 32) ^ seq ^
		  SHARED_V4L2_STAMP_CSUM_K1 ^ SHARED_V4L2_STAMP_CSUM_K2;

	return ~sum;
}

int shared_v4l2_stamp_write_mode(struct vb2_buffer *vb, unsigned int mode)
{
	struct vb2_v4l2_buffer *vbuf;
	unsigned long used;
	unsigned long size;
	u8 *vaddr;
	u64 ktime_ns;
	u32 seq;
	const char *magic = SHARED_V4L2_STAMP_MAGIC;

	if (!vb)
		return -EINVAL;
	used = vb2_get_plane_payload(vb, 0);
	size = vb2_plane_size(vb, 0);
	if (mode == SHARED_V4L2_STAMP_YUYV_INBAND) {
		if (used != SHARED_V4L2_STAMP_YUYV_BYTES || used > size)
			return -EINVAL;
		used -= SHARED_V4L2_STAMP_SIZE;
		magic = SHARED_V4L2_STAMP_YUYV_MAGIC;
	} else if (mode == SHARED_V4L2_STAMP_APPEND) {
		if (used > size || SHARED_V4L2_STAMP_SIZE > size - used)
			return -ENOSPC;
	} else {
		return -EINVAL;
	}

	vaddr = vb2_plane_vaddr(vb, 0);
	if (!vaddr)
		return -EFAULT;

	vbuf = to_vb2_v4l2_buffer(vb);
	seq = vbuf->sequence;
	ktime_ns = ktime_get_ns();

	/* The driver payload length has no alignment guarantee. */
	memcpy(vaddr + used, magic,
	       SHARED_V4L2_STAMP_MAGIC_LEN);
	put_unaligned_le64(ktime_ns, vaddr + used + 8);
	put_unaligned_le32(seq, vaddr + used + 16);
	put_unaligned_le32(shared_v4l2_stamp_checksum(ktime_ns, seq),
			   vaddr + used + 20);
	vb2_set_plane_payload(vb, 0, used + SHARED_V4L2_STAMP_SIZE);
	return 0;
}

bool shared_v4l2_stamp_read(struct vb2_buffer *vb, u64 *ktime_ns)
{
	unsigned long used;
	const u8 *vaddr;
	const u8 *stamp;
	u64 stamped_ns;
	u32 stamped_seq;

	if (!vb || !ktime_ns)
		return false;
	used = vb2_get_plane_payload(vb, 0);
	if (used < SHARED_V4L2_STAMP_SIZE)
		return false;

	vaddr = vb2_plane_vaddr(vb, 0);
	if (!vaddr)
		return false;
	stamp = vaddr + used - SHARED_V4L2_STAMP_SIZE;
	if (memcmp(stamp, SHARED_V4L2_STAMP_MAGIC,
		   SHARED_V4L2_STAMP_MAGIC_LEN) &&
	    (used != SHARED_V4L2_STAMP_YUYV_BYTES ||
	     memcmp(stamp, SHARED_V4L2_STAMP_YUYV_MAGIC,
		    SHARED_V4L2_STAMP_MAGIC_LEN)))
		return false;

	stamped_ns = get_unaligned_le64(stamp + 8);
	stamped_seq = get_unaligned_le32(stamp + 16);
	if (get_unaligned_le32(stamp + 20) !=
	    shared_v4l2_stamp_checksum(stamped_ns, stamped_seq))
		return false;
	*ktime_ns = stamped_ns;
	return true;
}
