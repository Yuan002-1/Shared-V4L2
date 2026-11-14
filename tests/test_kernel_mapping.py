#!/usr/bin/env python3
"""Run production mapping C against a serial userspace MM shim.

This is an engineering regression, not an experiment or a real MM/concurrency
test. The shim models page ownership, VMA PTE contents, allocation failures and
mapping failures. It cannot validate Linux fault locking, real TLB invalidation,
VMA splitting, or capture-device integration; those need kernel/device checks.
"""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


CORE = Path(__file__).resolve().parents[1] / "kernel/sharedv4l2/core"
COMPAT = r"""
#pragma once
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <limits.h>

typedef uint64_t u64;
typedef uint32_t u32;
typedef struct { long value; } atomic_long_t;
static inline void atomic_long_set(atomic_long_t *a, long value) { a->value = value; }
static inline long atomic_long_read(const atomic_long_t *a) { return a->value; }
static inline void atomic_long_inc(atomic_long_t *a) { a->value++; }
static inline void atomic_long_dec(atomic_long_t *a) { a->value--; }
typedef unsigned int vm_fault_t;
typedef unsigned int gfp_t;
typedef unsigned long pgoff_t;
typedef unsigned long pgprot_t;
typedef unsigned long vm_flags_t;
#define PAGE_SIZE 4096UL
#define PAGE_SHIFT 12
#define PAGE_MASK (~(PAGE_SIZE - 1))
#define PAGE_ALIGN(n) (((n) + PAGE_SIZE - 1) & PAGE_MASK)
#define PAGE_ALIGNED(p) (!((uintptr_t)(p) & (PAGE_SIZE - 1)))
#define GFP_KERNEL 1U
#define __GFP_ZERO 2U
#define VM_DONTCOPY (1UL << 0)
#define VM_DONTEXPAND (1UL << 1)
#define VM_DONTDUMP (1UL << 2)
#define VM_PFNMAP (1UL << 3)
#define VM_MIXEDMAP (1UL << 4)
#define VM_IO (1UL << 5)
#define VM_SHARED (1UL << 6)
#define VM_WRITE (1UL << 7)
#define VM_FAULT_NOPAGE 0x100
#define VM_FAULT_OOM 0x001
#define VM_FAULT_SIGBUS 0x002
#define VM_FAULT_RETRY 0x400
#define VM_FAULT_ERROR (VM_FAULT_OOM | VM_FAULT_SIGBUS)
#define FAULT_FLAG_WRITE 1U
#define FAULT_FLAG_VMA_LOCK 2U
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x,v) ((x) = (v))
#define min(a,b) ((a) < (b) ? (a) : (b))
#define max(a,b) ((a) > (b) ? (a) : (b))
#define min_t(t,a,b) min((t)(a), (t)(b))
#define max_t(t,a,b) max((t)(a), (t)(b))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define container_of(ptr,type,member) ((type *)((char *)(ptr) - offsetof(type, member)))
#define WARN_ON(x) (!!(x))
#define ERR_PTR(e) ((void *)(intptr_t)(e))
#define PTR_ERR(p) ((long)(intptr_t)(p))
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)

struct mutex { int held; };
static inline void mutex_init(struct mutex *m) { m->held = 0; }
static inline void mutex_lock(struct mutex *m) { assert(!m->held); m->held = 1; }
static inline void mutex_unlock(struct mutex *m) { assert(m->held); m->held = 0; }
typedef struct { int refs; } refcount_t;
static inline void refcount_set(refcount_t *r, int n) { r->refs = n; }
static inline void refcount_inc(refcount_t *r) { assert(r->refs > 0); r->refs++; }
static inline bool refcount_dec_and_test(refcount_t *r)
{ assert(r->refs > 0); return --r->refs == 0; }

enum { TEST_MAX_PAGES = 2048, TEST_MAX_REGIONS = 32, TEST_VMA_PAGES = 1024 };
struct page {
    unsigned char *data;
    int refs;
    bool owned, live;
};
struct test_region { void *data; size_t size; struct page **pages; };
static struct page *test_pages[TEST_MAX_PAGES];
static size_t test_page_count;
static struct test_region test_regions[TEST_MAX_REGIONS];
static size_t test_live_neutral, test_alloc_calls, test_vmalloc_bytes;
static int test_fail_alloc_page, test_fail_xa_store;
static int test_metadata_live;
static int test_insert_calls, test_fail_insert_at, test_zap_calls, test_mm_locks;

static inline void *kzalloc(size_t n, gfp_t flags)
{ (void)flags; void *p = calloc(1, n); if (p) test_metadata_live++; return p; }
static inline void kfree(void *p)
{ if (p) { assert(test_metadata_live > 0); test_metadata_live--; free(p); } }
static struct page *test_new_page(unsigned char *data, bool owned)
{
    assert(test_page_count < TEST_MAX_PAGES);
    struct page *p = calloc(1, sizeof(*p));
    assert(p); p->data = data; p->refs = 1; p->live = true; p->owned = owned;
    test_pages[test_page_count++] = p;
    if (owned) test_live_neutral++;
    return p;
}
static inline struct page *alloc_page(gfp_t flags)
{
    test_alloc_calls++;
    if (test_fail_alloc_page) { test_fail_alloc_page--; return NULL; }
    unsigned char *data = malloc(PAGE_SIZE); assert(data);
    memset(data, (flags & __GFP_ZERO) ? 0 : 0xa5, PAGE_SIZE);
    return test_new_page(data, true);
}
static inline void get_page(struct page *p)
{ assert(p && p->live && p->refs > 0); p->refs++; }
static inline void put_page(struct page *p)
{
    assert(p && p->live && p->refs > 0);
    if (--p->refs) return;
    p->live = false;
    if (p->owned) { assert(test_live_neutral); test_live_neutral--; free(p->data); }
}
static inline void __free_page(struct page *p) { put_page(p); }
static inline void *page_address(struct page *p) { assert(p->live); return p->data; }
static void *test_backing(size_t size, unsigned char value)
{
    for (size_t i = 0; i < TEST_MAX_REGIONS; i++) {
        struct test_region *r = &test_regions[i];
        if (r->data) continue;
        r->size = PAGE_ALIGN(size);
        r->data = aligned_alloc(PAGE_SIZE, r->size); assert(r->data);
        memset(r->data, value, r->size);
        r->pages = calloc(r->size / PAGE_SIZE, sizeof(*r->pages)); assert(r->pages);
        for (size_t j = 0; j < r->size / PAGE_SIZE; j++)
            r->pages[j] = test_new_page((unsigned char *)r->data + j * PAGE_SIZE, false);
        return r->data;
    }
    abort();
}
static void test_free_backing(void *data)
{
    for (size_t i = 0; i < TEST_MAX_REGIONS; i++) {
        struct test_region *r = &test_regions[i];
        if (r->data != data) continue;
        for (size_t j = 0; j < r->size / PAGE_SIZE; j++) {
            /* No VMA may still reference storage being released. */
            assert(r->pages[j]->refs == 1); put_page(r->pages[j]);
        }
        free(r->data); free(r->pages); memset(r, 0, sizeof(*r)); return;
    }
    abort();
}
static inline void *vmalloc_user(size_t n)
{ test_vmalloc_bytes += PAGE_ALIGN(n); return test_backing(n, 0); }
static inline void vfree(void *p) { if (p) test_free_backing(p); }
static inline struct page *vmalloc_to_page(const void *p)
{
    uintptr_t address = (uintptr_t)p;
    for (size_t i = 0; i < TEST_MAX_REGIONS; i++) {
        struct test_region *r = &test_regions[i];
        if (r->data && address >= (uintptr_t)r->data &&
            address - (uintptr_t)r->data < r->size)
            return r->pages[(address - (uintptr_t)r->data) / PAGE_SIZE];
    }
    return NULL;
}
static inline bool is_vmalloc_addr(const void *p) { return vmalloc_to_page(p) != NULL; }

struct xarray { void *items[TEST_VMA_PAGES]; };
static inline void xa_init(struct xarray *x) { memset(x, 0, sizeof(*x)); }
static inline void *xa_load(struct xarray *x, unsigned long i)
{ assert(i < TEST_VMA_PAGES); return x->items[i]; }
static inline void *xa_store(struct xarray *x, unsigned long i, void *v, gfp_t flags)
{
    (void)flags; assert(i < TEST_VMA_PAGES);
    if (test_fail_xa_store) { test_fail_xa_store--; return ERR_PTR(-ENOMEM); }
    void *old = x->items[i]; x->items[i] = v; return old;
}
static inline void *xa_erase(struct xarray *x, unsigned long i)
{ assert(i < TEST_VMA_PAGES); void *old = x->items[i]; x->items[i] = NULL; return old; }
static inline int xa_err(void *p) { return IS_ERR(p) ? (int)PTR_ERR(p) : 0; }
static inline bool xa_is_err(void *p) { return IS_ERR(p); }
static inline void xa_destroy(struct xarray *x) { memset(x, 0, sizeof(*x)); }
#define xa_for_each(x,index,entry) \
    for ((index) = 0; (index) < TEST_VMA_PAGES; (index)++) \
        if (((entry) = (x)->items[index]) != NULL)

struct mm_struct { int mm_users, mm_count, write_held; };
struct vm_area_struct;
struct vm_fault {
    struct vm_area_struct *vma;
    unsigned long address, pgoff;
    unsigned int flags;
    struct page *page;
};
struct vm_operations_struct {
    void (*open)(struct vm_area_struct *);
    void (*close)(struct vm_area_struct *);
    vm_fault_t (*fault)(struct vm_fault *);
    vm_fault_t (*map_pages)(struct vm_fault *, pgoff_t, pgoff_t);
    int (*may_split)(struct vm_area_struct *, unsigned long);
    int (*mremap)(struct vm_area_struct *);
};
struct vm_area_struct {
    unsigned long vm_start, vm_end, vm_pgoff, vm_flags;
    pgprot_t vm_page_prot;
    struct mm_struct *vm_mm;
    const struct vm_operations_struct *vm_ops;
    void *vm_private_data;
    struct page *ptes[TEST_VMA_PAGES];
};
static inline void vm_flags_set(struct vm_area_struct *v, unsigned long bits)
{ v->vm_flags |= bits; }
static inline void vm_flags_clear(struct vm_area_struct *v, unsigned long bits)
{ v->vm_flags &= ~bits; }
static inline bool mmget_not_zero(struct mm_struct *m)
{ if (!m->mm_users) return false; m->mm_users++; return true; }
static inline void mmput(struct mm_struct *m) { assert(m->mm_users > 0); m->mm_users--; }
static inline void mmgrab(struct mm_struct *m) { m->mm_count++; }
static inline void mmdrop(struct mm_struct *m) { assert(m->mm_count > 0); m->mm_count--; }
static inline void mmap_write_lock(struct mm_struct *m)
{ assert(!m->write_held); m->write_held = 1; test_mm_locks++; }
static inline void mmap_write_unlock(struct mm_struct *m)
{ assert(m->write_held); m->write_held = 0; }
static inline void zap_page_range_single(struct vm_area_struct *v,
                                        unsigned long start, unsigned long len,
                                        void *details)
{
    (void)details; test_zap_calls++;
    assert(start >= v->vm_start && start + len <= v->vm_end);
    for (size_t i = (start - v->vm_start) / PAGE_SIZE;
         i < (start - v->vm_start + len) / PAGE_SIZE; i++) {
        if (v->ptes[i]) { put_page(v->ptes[i]); v->ptes[i] = NULL; }
    }
}
static inline int vm_insert_page(struct vm_area_struct *v, unsigned long addr,
                                 struct page *p)
{
    test_insert_calls++;
    if (test_fail_insert_at && test_insert_calls == test_fail_insert_at) return -ENOMEM;
    assert(addr >= v->vm_start && addr < v->vm_end);
    size_t i = (addr - v->vm_start) / PAGE_SIZE;
    if (v->ptes[i]) return -EBUSY;
    get_page(p); v->ptes[i] = p; return 0;
}
static inline vm_fault_t vmf_insert_page(struct vm_area_struct *v,
                                        unsigned long addr, struct page *p)
{
    int ret = vm_insert_page(v, addr, p);
    return ret == -ENOMEM ? VM_FAULT_OOM :
           (ret && ret != -EBUSY ? VM_FAULT_SIGBUS : VM_FAULT_NOPAGE);
}
"""

