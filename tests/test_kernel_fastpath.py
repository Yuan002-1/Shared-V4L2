#!/usr/bin/env python3
"""Execute production C with a small userspace shim, not a concurrency model.

These serial behavior checks do not replace a real kernel build or device tests.
Bitmap primitives and a one-shot unlock hook are shims; no real races are modeled.
"""

from pathlib import Path
import re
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
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>
typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t s32;
typedef int64_t s64;
typedef s64 ktime_t;
#define U32_MAX UINT32_MAX
#define min(a,b) ((a) < (b) ? (a) : (b))
#define max(a,b) ((a) > (b) ? (a) : (b))
#define min_t(t,a,b) min((t)(a), (t)(b))
#define max_t(t,a,b) max((t)(a), (t)(b))
#define clamp_t(t,v,lo,hi) min_t(t, max_t(t,v,lo), hi)
#define clamp(v,lo,hi) min(max(v,lo), hi)
#define READ_ONCE(v) (v)
#define WRITE_ONCE(v,x) ((v) = (x))
#define BITS_PER_LONG (__SIZEOF_LONG__ * 8)
#define DECLARE_BITMAP(name,bits) unsigned long name[((bits)+BITS_PER_LONG-1)/BITS_PER_LONG]
static inline bool test_bit(unsigned long bit, const unsigned long *map)
{ return !!(map[bit / BITS_PER_LONG] & (1UL << (bit % BITS_PER_LONG))); }
static inline void __set_bit(unsigned long bit, unsigned long *map)
{ map[bit / BITS_PER_LONG] |= 1UL << (bit % BITS_PER_LONG); }
static inline void __clear_bit(unsigned long bit, unsigned long *map)
{ map[bit / BITS_PER_LONG] &= ~(1UL << (bit % BITS_PER_LONG)); }
static inline unsigned long find_next_bit(const unsigned long *map,
                                         unsigned long size, unsigned long bit)
{ while (bit < size && !test_bit(bit, map)) bit++; return bit; }
#define for_each_set_bit(bit,map,size) \
    for ((bit)=find_next_bit(map,size,0); (bit)<(size); \
         (bit)=find_next_bit(map,size,(bit)+1))
typedef int spinlock_t;
#define DEFINE_SPINLOCK(name) spinlock_t name = 0
#define spin_lock_init(p) (*(p) = 0)
#define spin_lock_irqsave(p,f) do { (f)=0; assert(!*(p)); *(p)=1; } while (0)
#define spin_unlock_irqrestore(p,f) do { (void)(f); assert(*(p)); *(p)=0; } while (0)
struct mutex { int held; };
extern void (*test_mutex_unlocked)(struct mutex *);
#define mutex_init(p) ((p)->held = 0)
#define mutex_lock(p) do { assert(!(p)->held); (p)->held=1; } while (0)
static inline void mutex_unlock(struct mutex *p)
{
    assert(p->held); p->held = 0;
    if (test_mutex_unlocked) {
        void (*hook)(struct mutex *) = test_mutex_unlocked;
        test_mutex_unlocked = NULL;
        hook(p);
    }
}
static inline void *vmalloc_user(size_t n) { return calloc(1, n); }
static inline void vfree(void *p) { free(p); }
static inline s64 div_s64(s64 a, s32 b) { return a / b; }
static inline u64 div_u64(u64 a, u32 b) { return a / b; }
static inline u64 div64_u64(u64 a, u64 b) { return a / b; }
#define NSEC_PER_SEC 1000000000ULL
#define NSEC_PER_MSEC 1000000ULL
#define NSEC_PER_USEC 1000ULL
#define DIV_ROUND_UP_ULL(a,b) (((a) + (b) - 1) / (b))
#define DIV_ROUND_UP(a,b) DIV_ROUND_UP_ULL(a,b)
#define module_param(...)
#define MODULE_PARM_DESC(...)
static inline u64 ktime_get_ns(void) { return NSEC_PER_SEC; }
static inline void pr_info(const char *fmt, ...) { (void)fmt; }
static inline void msleep(unsigned int ms) { (void)ms; }
static inline void usleep_range(unsigned long lo, unsigned long hi)
{ (void)lo; (void)hi; }
"""

HARNESS = r"""
#include <stdio.h>
#include "v4l2-shared-semantics.h"
#include "v4l2-shared-history.h"
#include "v4l2-shared-copy.h"
void (*test_mutex_unlocked)(struct mutex *);
/* COPY_RECLAIM_IMPLEMENTATION */

