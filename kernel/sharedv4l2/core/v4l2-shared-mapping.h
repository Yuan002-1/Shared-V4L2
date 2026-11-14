/* SPDX-License-Identifier: GPL-2.0 */
#ifndef V4L2_SHARED_MAPPING_H
#define V4L2_SHARED_MAPPING_H

#include <linux/mutex.h>
#include <linux/atomic.h>
#include <linux/types.h>

struct vm_area_struct;

#define SHARED_V4L2_MAPPING_MAX_ENTRIES 32

struct shared_v4l2_mapping_set {
	struct vm_area_struct *vmas[SHARED_V4L2_MAPPING_MAX_ENTRIES];
	u64 generation[SHARED_V4L2_MAPPING_MAX_ENTRIES];
	int hw_idx[SHARED_V4L2_MAPPING_MAX_ENTRIES];
	struct mutex lock;
	void *owner;
	void (*owner_get)(void *owner);
	void (*owner_put)(void *owner);
	int count;
	int hw_count;
	size_t frame_size;
	/* Actual lazy neutral pages; virtual reservations are not allocations. */
	atomic_long_t neutral_pages;
};

void shared_v4l2_mapping_init(struct shared_v4l2_mapping_set *set,
			      void *owner,
			      void (*owner_get)(void *owner),
			      void (*owner_put)(void *owner));
void shared_v4l2_mapping_destroy(struct shared_v4l2_mapping_set *set);
int shared_v4l2_mapping_configure(struct shared_v4l2_mapping_set *set,
				 int count, int hw_count, size_t frame_bytes);
size_t shared_v4l2_mapping_frame_size(struct shared_v4l2_mapping_set *set);
int shared_v4l2_mapping_hardware_count(struct shared_v4l2_mapping_set *set);
bool shared_v4l2_mapping_is_synthetic(struct shared_v4l2_mapping_set *set,
				    int idx);
bool shared_v4l2_mapping_has_any(struct shared_v4l2_mapping_set *set);
bool shared_v4l2_mapping_is_tracked(struct shared_v4l2_mapping_set *set,
				    int idx);
int shared_v4l2_mapping_wrap(struct shared_v4l2_mapping_set *set,
			     struct vm_area_struct *vma, int idx,
			     int initial_hw_idx);
int shared_v4l2_mapping_map_neutral(struct shared_v4l2_mapping_set *set,
				    struct vm_area_struct *vma, int idx);
/* Success means no PTE in a tracked VMA still refers to its old backing. */
int shared_v4l2_mapping_unbind(struct shared_v4l2_mapping_set *set, int idx);
int shared_v4l2_mapping_remap_shadow(struct shared_v4l2_mapping_set *set,
				     int idx, void *shadow, size_t size);
int shared_v4l2_mapping_remap_hw(struct shared_v4l2_mapping_set *set,
				 int idx, void *kaddr, int hw_idx,
				 size_t size);
void shared_v4l2_mapping_invalidate_hw(struct shared_v4l2_mapping_set *set);

#endif /* V4L2_SHARED_MAPPING_H */
