// SPDX-License-Identifier: GPL-2.0
/* Per-consumer VMA tracking, lazy neutral pages and backing remaps. */

#include <linux/mm.h>
#include <linux/refcount.h>
#include <linux/sched/mm.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/xarray.h>

#include "v4l2-shared-mapping.h"

struct shared_v4l2_mapping_ctx {
	struct shared_v4l2_mapping_set *set;
	int idx;
	const struct vm_operations_struct *orig_ops;
	struct vm_operations_struct wrapped_ops;
	refcount_t refs;
	/* These references belong to the context, in addition to PTE refs. */
	struct xarray neutral_pages;
	bool neutral;
	void *backing;
	size_t backing_size;
};

struct mapping_locked_vma {
	struct vm_area_struct *vma;
	struct mm_struct *mm;
	struct shared_v4l2_mapping_ctx *ctx;
	bool installing;
};

static struct shared_v4l2_mapping_ctx *mapping_ctx(struct vm_area_struct *vma)
{
	return container_of(vma->vm_ops, struct shared_v4l2_mapping_ctx,
			    wrapped_ops);
}

static void mapping_free_neutral_pages(struct shared_v4l2_mapping_ctx *ctx)
{
	struct page *page;
	unsigned long index;

	xa_for_each(&ctx->neutral_pages, index, page) {
		put_page(page);
		atomic_long_dec(&ctx->set->neutral_pages);
	}
	xa_destroy(&ctx->neutral_pages);
}

void shared_v4l2_mapping_init(struct shared_v4l2_mapping_set *set,
			      void *owner,
			      void (*owner_get)(void *owner),
			      void (*owner_put)(void *owner))
{
	int i;

	memset(set, 0, sizeof(*set));
	mutex_init(&set->lock);
	atomic_long_set(&set->neutral_pages, 0);
	set->owner = owner;
	set->owner_get = owner_get;
	set->owner_put = owner_put;
	for (i = 0; i < SHARED_V4L2_MAPPING_MAX_ENTRIES; i++)
		set->hw_idx[i] = -1;
}

void shared_v4l2_mapping_destroy(struct shared_v4l2_mapping_set *set)
{
	/* Each live VMA owns a reference to the containing adapter. */
	if (!set)
		return;
	set->count = 0;
	set->hw_count = 0;
	set->frame_size = 0;
}

int shared_v4l2_mapping_configure(struct shared_v4l2_mapping_set *set,
				 int count, int hw_count, size_t frame_bytes)
{
	int i;

	if (!set || count < 0 || count > SHARED_V4L2_MAPPING_MAX_ENTRIES ||
	    hw_count < 0 || hw_count > count ||
	    (count && (!frame_bytes ||
		       frame_bytes > SIZE_MAX - (PAGE_SIZE - 1))))
		return -EINVAL;
	mutex_lock(&set->lock);
	for (i = 0; i < SHARED_V4L2_MAPPING_MAX_ENTRIES; i++) {
		if (set->vmas[i]) {
			mutex_unlock(&set->lock);
			return -EBUSY;
		}
	}
	set->count = count;
	set->hw_count = count ? hw_count : 0;
	set->frame_size = count ? frame_bytes : 0;
	for (i = 0; i < SHARED_V4L2_MAPPING_MAX_ENTRIES; i++)
		set->hw_idx[i] = -1;
	mutex_unlock(&set->lock);
	return 0;
}

size_t shared_v4l2_mapping_frame_size(struct shared_v4l2_mapping_set *set)
{
	return set ? READ_ONCE(set->frame_size) : 0;
}

int shared_v4l2_mapping_hardware_count(struct shared_v4l2_mapping_set *set)
{
	return set ? READ_ONCE(set->hw_count) : 0;
}

bool shared_v4l2_mapping_is_synthetic(struct shared_v4l2_mapping_set *set,
				    int idx)
{
	return set && idx >= 0 && idx >= READ_ONCE(set->hw_count) &&
		idx < READ_ONCE(set->count);
}

bool shared_v4l2_mapping_has_any(struct shared_v4l2_mapping_set *set)
{
	bool mapped = false;
	int i;

	if (!set)
		return false;
	mutex_lock(&set->lock);
	for (i = 0; i < SHARED_V4L2_MAPPING_MAX_ENTRIES; i++) {
		if (set->vmas[i]) {
			mapped = true;
			break;
		}
	}
	mutex_unlock(&set->lock);
	return mapped;
}