HARNESS = r"""
#include "v4l2-shared-mapping.c"

struct fixture {
    struct shared_v4l2_mapping_set set;
    struct mm_struct mm;
    struct vm_area_struct vmas[10];
    int owner_refs;
};
static void owner_get(void *p) { (*(int *)p)++; }
static void owner_put(void *p) { assert(*(int *)p > 0); (*(int *)p)--; }
static void fixture_init(struct fixture *f, size_t frame_bytes)
{
    memset(f, 0, sizeof(*f)); f->mm.mm_users = f->mm.mm_count = 1;
    shared_v4l2_mapping_init(&f->set, &f->owner_refs, owner_get, owner_put);
    assert(shared_v4l2_mapping_configure(&f->set, 10, 4, frame_bytes) == 0);
    for (int i = 0; i < 10; i++) {
        f->vmas[i].vm_start = 0x10000000UL + (unsigned long)i * 0x1000000UL;
        f->vmas[i].vm_end = f->vmas[i].vm_start + PAGE_ALIGN(frame_bytes);
        f->vmas[i].vm_mm = &f->mm;
        f->vmas[i].vm_flags = VM_SHARED | VM_WRITE;
        f->vmas[i].vm_pgoff = (unsigned long)i * 1024;
    }
}
static void map_neutral(struct fixture *f, int idx)
{
    assert(shared_v4l2_mapping_map_neutral(&f->set, &f->vmas[idx], idx) == 0);
    assert(shared_v4l2_mapping_is_tracked(&f->set, idx));
}
static vm_fault_t fault_page(struct vm_area_struct *v, size_t page_idx)
{
    struct vm_fault fault = {
        .vma = v, .address = v->vm_start + page_idx * PAGE_SIZE,
        .pgoff = v->vm_pgoff + page_idx, .flags = FAULT_FLAG_WRITE,
    };
    assert(v->vm_ops && v->vm_ops->fault);
    return v->vm_ops->fault(&fault);
}
static unsigned char *access_page(struct vm_area_struct *v, size_t i)
{
    if (!v->ptes[i]) assert(!(fault_page(v, i) & VM_FAULT_ERROR));
    assert(v->ptes[i] && v->ptes[i]->live); return v->ptes[i]->data;
}
static void assert_unmapped(struct vm_area_struct *v)
{
    for (size_t i = 0; i < (v->vm_end - v->vm_start) / PAGE_SIZE; i++)
        assert(!v->ptes[i]);
}
static void close_vma(struct vm_area_struct *v)
{
    if (!v->vm_ops) return;
    zap_page_range_single(v, v->vm_start, v->vm_end - v->vm_start, NULL);
    v->vm_ops->close(v);
}
static void fixture_destroy(struct fixture *f)
{
    for (int i = 0; i < 10; i++) close_vma(&f->vmas[i]);
    assert(!f->owner_refs && !shared_v4l2_mapping_has_any(&f->set));
    shared_v4l2_mapping_destroy(&f->set);
    assert(!test_live_neutral && !test_metadata_live);
    assert(atomic_long_read(&f->set.neutral_pages) == 0);
    assert(f->mm.mm_users == 1 && f->mm.mm_count == 1 && !f->mm.write_held);
}

static void untouched_config_and_mmap(void)
{
    struct fixture f;
    fixture_init(&f, 1920UL * 1080 * 2);
    assert(shared_v4l2_mapping_frame_size(&f.set) == 1920UL * 1080 * 2);
    for (int i = 0; i < 10; i++)
        assert(shared_v4l2_mapping_is_synthetic(&f.set, i) == (i >= 4));
    assert(!shared_v4l2_mapping_is_synthetic(&f.set, 10));
    for (int i = 4; i < 10; i++) map_neutral(&f, i);
    assert(!test_alloc_calls && !test_vmalloc_bytes && !test_live_neutral);
    assert(atomic_long_read(&f.set.neutral_pages) == 0);
    for (int i = 4; i < 10; i++) assert_unmapped(&f.vmas[i]);
    fixture_destroy(&f);
}

static void neutral_fault_isolation(void)
{
    struct fixture f;
    fixture_init(&f, 3 * PAGE_SIZE);
    map_neutral(&f, 4); map_neutral(&f, 5);
    unsigned char *a = access_page(&f.vmas[4], 0);
    for (size_t i = 0; i < PAGE_SIZE; i++) assert(a[i] == 0);
    a[13] = 0xa4;
    assert(test_live_neutral == 1 && test_alloc_calls == 1);
    assert(access_page(&f.vmas[4], 0)[13] == 0xa4 && test_alloc_calls == 1);
    unsigned char *b = access_page(&f.vmas[5], 0);
    assert(b != a && b[13] == 0); b[13] = 0xb5;
    unsigned char *c = access_page(&f.vmas[4], 2);
    assert(c != a && c != b && c[13] == 0); c[13] = 0xc6;
    assert(access_page(&f.vmas[4], 0)[13] == 0xa4);
    assert(access_page(&f.vmas[5], 0)[13] == 0xb5);
    assert(test_alloc_calls == 3 && test_live_neutral == 3 && !test_vmalloc_bytes);
    assert(atomic_long_read(&f.set.neutral_pages) == 3);
    fixture_destroy(&f);
}

static void backing_transitions_and_cache(void)
{
    struct fixture f;
    const size_t size = 3 * PAGE_SIZE;
    void *hw = test_backing(size, 0x31), *private = test_backing(size, 0x71);
    fixture_init(&f, size); map_neutral(&f, 4);
    access_page(&f.vmas[4], 1)[3] = 0xfa;
    assert(test_live_neutral == 1);
    assert(shared_v4l2_mapping_remap_hw(&f.set, 4, hw, 2, size) == 0);
    assert(!test_live_neutral);
    assert(atomic_long_read(&f.set.neutral_pages) == 0);
    for (size_t i = 0; i < 3; i++) {
        assert(f.vmas[4].ptes[i] == vmalloc_to_page((char *)hw + i * PAGE_SIZE));
        assert(access_page(&f.vmas[4], i)[3] == 0x31);
    }
    int locks = test_mm_locks, zaps = test_zap_calls, inserts = test_insert_calls;
    assert(shared_v4l2_mapping_remap_hw(&f.set, 4, hw, 2, size) == 0);
    assert(test_mm_locks == locks && test_zap_calls == zaps && test_insert_calls == inserts);
    assert(shared_v4l2_mapping_remap_shadow(&f.set, 4, private, size) == 0);
    for (size_t i = 0; i < 3; i++) {
        assert(f.vmas[4].ptes[i] == vmalloc_to_page((char *)private + i * PAGE_SIZE));
        assert(access_page(&f.vmas[4], i)[3] == 0x71);
    }
    /* Losing a PTE does not turn still-bound image storage into neutral data. */
    zap_page_range_single(&f.vmas[4], f.vmas[4].vm_start + PAGE_SIZE, PAGE_SIZE, NULL);
    assert(access_page(&f.vmas[4], 1)[3] == 0x71 && !test_live_neutral);
    assert(f.vmas[4].ptes[1] == vmalloc_to_page((char *)private + PAGE_SIZE));
    assert(shared_v4l2_mapping_unbind(&f.set, 4) == 0);
    assert_unmapped(&f.vmas[4]);
    test_free_backing(private); test_free_backing(hw);
    assert(access_page(&f.vmas[4], 1)[3] == 0);
    assert(test_live_neutral == 1);
    assert(shared_v4l2_mapping_unbind(&f.set, 4) == 0);
    assert(!test_live_neutral); assert_unmapped(&f.vmas[4]);
    fixture_destroy(&f);
}

static void partial_remap_failure(void)
{
    struct fixture f;
    const size_t size = 3 * PAGE_SIZE;
    fixture_init(&f, size); map_neutral(&f, 4);
    access_page(&f.vmas[4], 0)[0] = 0x99;
    for (int kind = 0; kind < 2; kind++) {
        void *data = test_backing(size, 0xdd);
        test_fail_insert_at = test_insert_calls + 2; /* One PTE succeeds first. */
        int ret = kind ? shared_v4l2_mapping_remap_shadow(&f.set, 4, data, size) :
                         shared_v4l2_mapping_remap_hw(&f.set, 4, data, 1, size);
        assert(ret == -ENOMEM); assert_unmapped(&f.vmas[4]);
        assert(!test_live_neutral);
        test_free_backing(data); /* Would fail if any partial PTE survived. */
        test_fail_insert_at = 0;
        assert(access_page(&f.vmas[4], 0)[0] == 0);
        assert(shared_v4l2_mapping_unbind(&f.set, 4) == 0);
    }
    fixture_destroy(&f);
}

static void fault_failures_recover(void)
{
    struct fixture f;
    fixture_init(&f, 3 * PAGE_SIZE); map_neutral(&f, 4);
    test_fail_alloc_page = 1;
    assert(fault_page(&f.vmas[4], 0) & VM_FAULT_OOM);
    assert(!test_live_neutral); assert_unmapped(&f.vmas[4]);
    test_fail_xa_store = 1;
    assert(fault_page(&f.vmas[4], 0) & VM_FAULT_OOM);
    assert(!test_live_neutral); assert_unmapped(&f.vmas[4]);
    assert(access_page(&f.vmas[4], 0)[0] == 0);
    test_fail_insert_at = test_insert_calls + 1;
    assert(fault_page(&f.vmas[4], 1) & VM_FAULT_OOM);
    assert(!f.vmas[4].ptes[1]);
    test_fail_insert_at = 0;
    assert(access_page(&f.vmas[4], 1)[0] == 0);
    fixture_destroy(&f);
}

static void configuration_lifetime(void)
{
    struct fixture f;
    fixture_init(&f, 3 * PAGE_SIZE);
    assert(shared_v4l2_mapping_configure(&f.set, 8, 2, 2 * PAGE_SIZE) == 0);
    assert(shared_v4l2_mapping_frame_size(&f.set) == 2 * PAGE_SIZE);
    f.vmas[4].vm_end = f.vmas[4].vm_start + 2 * PAGE_SIZE;
    map_neutral(&f, 4); access_page(&f.vmas[4], 0)[0] = 0x5a;
    assert(shared_v4l2_mapping_configure(&f.set, 10, 4, 3 * PAGE_SIZE) == -EBUSY);
    assert(shared_v4l2_mapping_frame_size(&f.set) == 2 * PAGE_SIZE);
    assert(access_page(&f.vmas[4], 0)[0] == 0x5a);
    close_vma(&f.vmas[4]);
    assert(shared_v4l2_mapping_configure(&f.set, 10, 4, 3 * PAGE_SIZE) == 0);
    assert(shared_v4l2_mapping_frame_size(&f.set) == 3 * PAGE_SIZE);
    assert(!test_live_neutral && !test_vmalloc_bytes);
    fixture_destroy(&f);
}

static void rejected_mremap_clone_preserves_original(void)
{
    struct fixture f;
    fixture_init(&f, 3 * PAGE_SIZE); map_neutral(&f, 4);
    struct vm_area_struct *original = &f.vmas[4];
    access_page(original, 1)[17] = 0x6d;
    struct page *page = original->ptes[1];
    assert(test_live_neutral == 1 && f.owner_refs == 1);
    assert(original->vm_ops->may_split);
    assert(original->vm_ops->may_split(original, original->vm_start + PAGE_SIZE) != 0);

    /* Model copy_vma/open, move_page_tables, ->mremap rejection, then the
     * move-back and temporary VMA close. PTE ownership moves without new refs;
     * actual MM locking and TLB invalidation are outside this serial shim. */
    struct vm_area_struct temporary = *original;
    temporary.vm_start += 0x20000000UL;
    temporary.vm_end += 0x20000000UL;
    memset(temporary.ptes, 0, sizeof(temporary.ptes));
    assert(temporary.vm_ops->open && temporary.vm_ops->mremap);
    temporary.vm_ops->open(&temporary);
    assert(f.owner_refs == 2);
    for (size_t i = 0; i < TEST_VMA_PAGES; i++) {
        temporary.ptes[i] = original->ptes[i]; original->ptes[i] = NULL;
    }
    assert_unmapped(original);
    assert(temporary.ptes[1] == page && page->live);
    assert(temporary.vm_ops->mremap(&temporary) != 0);
    for (size_t i = 0; i < TEST_VMA_PAGES; i++) {
        original->ptes[i] = temporary.ptes[i]; temporary.ptes[i] = NULL;
    }
    assert_unmapped(&temporary);
    close_vma(&temporary);
    assert(f.owner_refs == 1 && test_live_neutral == 1);
    assert(shared_v4l2_mapping_is_tracked(&f.set, 4));
    assert(original->ptes[1] == page && page->live);
    assert(access_page(original, 1)[17] == 0x6d);
    /* Also fault a new page through the original after the clone was closed. */
    assert(access_page(original, 2)[17] == 0 && test_live_neutral == 2);
    fixture_destroy(&f);
}

static void assert_wrap_rejected(struct fixture *f, struct vm_area_struct *v,
                                int idx, int hw_idx, int expected)
{
    struct vm_area_struct before = *v;
    int refs = f->owner_refs, metadata = test_metadata_live;
    assert(shared_v4l2_mapping_wrap(&f->set, v, idx, hw_idx) == expected);
    assert(f->owner_refs == refs && test_metadata_live == metadata);
    assert(memcmp(v, &before, sizeof(before)) == 0);
}

static void wrap_validates_current_configuration(void)
{
    struct fixture f;
    fixture_init(&f, 3 * PAGE_SIZE);
    assert(shared_v4l2_mapping_configure(&f.set, 0, 0, 0) == 0);
    assert_wrap_rejected(&f, &f.vmas[4], 4, -1, -EINVAL);
    assert(!shared_v4l2_mapping_has_any(&f.set));
    assert(shared_v4l2_mapping_configure(&f.set, 10, 4, 3 * PAGE_SIZE) == 0);
    assert_wrap_rejected(&f, &f.vmas[4], 10, -1, -EINVAL);
    assert_wrap_rejected(&f, &f.vmas[4], 32, -1, -EINVAL);
    assert_wrap_rejected(&f, &f.vmas[4], -1, -1, -EINVAL);
    f.vmas[4].vm_end += PAGE_SIZE;
    assert_wrap_rejected(&f, &f.vmas[4], 4, -1, -EINVAL);
    f.vmas[4].vm_end -= 2 * PAGE_SIZE;
    assert_wrap_rejected(&f, &f.vmas[4], 4, -1, -EINVAL);
    f.vmas[4].vm_end += PAGE_SIZE;
    assert_wrap_rejected(&f, &f.vmas[4], 4, 0, -EINVAL);
    assert_wrap_rejected(&f, &f.vmas[0], 0, 4, -EINVAL);
    assert_wrap_rejected(&f, &f.vmas[0], 0, -1, -EINVAL);
    assert_wrap_rejected(&f, &f.vmas[0], 0, -2, -EINVAL);
    assert(!test_metadata_live && !f.owner_refs && !test_alloc_calls);
    assert(shared_v4l2_mapping_wrap(&f.set, &f.vmas[0], 0, 0) == 0);
    assert_wrap_rejected(&f, &f.vmas[1], 0, 0, -EBUSY);
    fixture_destroy(&f);
}

static void initial_hardware_cache_keeps_fault_backing(void)
{
    struct fixture f;
    const size_t size = 3 * PAGE_SIZE;
    void *hw = test_backing(size, 0x27);
    fixture_init(&f, size);
    struct vm_area_struct *v = &f.vmas[2];
    /* Model the original driver's mmap before wrapping its VMA. */
    for (size_t i = 0; i < 3; i++)
        assert(vm_insert_page(v, v->vm_start + i * PAGE_SIZE,
                              vmalloc_to_page((char *)hw + i * PAGE_SIZE)) == 0);
    assert(shared_v4l2_mapping_wrap(&f.set, v, 2, 2) == 0);
    int locks = test_mm_locks, zaps = test_zap_calls, inserts = test_insert_calls;
    assert(shared_v4l2_mapping_remap_hw(&f.set, 2, hw, 2, size) == 0);
    assert(test_mm_locks == locks && test_zap_calls == zaps && test_insert_calls == inserts);
    zap_page_range_single(v, v->vm_start + PAGE_SIZE, PAGE_SIZE, NULL);
    assert(access_page(v, 1)[5] == 0x27 && !test_live_neutral);
    assert(v->ptes[1] == vmalloc_to_page((char *)hw + PAGE_SIZE));
    fixture_destroy(&f); test_free_backing(hw);
}

static void exiting_mm_still_detaches_private_backing(void)
{
    struct fixture f;
    const size_t size = 3 * PAGE_SIZE;
    void *private = test_backing(size, 0x53), *hw = test_backing(size, 0x37);
    fixture_init(&f, size); map_neutral(&f, 4);
    assert(shared_v4l2_mapping_remap_shadow(&f.set, 4, private, size) == 0);
    f.mm.mm_users = 0;
    assert(shared_v4l2_mapping_remap_hw(&f.set, 4, hw, 1, size) == -ESRCH);
    for (size_t i = 0; i < 3; i++)
        assert(f.vmas[4].ptes[i] == vmalloc_to_page((char *)private + i * PAGE_SIZE));
    assert(shared_v4l2_mapping_unbind(&f.set, 4) == 0);
    assert_unmapped(&f.vmas[4]);
    test_free_backing(private); test_free_backing(hw);
    assert(f.mm.mm_users == 0 && f.mm.mm_count == 1);
    f.mm.mm_users = 1; /* Finish the harness-owned fixture after simulating exit. */
    fixture_destroy(&f);
}

static void cleanup_page_metadata(void)
{
    for (size_t i = 0; i < test_page_count; i++) {
        assert(!test_pages[i]->live && !test_pages[i]->refs); free(test_pages[i]);
    }
}
int main(int argc, char **argv)
{
    assert(argc == 2);
    if (!strcmp(argv[1], "untouched")) untouched_config_and_mmap();
    else if (!strcmp(argv[1], "faults")) neutral_fault_isolation();
    else if (!strcmp(argv[1], "transitions")) backing_transitions_and_cache();
    else if (!strcmp(argv[1], "partial_failure")) partial_remap_failure();
    else if (!strcmp(argv[1], "fault_failure")) fault_failures_recover();
    else if (!strcmp(argv[1], "configure")) configuration_lifetime();
    else if (!strcmp(argv[1], "mremap_clone")) rejected_mremap_clone_preserves_original();
    else if (!strcmp(argv[1], "wrap_validation")) wrap_validates_current_configuration();
    else if (!strcmp(argv[1], "initial_hw_fault")) initial_hardware_cache_keeps_fault_backing();
    else if (!strcmp(argv[1], "mm_exit")) exiting_mm_still_detaches_private_backing();
    else return 2;
    cleanup_page_metadata(); return 0;
}
"""