static int linear_find(struct shared_v4l2_private_pool *p, u32 seq)
{
    for (int i = 0; i < SHARED_V4L2_GHOST_MAX_ENTRIES; i++)
        if (p->slots[i].allocated && p->slots[i].valid && p->slots[i].seq == seq)
            return i;
    return -1;
}

static void check_pool(struct shared_v4l2_history *h)
{
    struct shared_v4l2_private_pool *p = &h->pool;
    int used = 0;
    assert(h->lock.held);
    for (int i = 0; i < SHARED_V4L2_GHOST_MAX_ENTRIES; i++) {
        assert(test_bit(i, p->valid_slots) == p->slots[i].valid);
        if (p->slots[i].valid) {
            assert(p->slots[i].allocated && p->slots[i].data);
            used++;
        }
        assert(shared_v4l2_pool_find_seq_locked(p, p->slots[i].seq) ==
               linear_find(p, p->slots[i].seq));
    }
    assert(p->used == used);
    assert(shared_v4l2_pool_find_seq_locked(p, 0xdeadbeef) ==
           linear_find(p, 0xdeadbeef));
}

static void store_slot(struct shared_v4l2_history *h, int idx, u32 seq)
{
    struct v4l2_buffer meta = { .sequence = seq, .length = 4, .bytesused = 4 };
    if (!h->pool.slots[idx].allocated) {
        assert(shared_v4l2_pool_find_safety_free_locked(&h->pool, 4, idx + 1) == idx);
        check_pool(h);
    }
    assert(shared_v4l2_history_store_locked(h, idx, &meta, &seq, 4) == 4);
    check_pool(h);
}

static void invalidate_slot(struct shared_v4l2_history *h, int idx)
{
    assert(shared_v4l2_history_invalidate_slot_locked(h, idx));
    check_pool(h);
}

static void request_snapshot(void)
{
    struct shared_v4l2_semantics s, before;
    struct shared_v4l2_semantic_pop_result pop;
    u32 depth, seq;

    shared_v4l2_semantics_init(&s);
    shared_v4l2_semantics_set_capacity(&s, 4);
    for (seq = 10; seq <= 12; seq++) {
        assert(shared_v4l2_semantics_admit(&s, 4, seq, &depth) ==
               SHARED_V4L2_GHOST_ADMITTED);
        assert(shared_v4l2_semantics_note_eviction(&s, 4, seq));
    }
    shared_v4l2_semantics_pop(&s, 4, &pop);
    assert(pop.popped && pop.observed && pop.seq == 10);
    memcpy(&before, &s, sizeof(s));
    assert(shared_v4l2_semantics_begin_request(&s) == 1);
    before.ghost.dq_requests++;
    assert(memcmp(&before, &s, sizeof(s)) == 0); /* Entry never consumes a frame. */
    shared_v4l2_semantics_pop(&s, 4, &pop);
    assert(pop.popped && pop.seq == 11);
    assert(shared_v4l2_semantics_begin_request(&s) == 2);
    assert(shared_v4l2_semantics_peek(&s, 4, &seq) && seq == 12);
    assert(shared_v4l2_semantics_count(&s) == 1);
    assert(shared_v4l2_semantics_take_peak(&s) == 3);
    assert(shared_v4l2_semantics_take_peak(&s) == 1);
}

static int ghost_reference(const struct shared_v4l2_ghost_queue *g,
                           u32 capacity, u32 seq)
{
    if (!g->valid) return -1;
    /* Original formula is the oracle, including count/capacity truncation. */
    for (u32 i = 0; i < g->count && i < capacity; i++)
        if (g->seq[(g->head_pos + i) % capacity] == seq) return (int)i;
    return -1;
}