bool shared_v4l2_mapping_is_tracked(struct shared_v4l2_mapping_set *set,
				    int idx)
{
	if (!set || idx < 0 || idx >= SHARED_V4L2_MAPPING_MAX_ENTRIES)
		return false;
	return READ_ONCE(set->vmas[idx]) != NULL;
}

/*
 * On success, a non-NULL vma means mmap_write_lock and set->lock are held.
 * An absent VMA, or an unchanged hardware mapping, needs no PTE operation.
 * Never wait for mmap_lock with set->lock held: vm_close takes that lock.
 */
static int mapping_lock_vma(struct shared_v4l2_mapping_set *set, int idx,
			    int cached_hw_idx, size_t size, bool installing,
			    void *backing,
			    struct mapping_locked_vma *locked)
{
	struct vm_area_struct *vma;
	struct mm_struct *mm;
	u64 generation;

	memset(locked, 0, sizeof(*locked));
	mutex_lock(&set->lock);
	vma = set->vmas[idx];
	if (!vma) {
		mutex_unlock(&set->lock);
		return 0;
	}
	if (size && vma->vm_end - vma->vm_start > PAGE_ALIGN(size)) {
		mutex_unlock(&set->lock);
		return -EINVAL;
	}
	if (cached_hw_idx >= 0 && set->hw_idx[idx] == cached_hw_idx) {
		struct shared_v4l2_mapping_ctx *ctx = mapping_ctx(vma);

		/* Also make an initial vb2 mapping recoverable after a fault. */
		ctx->backing = backing;
		ctx->backing_size = size;
		ctx->neutral = false;
		mutex_unlock(&set->lock);
		return 0;
	}
	mm = vma->vm_mm;
	generation = set->generation[idx];
	if (installing) {
		/* Do not install new PTEs after exit_mmap's first unmap pass. */
		if (!mmget_not_zero(mm)) {
			mutex_unlock(&set->lock);
			return -ESRCH;
		}
	} else {
		/* Revocation may safely finish while exit_mmap tears down an mm. */
		mmgrab(mm);
	}
	mutex_unlock(&set->lock);

	mmap_write_lock(mm);
	mutex_lock(&set->lock);
	if (set->vmas[idx] != vma || set->generation[idx] != generation) {
		mutex_unlock(&set->lock);
		mmap_write_unlock(mm);
		if (installing)
			mmput(mm);
		else
			mmdrop(mm);
		/*
		 * Splitting and moving managed VMAs is forbidden. A different
		 * identity therefore means the complete old VMA was unmapped:
		 * its old backing is already revoked. Do not touch a new mmap.
		 * Installing data, in contrast, must retry against that VMA.
		 */
		return installing ? -EAGAIN : 0;
	}
	locked->vma = vma;
	locked->mm = mm;
	locked->ctx = mapping_ctx(vma);
	locked->installing = installing;
	return 0;
}

static void mapping_unlock_vma(struct shared_v4l2_mapping_set *set,
			       struct mapping_locked_vma *locked)
{
	mutex_unlock(&set->lock);
	mmap_write_unlock(locked->mm);
	if (locked->installing)
		mmput(locked->mm);
	else
		mmdrop(locked->mm);
}

/* Caller holds mmap_write_lock and set->lock. */
static void mapping_clear_locked(struct shared_v4l2_mapping_set *set,
				 int idx, struct mapping_locked_vma *locked)
{
	struct vm_area_struct *vma = locked->vma;
	struct shared_v4l2_mapping_ctx *ctx = locked->ctx;

	zap_page_range_single(vma, vma->vm_start,
			      vma->vm_end - vma->vm_start, NULL);
	ctx->backing = NULL;
	ctx->backing_size = 0;
	ctx->neutral = true;
	set->hw_idx[idx] = -1;
	/* zap has released PTE refs and invalidated the old translations. */
	mapping_free_neutral_pages(ctx);
}

int shared_v4l2_mapping_unbind(struct shared_v4l2_mapping_set *set, int idx)
{
	struct mapping_locked_vma locked;
	int ret;

	if (!set || idx < 0 || idx >= SHARED_V4L2_MAPPING_MAX_ENTRIES)
		return -EINVAL;
	ret = mapping_lock_vma(set, idx, -1, 0, false, NULL, &locked);
	if (ret || !locked.vma)
		return ret;
	mapping_clear_locked(set, idx, &locked);
	mapping_unlock_vma(set, &locked);
	return 0;
}