class KernelMappingBehavior(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which("cc")
        if not compiler:
            raise unittest.SkipTest("cc is required for the production C regression")
        temporary = tempfile.TemporaryDirectory(prefix="sharedv4l2-mapping-")
        cls.addClassCleanup(temporary.cleanup)
        directory = Path(temporary.name)
        (directory / "linux").mkdir()
        (directory / "linux/sched").mkdir()
        (directory / "linux/sched/mm.h").write_text('#include "compat.h"\n')
        (directory / "compat.h").write_text(COMPAT, encoding="utf-8")
        for name in ("mm", "refcount", "slab", "vmalloc", "mutex", "types",
                     "xarray", "overflow", "atomic"):
            (directory / "linux" / f"{name}.h").write_text('#include "compat.h"\n')
        harness = directory / "behavior.c"
        harness.write_text(HARNESS, encoding="utf-8")
        cls.binary = directory / "behavior"
        result = subprocess.run(
            [compiler, "-std=gnu11", "-Wall", "-Wextra", "-Werror",
             "-Wno-unused-parameter",
             "-fsanitize=undefined", "-fno-sanitize-recover=all",
             "-I", str(directory), "-I", str(CORE), str(harness),
             "-o", str(cls.binary)],
            capture_output=True, text=True, timeout=30,
        )
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def run_case(self, name):
        result = subprocess.run([str(self.binary), name], capture_output=True,
                                text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_request_ten_with_four_hardware_slots_and_mmap_allocates_no_payload(self):
        self.run_case("untouched")

    def test_neutral_faults_allocate_only_touched_pages_and_isolate_writes(self):
        self.run_case("faults")

    def test_binding_switches_storage_releases_neutral_and_caches_same_hardware(self):
        self.run_case("transitions")

    def test_partial_binding_failure_unmaps_all_inserted_pages(self):
        self.run_case("partial_failure")

    def test_fault_allocation_and_insertion_failures_are_recoverable(self):
        self.run_case("fault_failure")

    def test_configuration_changes_require_no_live_mapping(self):
        self.run_case("configure")

    def test_failed_mremap_clone_close_preserves_original_neutral_pages(self):
        self.run_case("mremap_clone")

    def test_exiting_address_space_refuses_new_backing_but_can_detach_old_backing(self):
        self.run_case("mm_exit")

    def test_wrap_rejects_unconfigured_or_invalid_layout_without_metadata_leaks(self):
        self.run_case("wrap_validation")

    def test_initial_hardware_cache_hit_preserves_faultable_image_backing(self):
        self.run_case("initial_hw_fault")


if __name__ == "__main__":
    unittest.main()