static void ghost_probe(struct shared_v4l2_ghost_queue *g, u32 capacity, u32 seq)
{
    struct shared_v4l2_ghost_queue before;
    const u32 sentinel = 0xa5a5a5a5;
    u32 position = sentinel;
    int expected = ghost_reference(g, capacity, seq);
    memcpy(&before, g, sizeof(before));
    bool found = shared_v4l2_ghost_position_locked(g, capacity, seq, &position);
    bool no_position = shared_v4l2_ghost_position_locked(g, capacity, seq, NULL);
    bool contains = shared_v4l2_ghost_contains_locked(g, capacity, seq);
    if (found != (expected >= 0) || no_position != found || contains != found ||
        position != (expected < 0 ? sentinel : (u32)expected) ||
        memcmp(&before, g, sizeof(before))) {
        fprintf(stderr, "capacity=%u head=%u count=%u valid=%d seq=%u "
                "expected=%d found=%d position=%u null_position=%d contains=%d\n",
                capacity, before.head_pos, before.count, before.valid, seq,
                expected, found, position, no_position, contains);
        abort();
    }
}

static void ghost_lookup_differential(void)
{
    struct shared_v4l2_ghost_queue g;
    unsigned long flags;
    shared_v4l2_ghost_init(&g);
    spin_lock_irqsave(&g.lock, flags);
    for (int pattern = 0; pattern < 2; pattern++) {
        for (u32 slot = 0; slot < 32; slot++)
            g.seq[slot] = pattern ? (slot * 5 + 3) % 7 : 1000 + slot;
        for (u32 capacity = 0; capacity <= 32; capacity++)
            for (g.head_pos = 0; g.head_pos < 32; g.head_pos++)
                for (g.count = 0; g.count <= 32; g.count++)
                    for (int valid = 0; valid <= 1; valid++) {
                        g.valid = valid;
                        for (u32 slot = 0; slot < 32; slot++)
                            ghost_probe(&g, capacity, g.seq[slot]);
                        ghost_probe(&g, capacity, 0xdeadbeef);
                    }
    }
    spin_unlock_irqrestore(&g.lock, flags);
}

static void ghost_wrapped_lifecycle(void)
{
    struct shared_v4l2_ghost_queue g;
    const u32 capacity = 5, resynced[] = {200, 201, 202};
    unsigned long flags;
    u32 popped, count, position;
    shared_v4l2_ghost_init(&g);
    shared_v4l2_ghost_set_capacity(&g, capacity);
    spin_lock_irqsave(&g.lock, flags);
    for (u32 seq = 100; seq <= 104; seq++)
        assert(shared_v4l2_ghost_admit_locked(&g, capacity, seq, &count) ==
               SHARED_V4L2_GHOST_ADMITTED);
    for (u32 seq = 100; seq <= 101; seq++) {
        assert(shared_v4l2_ghost_pop_locked(&g, capacity, &popped));
        assert(popped == seq);
    }
    for (u32 seq = 105; seq <= 106; seq++)
        assert(shared_v4l2_ghost_admit_locked(&g, capacity, seq, &count) ==
               SHARED_V4L2_GHOST_ADMITTED);
    assert(g.head_pos == 2 && count == capacity);
    assert(shared_v4l2_ghost_position_locked(&g, capacity, 106, &position) && position == 4);
    for (u32 seq = 99; seq <= 107; seq++) ghost_probe(&g, capacity, seq);
    assert(shared_v4l2_ghost_admit_locked(&g, capacity, 106, NULL) == SHARED_V4L2_GHOST_DUPLICATE);
    assert(shared_v4l2_ghost_admit_locked(&g, capacity, 107, &count) == SHARED_V4L2_GHOST_FULL);
    ghost_probe(&g, capacity, 107); /* A rejected sequence is not membership. */

    shared_v4l2_ghost_resync_locked(&g, resynced, 3);
    assert(g.head_pos == 0 && g.count == 3 && g.resyncs == 1);
    ghost_probe(&g, capacity, 106);
    for (u32 seq = 200; seq <= 201; seq++) {
        assert(shared_v4l2_ghost_pop_locked(&g, capacity, &popped));
        assert(popped == seq);
    }
    for (u32 seq = 203; seq <= 206; seq++)
        assert(shared_v4l2_ghost_admit_locked(&g, capacity, seq, NULL) ==
               SHARED_V4L2_GHOST_ADMITTED);
    assert(g.head_pos == 2 && g.count == capacity);
    for (u32 seq = 199; seq <= 207; seq++) ghost_probe(&g, capacity, seq);
    for (u32 seq = 202; seq <= 206; seq++) {
        assert(shared_v4l2_ghost_pop_locked(&g, capacity, &popped));
        assert(popped == seq);
        for (u32 probe = 202; probe <= 206; probe++) ghost_probe(&g, capacity, probe);
    }
    assert(!g.valid && !g.count);
    shared_v4l2_ghost_reset_locked(&g);
    ghost_probe(&g, capacity, 0);
    spin_unlock_irqrestore(&g.lock, flags);
}