static int mapping_remap(struct shared_v4l2_mapping_set *set, int idx,
			 void *backing, size_t size, int hw_idx)
{
	struct mapping_locked_vma locked;
	unsigned long offset, usize;
	int ret;

	if (!set || idx < 0 || idx >= SHARED_V4L2_MAPPING_MAX_ENTRIES ||
	    !backing || !PAGE_ALIGNED(backing) || !size ||
	    size > SIZE_MAX - (PAGE_SIZE - 1))
		return -EINVAL;
	ret = mapping_lock_vma(set, idx, hw_idx, size, true, backing, &locked);
	if (ret || !locked.vma)
		return ret;
	usize = locked.vma->vm_end - locked.vma->vm_start;
	mapping_clear_locked(set, idx, &locked);
	/* All supported capture and private backing has struct page storage. */
	for (offset = 0; offset < usize; offset += PAGE_SIZE) {
		struct page *page = vmalloc_to_page(backing + offset);

		if (!page) {
			ret = -EFAULT;
			goto rollback;
		}
		ret = vm_insert_page(locked.vma,
				     locked.vma->vm_start + offset, page);
		if (ret)
			goto rollback;
	}
	locked.ctx->backing = backing;
	locked.ctx->backing_size = size;
	locked.ctx->neutral = false;
	set->hw_idx[idx] = hw_idx;
	mapping_unlock_vma(set, &locked);
	return 0;

rollback:
	/* The caller must not inherit a partly installed, unowned backing. */
	mapping_clear_locked(set, idx, &locked);
	mapping_unlock_vma(set, &locked);
	return ret;
}

int shared_v4l2_mapping_remap_shadow(struct shared_v4l2_mapping_set *set,
				     int idx, void *shadow, size_t size)
{
	return mapping_remap(set, idx, shadow, size, -1);
}

int shared_v4l2_mapping_remap_hw(struct shared_v4l2_mapping_set *set,
				 int idx, void *kaddr, int hw_idx,
				 size_t size)
{
	if (hw_idx < 0)
		return -EINVAL;
	return mapping_remap(set, idx, kaddr, size, hw_idx);
}

void shared_v4l2_mapping_invalidate_hw(struct shared_v4l2_mapping_set *set)
{
	int i;

	if (!set)
		return;
	mutex_lock(&set->lock);
	for (i = 0; i < SHARED_V4L2_MAPPING_MAX_ENTRIES; i++)
		set->hw_idx[i] = -1;
	mutex_unlock(&set->lock);
}

static vm_fault_t mapping_vm_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct shared_v4l2_mapping_ctx *ctx = mapping_ctx(vma);
	struct shared_v4l2_mapping_set *set = ctx->set;
	unsigned long offset = vmf->address - vma->vm_start;
	unsigned long index = offset >> PAGE_SHIFT;
	struct page *page;
	vm_fault_t ret;

	/* The core MM checks access permissions; insertion keeps vm_page_prot. */
	mutex_lock(&set->lock);
	if (set->vmas[ctx->idx] != vma ||
	    offset >= vma->vm_end - vma->vm_start) {
		ret = VM_FAULT_SIGBUS;
		goto out;
	}
	if (!ctx->neutral) {
		if (!ctx->backing) {
			const struct vm_operations_struct *orig_ops = ctx->orig_ops;

			mutex_unlock(&set->lock);
			return orig_ops && orig_ops->fault ?
				orig_ops->fault(vmf) : VM_FAULT_SIGBUS;
		}
		if (offset >= PAGE_ALIGN(ctx->backing_size)) {
			ret = VM_FAULT_SIGBUS;
			goto out;
		}
		page = vmalloc_to_page(ctx->backing + offset);
		if (!page) {
			ret = VM_FAULT_SIGBUS;
			goto out;
		}
	} else {
		page = xa_load(&ctx->neutral_pages, index);
		if (!page) {
			void *entry;

			page = alloc_page(GFP_KERNEL | __GFP_ZERO);
			if (!page) {
				ret = VM_FAULT_OOM;
				goto out;
			}
			entry = xa_store(&ctx->neutral_pages, index, page, GFP_KERNEL);
			if (xa_is_err(entry)) {
				put_page(page);
				ret = VM_FAULT_OOM;
				goto out;
			}
			atomic_long_inc(&set->neutral_pages);
		}
	}
	ret = vmf_insert_page(vma, vmf->address, page);
out:
	mutex_unlock(&set->lock);
	return ret;
}

/* One full VMA per index is required for complete, atomic backing revocation. */
static int mapping_vm_may_split(struct vm_area_struct *vma, unsigned long addr)
{
	return -EINVAL;
}

static int mapping_vm_mremap(struct vm_area_struct *vma)
{
	return -EINVAL;
}

static void mapping_vm_open(struct vm_area_struct *vma)
{
	struct shared_v4l2_mapping_ctx *ctx = mapping_ctx(vma);

	refcount_inc(&ctx->refs);
	ctx->set->owner_get(ctx->set->owner);
	if (ctx->orig_ops && ctx->orig_ops->open) {
		vma->vm_ops = ctx->orig_ops;
		ctx->orig_ops->open(vma);
		vma->vm_ops = &ctx->wrapped_ops;
	}
}

static void mapping_vm_close(struct vm_area_struct *vma)
{
	struct shared_v4l2_mapping_ctx *ctx = mapping_ctx(vma);
	struct shared_v4l2_mapping_set *set = ctx->set;

	mutex_lock(&set->lock);
	if (set->vmas[ctx->idx] == vma) {
		set->vmas[ctx->idx] = NULL;
		set->generation[ctx->idx]++;
		set->hw_idx[ctx->idx] = -1;
	}
	mutex_unlock(&set->lock);
	if (ctx->orig_ops && ctx->orig_ops->close) {
		vma->vm_ops = ctx->orig_ops;
		ctx->orig_ops->close(vma);
	} else {
		vma->vm_ops = NULL;
	}
	if (refcount_dec_and_test(&ctx->refs)) {
		mapping_free_neutral_pages(ctx);
		kfree(ctx);
	}
	set->owner_put(set->owner);
}

int shared_v4l2_mapping_wrap(struct shared_v4l2_mapping_set *set,
			     struct vm_area_struct *vma, int idx,
			     int initial_hw_idx)
{
	struct shared_v4l2_mapping_ctx *ctx;
	int ret;

	if (!set || !vma || idx < 0 ||
	    idx >= SHARED_V4L2_MAPPING_MAX_ENTRIES || !set->owner_get ||
	    !set->owner_put || initial_hw_idx < -1 ||
	    !(vma->vm_flags & VM_SHARED) ||
	    (vma->vm_flags & VM_PFNMAP))
		return -EINVAL;
	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	ctx->set = set;
	ctx->idx = idx;
	ctx->orig_ops = vma->vm_ops;
	if (ctx->orig_ops)
		ctx->wrapped_ops = *ctx->orig_ops;
	ctx->wrapped_ops.open = mapping_vm_open;
	ctx->wrapped_ops.close = mapping_vm_close;
	ctx->wrapped_ops.fault = mapping_vm_fault;
	ctx->wrapped_ops.may_split = mapping_vm_may_split;
	ctx->wrapped_ops.mremap = mapping_vm_mremap;
	/* No map_pages: custom faults use the mmap_lock, not a VMA-only lock. */
	ctx->wrapped_ops.map_pages = NULL;
	xa_init(&ctx->neutral_pages);
	ctx->neutral = initial_hw_idx < 0;
	refcount_set(&ctx->refs, 1);
	mutex_lock(&set->lock);
	/* Serialize publication against REQBUFS reconfiguration. */
	if (idx >= set->count || !set->frame_size ||
	    vma->vm_end - vma->vm_start != PAGE_ALIGN(set->frame_size) ||
	    (initial_hw_idx >= 0 &&
	     (idx >= set->hw_count || initial_hw_idx >= set->hw_count)) ||
	    (initial_hw_idx < 0 && idx < set->hw_count)) {
		ret = -EINVAL;
		goto fail_locked;
	}
	if (set->vmas[idx]) {
		ret = -EBUSY;
		goto fail_locked;
	}
	set->owner_get(set->owner);
	vm_flags_set(vma, VM_DONTCOPY | VM_DONTEXPAND | VM_DONTDUMP | VM_MIXEDMAP);
	vma->vm_ops = &ctx->wrapped_ops;
	set->vmas[idx] = vma;
	set->generation[idx]++;
	set->hw_idx[idx] = initial_hw_idx;
	mutex_unlock(&set->lock);
	return 0;

fail_locked:
	mutex_unlock(&set->lock);
	kfree(ctx);
	return ret;
}

int shared_v4l2_mapping_map_neutral(struct shared_v4l2_mapping_set *set,
				    struct vm_area_struct *vma, int idx)
{
	size_t frame_size;

	if (!set || !vma || !shared_v4l2_mapping_is_synthetic(set, idx))
		return -EINVAL;
	frame_size = shared_v4l2_mapping_frame_size(set);
	if (!frame_size || vma->vm_end - vma->vm_start != PAGE_ALIGN(frame_size))
		return -EINVAL;
	return shared_v4l2_mapping_wrap(set, vma, idx, -1);
}