static void safety_pool(void)
{
    struct shared_v4l2_history h;
    struct v4l2_buffer meta = { .sequence = 42, .length = 4, .bytesused = 4 };
    const unsigned char payload[] = { 4, 2, 0, 9 };
    int idx;

    shared_v4l2_history_init(&h);
    mutex_lock(&h.lock);
    assert(shared_v4l2_pool_find_seq_locked(&h.pool, 42) == -1);
    idx = shared_v4l2_pool_find_safety_free_locked(&h.pool, sizeof(payload), 32);
    assert(idx == 31 && h.pool.capacity == 0 && h.pool.used == 0);
    check_pool(&h);
    assert(shared_v4l2_pool_find_seq_locked(&h.pool, 42) == -1);
    assert(shared_v4l2_history_store_locked(&h, idx, &meta, payload, 4) == 4);
    check_pool(&h);
    assert(h.pool.capacity == 0 && h.pool.used == 1 && h.pool.safety_slots == 1);
    assert(shared_v4l2_pool_find_seq_locked(&h.pool, 42) == idx);
    assert(shared_v4l2_pool_find_seq_locked(&h.pool, 43) == -1);
    assert(memcmp(h.pool.slots[idx].data, payload, 4) == 0);
    shared_v4l2_pool_release_locked(&h.pool, idx); /* Live backing cannot free. */
    assert(h.pool.slots[idx].allocated && h.pool.used == 1);
    check_pool(&h);
    assert(shared_v4l2_history_invalidate_slot_locked(&h, idx));
    assert(h.pool.used == 0);
    check_pool(&h);
    assert(shared_v4l2_pool_find_seq_locked(&h.pool, 42) == -1);
    assert(!shared_v4l2_history_invalidate_slot_locked(&h, idx));
    assert(h.pool.used == 0);
    check_pool(&h);
    shared_v4l2_pool_release_locked(&h.pool, idx);
    assert(!h.pool.slots[idx].allocated && h.pool.safety_slots == 0);
    check_pool(&h);
    mutex_unlock(&h.lock);
    shared_v4l2_history_reset(&h);
}

static void sparse_pool(void)
{
    struct shared_v4l2_history h;
    shared_v4l2_history_init(&h);
    mutex_lock(&h.lock);
    check_pool(&h);
    for (int i = 31; i >= 0; i--)
        store_slot(&h, i, U32_MAX + (u32)i); /* Includes u32 wrap to zero. */
    for (int i = 0; i < 32; i++) {
        if (i == 0 || i == 7 || i == 31) continue;
        invalidate_slot(&h, i);
        shared_v4l2_pool_release_locked(&h.pool, i);
        check_pool(&h);
    }
    assert(h.pool.used == 3 && h.pool.capacity == 0);
    invalidate_slot(&h, 31);
    store_slot(&h, 31, U32_MAX);
    assert(shared_v4l2_pool_find_seq_locked(&h.pool, U32_MAX) == 0);
    invalidate_slot(&h, 0);
    assert(!shared_v4l2_history_invalidate_slot_locked(&h, 0));
    check_pool(&h);
    assert(shared_v4l2_pool_find_seq_locked(&h.pool, U32_MAX) == 31);
    shared_v4l2_pool_release_locked(&h.pool, 0);
    check_pool(&h);
    store_slot(&h, 0, 0); /* Reuse freed backing with a wrapped sequence. */
    assert(shared_v4l2_pool_find_seq_locked(&h.pool, 0) == 0);
    mutex_unlock(&h.lock);
    shared_v4l2_history_reset(&h); /* Reset must clear valid bits and payloads. */
    mutex_lock(&h.lock);
    check_pool(&h);
    assert(h.pool.used == 0 && h.pool.safety_slots == 0);
    for (int i = 0; i < 32; i++)
        assert(!h.pool.slots[i].allocated && !h.pool.slots[i].data);
    store_slot(&h, 31, U32_MAX); /* Reset state can be reused. */
    mutex_unlock(&h.lock);
    shared_v4l2_history_reset(&h);
}

static struct shared_v4l2_history *replace_history;
static void replace_snapshot_slot(struct mutex *lock)
{
    assert(lock == &replace_history->lock);
    mutex_lock(lock);
    invalidate_slot(replace_history, 31);
    store_slot(replace_history, 31, 91);
    mutex_unlock(lock);
}

static void sparse_reclaim(void)
{
    struct shared_v4l2_history h;
    struct shared_v4l2_semantics s;
    struct shared_v4l2_semantic_pop_result pop;
    struct shared_v4l2_copy_client client = {
        .history = &h, .semantics = &s, .semantic_capacity = 4,
    };
    u32 depth;
    shared_v4l2_history_init(&h);
    shared_v4l2_semantics_init(&s);
    shared_v4l2_semantics_set_capacity(&s, 4);
    shared_v4l2_copy_reclaim_nonlive(&client); /* Empty bitmap. */
    mutex_lock(&h.lock);
    store_slot(&h, 0, 10);
    store_slot(&h, 7, 77);
    store_slot(&h, 31, 90);
    mutex_unlock(&h.lock);
    assert(shared_v4l2_history_mark_mapped(&h, 0, 3) == 0);
    assert(shared_v4l2_semantics_admit(&s, 4, 77, &depth) == SHARED_V4L2_GHOST_ADMITTED);
    mutex_lock(&h.lock);
    shared_v4l2_pool_release_locked(&h.pool, 0);
    assert(h.pool.slots[0].allocated && h.pool.slots[0].mapped_idx == 3);
    check_pool(&h);
    mutex_unlock(&h.lock);
    shared_v4l2_copy_reclaim_nonlive(&client);
    mutex_lock(&h.lock);
    check_pool(&h);
    assert(h.pool.used == 2 && h.pool.slots[0].valid && h.pool.slots[7].valid);
    assert(!h.pool.slots[31].allocated); /* C=0 stale safety backing released. */
    store_slot(&h, 31, 90);
    mutex_unlock(&h.lock);
    /* Change seq after snapshot: the second locked check must preserve reuse. */
    replace_history = &h;
    test_mutex_unlocked = replace_snapshot_slot;
    shared_v4l2_copy_reclaim_nonlive(&client);
    assert(test_mutex_unlocked == NULL);
    mutex_lock(&h.lock);
    check_pool(&h);
    assert(h.pool.slots[31].valid && h.pool.slots[31].seq == 91);
    mutex_unlock(&h.lock);
    shared_v4l2_copy_reclaim_nonlive(&client);
    shared_v4l2_semantics_pop(&s, 4, &pop);
    assert(pop.popped && pop.seq == 77);
    shared_v4l2_copy_reclaim_nonlive(&client);
    mutex_lock(&h.lock);
    check_pool(&h);
    assert(h.pool.used == 1 && h.pool.slots[0].valid);
    assert(!h.pool.slots[7].allocated && !h.pool.slots[31].allocated);
    mutex_unlock(&h.lock);
    shared_v4l2_history_reset(&h);

    /* Stale policy backing becomes invalid but remains allocated to its budget. */
    mutex_lock(&h.lock);
    assert(shared_v4l2_pool_prepare_policy_locked(&h.pool, 0, 4) == 0);
    h.pool.capacity = 1;
    store_slot(&h, 0, 99);
    mutex_unlock(&h.lock);
    shared_v4l2_copy_reclaim_nonlive(&client);
    mutex_lock(&h.lock);
    check_pool(&h);
    assert(h.pool.used == 0 && h.pool.capacity == 1);
    assert(h.pool.slots[0].allocated && !h.pool.slots[0].valid);
    mutex_unlock(&h.lock);
    shared_v4l2_history_reset(&h);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    if (!strcmp(argv[1], "request")) request_snapshot();
    else if (!strcmp(argv[1], "pool")) safety_pool();
    else if (!strcmp(argv[1], "sparse")) sparse_pool();
    else if (!strcmp(argv[1], "reclaim")) sparse_reclaim();
    else if (!strcmp(argv[1], "ghost_lookup")) ghost_lookup_differential();
    else if (!strcmp(argv[1], "ghost_lifecycle")) ghost_wrapped_lifecycle();
    else return 2;
    return 0;
}
"""


class KernelFastpathBehavior(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which("cc")
        if not compiler:
            raise unittest.SkipTest("cc is required for the production C regression")
        temporary = tempfile.TemporaryDirectory(prefix="sharedv4l2-fastpath-")
        cls.addClassCleanup(temporary.cleanup)
        directory = Path(temporary.name)
        (directory / "linux").mkdir()
        (directory / "compat.h").write_text(COMPAT, encoding="utf-8")
        for name in ("kernel", "string", "spinlock", "mutex", "vmalloc", "math64",
                     "module", "delay", "timekeeping", "ktime", "bitmap", "sched"):
            (directory / "linux" / f"{name}.h").write_text('#include "compat.h"\n')
        (directory / "linux/types.h").write_text(
            '#include_next <linux/types.h>\n#include "compat.h"\n'
        )
        harness = directory / "behavior.c"
        # Execute these exact production functions; unrelated copy paths would
        # require window/device/trace stubs that these tests do not exercise.
        copy_source = (CORE / "v4l2-shared-copy.c").read_text(encoding="utf-8")
        functions = []
        for name in ("copy_client_valid", "copy_invalidate_slot_locked",
                     "shared_v4l2_copy_reclaim_nonlive"):
            match = re.search(rf"^(?:static )?[^\n]*\b{name}\([^;]*?\)\n\{{.*?^\}}",
                              copy_source, re.MULTILINE | re.DOTALL)
            if not match:
                raise AssertionError(f"Production function not found: {name}")
            functions.append(match.group())
        harness.write_text(HARNESS.replace("/* COPY_RECLAIM_IMPLEMENTATION */",
                                           "\n\n".join(functions)), encoding="utf-8")
        cls.binary = directory / "behavior"
        sources = [CORE / f"v4l2-shared-{name}.c" for name in
                   ("ghost", "semantics", "pool", "history", "control")]
        result = subprocess.run(
            [compiler, "-std=gnu11", "-Wall", "-Wextra", "-Werror",
             "-I", str(directory), "-I", str(CORE), str(harness),
             *map(str, sources), "-o", str(cls.binary)],
            capture_output=True, text=True, timeout=30,
        )
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def run_case(self, name):
        result = subprocess.run([str(self.binary), name], capture_output=True,
                                text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_request_snapshot_does_not_consume_waiting_frames(self):
        self.run_case("request")

    def test_safety_backing_is_found_without_policy_capacity(self):
        self.run_case("pool")

    def test_sparse_bitmap_lifecycle_matches_linear_lookup(self):
        self.run_case("sparse")

    def test_reclaim_keeps_mapped_live_and_reused_slots(self):
        self.run_case("reclaim")

    def test_ghost_lookup_matches_original_formula_at_all_small_boundaries(self):
        self.run_case("ghost_lookup")

    def test_ghost_lookup_after_admit_pop_resync_and_wrap(self):
        self.run_case("ghost_lifecycle")


if __name__ == "__main__":
    unittest.main()
