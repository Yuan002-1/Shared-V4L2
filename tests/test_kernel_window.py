#!/usr/bin/env python3
"""Production window/producer checks with serial lock and atomic primitives.

Unlock hooks model specific worker interleavings, not real concurrency. QBUF
and work scheduling are counted stubs; no device, latency, or throughput is tested.
"""

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

from test_kernel_fastpath import COMPAT, CORE
from kernel_test_support import function


PRIMITIVES = r"""
#define U64_MAX UINT64_MAX
#define PAGE_SHIFT 12
#define WARN_ON_ONCE(condition) (!!(condition))
typedef struct { int counter; } atomic_t;
typedef long long atomic64_t;
#define ATOMIC64_INIT(value) (value)
#define atomic64_inc(value) (++*(value))
static inline void atomic_set(atomic_t *a, int n) { a->counter = n; }
static inline int atomic_read(const atomic_t *a) { return a->counter; }
static inline void atomic_inc(atomic_t *a) { a->counter++; }
static inline int atomic_dec_return(atomic_t *a) { return --a->counter; }
extern spinlock_t *counted_lock;
extern unsigned int window_lock_calls;
extern void (*window_unlock_hook)(void);
#undef spin_lock_irqsave
#define spin_lock_irqsave(p,f) do { (f)=0; assert(!*(p)); *(p)=1; \
    if ((p)==counted_lock) window_lock_calls++; } while (0)
static inline void test_spin_unlock(spinlock_t *p)
{
    assert(*p); *p = 0;
    if (p == counted_lock && window_unlock_hook) {
        void (*hook)(void) = window_unlock_hook;
        window_unlock_hook = NULL;
        hook();
    }
}
#undef spin_unlock_irqrestore
#define spin_unlock_irqrestore(p,f) do { (void)(f); test_spin_unlock(p); } while (0)
"""

HARNESS = r"""
#include <errno.h>
#include <stdio.h>
/* Entire current production unit, including private module parameter/state. */
/* Kbuild does not enable the userspace harness's -Wsign-compare diagnostic. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#include "v4l2-shared-window.c"
#pragma GCC diagnostic pop
spinlock_t *counted_lock = &window_lock;
unsigned int window_lock_calls;
void (*window_unlock_hook)(void), (*test_mutex_unlocked)(struct mutex *);
static long long invariants[SHARED_V4L2_INV_COUNT];
void shared_v4l2_invariant_inc(enum shared_v4l2_invariant i) { invariants[i]++; }
void shared_v4l2_invariant_add(enum shared_v4l2_invariant i, long long n)
{ invariants[i] += n; }

struct file { void *private_data; };
struct delayed_work { unsigned int requests; };
struct v4l2_ioctl_ops { int (*vidioc_qbuf)(struct file *, void *, struct v4l2_buffer *); };
/* PRODUCTION_SOURCE_OPS */
static struct {
    struct { const struct v4l2_ioctl_ops *ioctl_ops; } config;
    struct file *filp;
    bool started;
    struct mutex io_mutex;
    struct delayed_work requeue_work;
    const struct v4l2_shared_source_ops *inline_ops;
    void *inline_private;
} producer;
static int qbuf_failures[32], qbuf_count, active_worker;
static struct { int worker, idx; } qbuf_log[128];
static int fake_qbuf(struct file *file, void *fh, struct v4l2_buffer *meta)
{
    assert(file == producer.filp && fh == file->private_data);
    assert(producer.io_mutex.held && !window_lock && qbuf_count < 128);
    assert(meta->index < (u32)window_count);
    assert(window_slots[meta->index].lifecycle == SHARED_V4L2_WINDOW_SLOT_REQUEUEING);
    assert(!atomic_read(&window_slots[meta->index].consumer_refcnt));
    qbuf_log[qbuf_count++] = (typeof(qbuf_log[0])){active_worker, meta->index};
    if (qbuf_failures[meta->index]) {
        if (qbuf_failures[meta->index] > 0) qbuf_failures[meta->index]--;
        return -EIO;
    }
    return 0;
}
/* This window harness exercises the private-driver-lock (UVC) path. */
static struct mutex *shared_v4l2_producer_queue_lock(void) { return NULL; }
static bool mutex_trylock(struct mutex *lock)
{ if (lock->held) return false; lock->held = 1; return true; }
static void producer_queue_work(struct delayed_work *work, unsigned long delay)
{
    assert(work == &producer.requeue_work && !window_lock && !delay);
    if (producer.started) work->requests++;
}
/* PRODUCER_FUNCTIONS */

static unsigned char payload[32];
static int trial_id = -1;
static int scanned_pins(void)
{
    int pinned = 0;
    for (int i = 0; i < window_count; i++)
        if (atomic_read(&window_slots[i].consumer_refcnt) > 0) pinned++;
    return pinned;
}
static void check_pins(void)
{
    int expected = scanned_pins(), actual = shared_v4l2_window_pinned_slots();
    if (actual != expected) {
        fprintf(stderr, "seed=0x7412ac09 trial=%d count=%d expected_pins=%d actual=%d\n",
                trial_id, window_count, expected, actual);
        abort();
    }
}
static void complete(int idx, u32 seq)
{
    struct v4l2_buffer meta = {.index = idx, .sequence = seq, .length = 1, .bytesused = 1};
    shared_v4l2_window_complete(idx, &meta, &payload[idx]);
    check_pins();
}
static void setup(int count, int headroom)
{
    static struct file file;
    static const struct v4l2_ioctl_ops ioctl = {.vidioc_qbuf = fake_qbuf};
    window_unlock_hook = NULL;
    memset(invariants, 0, sizeof(invariants));
    memset(&producer, 0, sizeof(producer));
    memset(qbuf_failures, 0, sizeof(qbuf_failures));
    qbuf_count = active_worker = 0;
    producer.config.ioctl_ops = &ioctl;
    producer.started = true;
    producer.filp = &file; file.private_data = &producer;
    mutex_init(&producer.io_mutex);
    adapter_hw_headroom = headroom;
    shared_v4l2_window_reset(count);
    check_pins();
}
static void pin(int slot, bool expected_new)
{
    int idx;
    bool new_pin;
    assert(shared_v4l2_window_holder_get(window_slots[slot].meta.sequence, &idx, &new_pin) ==
           SHARED_V4L2_WINDOW_HOLDER_OK);
    assert(idx == slot && new_pin == expected_new);
    check_pins();
}
static void pending(int idx)
{
    struct shared_v4l2_window_frame frame;
    complete(idx, 1000 + idx);
    assert(shared_v4l2_window_begin_unheld_eviction(idx, 1000 + idx, &frame));
    assert(shared_v4l2_window_finish_eviction(idx) == 0);
    check_pins();
}

static void holder_boundaries(void)
{
    int idx;
    bool fresh;
    setup(4, 2);
    for (int i = 0; i < 4; i++) complete(i, 100 + i);
    pin(0, true); pin(0, false); pin(1, true);
    assert(shared_v4l2_window_pinned_slots() == 2);
    assert(shared_v4l2_window_holder_get(102, &idx, &fresh) == SHARED_V4L2_WINDOW_HOLDER_HEADROOM);
    assert(idx == 2 && !fresh);
    pin(0, false); /* K-H limit still permits sharing an existing pinned slot. */
    assert(!shared_v4l2_window_holder_put(0)); check_pins();
    assert(!shared_v4l2_window_holder_put(0)); check_pins();
    assert(shared_v4l2_window_pinned_slots() == 2);
    assert(!shared_v4l2_window_holder_put(0)); check_pins();
    pin(2, true);
    adapter_hw_headroom = 4; /* A tighter target must not erase existing pins. */
    pin(1, false);
    assert(shared_v4l2_window_pinned_slots() == 2);
    assert(shared_v4l2_window_holder_get(103, &idx, &fresh) == SHARED_V4L2_WINDOW_HOLDER_HEADROOM);
    assert(idx == 3 && !fresh);
    assert(shared_v4l2_window_holder_get(999, &idx, &fresh) == SHARED_V4L2_WINDOW_HOLDER_NOT_RESIDENT);
    assert(idx == -1 && !fresh);
    assert(!shared_v4l2_window_holder_put(-1) && !shared_v4l2_window_holder_put(4));
    setup(1, 1); complete(0, 1);
    assert(shared_v4l2_window_holder_get(1, NULL, NULL) == SHARED_V4L2_WINDOW_HOLDER_HEADROOM);
    adapter_hw_headroom = 0;
    pin(0, true); pin(0, false);
}

static void diagnostics_and_reset(void)
{
    setup(3, 0); complete(0, 10);
    pin(0, true); pin(0, false); pin(0, false);
    /* Fault-state fixture: the old scan counts positive refs in every lifecycle. */
    for (int state = SHARED_V4L2_WINDOW_SLOT_UNUSED;
         state <= SHARED_V4L2_WINDOW_SLOT_REQUEUEING; state++) {
        unsigned long flags;
        spin_lock_irqsave(&window_lock, flags);
        window_slots[0].lifecycle = state;
        spin_unlock_irqrestore(&window_lock, flags);
        check_pins();
        assert(shared_v4l2_window_pinned_slots() == 1);
    }
    complete(0, 11); /* Three real gets must drop one pinned slot, not three. */
    assert(invariants[SHARED_V4L2_INV_REFCNT_NONZERO_ON_REUSE] == 1);
    assert(invariants[SHARED_V4L2_INV_REFCNT_FORCE_DROPPED] == 3);
    assert(!shared_v4l2_window_holder_put(0));
    assert(invariants[SHARED_V4L2_INV_REFCNT_UNDERFLOW] == 1);
    check_pins();
    /* Negative-ref fault starts on an unpinned slot, preserving the scan oracle. */
    atomic_set(&window_slots[0].consumer_refcnt, -1);
    complete(0, 12);
    assert(invariants[SHARED_V4L2_INV_REFCNT_NONZERO_ON_REUSE] == 2);
    assert(invariants[SHARED_V4L2_INV_REFCNT_FORCE_DROPPED] == 3);
    pin(0, true);
    shared_v4l2_window_reset(1); check_pins();
    assert(!shared_v4l2_window_pinned_slots());
    assert(!shared_v4l2_window_holder_put(0)); /* Late put after reset stays unpinned. */
    assert(invariants[SHARED_V4L2_INV_REFCNT_UNDERFLOW] == 2);
    check_pins();
    shared_v4l2_window_init(); check_pins();
    assert(!shared_v4l2_window_count());
}

static u32 random_state = 0x7412ac09;
static u32 next_random(void)
{ random_state ^= random_state << 13; random_state ^= random_state >> 17;
  random_state ^= random_state << 5; return random_state; }
static void random_lifecycle(void)
{
    setup(7, 2);
    for (int i = 0; i < 7; i++) complete(i, 100 + i);
    for (trial_id = 0; trial_id < 4000; trial_id++) {
        int idx = next_random() % 7;
        int refs = atomic_read(&window_slots[idx].consumer_refcnt);
        struct shared_v4l2_window_frame frame;
        struct v4l2_buffer meta;
        switch (next_random() % 6) {
        case 0:
            shared_v4l2_window_holder_get(window_slots[idx].meta.sequence, NULL, NULL);
            break;
        case 1:
            if (refs > 0) shared_v4l2_window_holder_put(idx);
            break;
        case 2:
            if (shared_v4l2_window_begin_unheld_eviction(idx, window_slots[idx].meta.sequence, &frame))
                assert(!shared_v4l2_window_finish_eviction(idx));
            break;
        case 3:
            idx = shared_v4l2_window_claim_next_requeue(idx, &meta);
            if (idx >= 0) shared_v4l2_window_finish_requeue(idx, !!(next_random() & 1));
            break;
        case 4:
            if (window_slots[idx].lifecycle == SHARED_V4L2_WINDOW_SLOT_QUEUED)
                complete(idx, 1000 + trial_id);
            else shared_v4l2_window_mark_resident(idx, NULL);
            break;
        case 5:
            if (shared_v4l2_window_begin_oldest_eviction(&frame))
                assert(!shared_v4l2_window_finish_eviction(frame.index));
            break;
        }
        check_pins();
    }
    assert(!invariants[SHARED_V4L2_INV_REFCNT_UNDERFLOW]);
    assert(!invariants[SHARED_V4L2_INV_REFCNT_FORCE_DROPPED]);
}

static void claim_boundaries(void)
{
    struct v4l2_buffer meta, before;
    setup(32, 0);
    memset(&meta, 0x5a, sizeof(meta)); before = meta;
    window_lock_calls = 0;
    assert(shared_v4l2_window_claim_next_requeue(0, &meta) == -1);
    assert(window_lock_calls == 1 && !memcmp(&meta, &before, sizeof(meta)));
    assert(shared_v4l2_window_claim_next_requeue(-1, &meta) == -1);
    assert(shared_v4l2_window_claim_next_requeue(32, &meta) == -1);
    assert(shared_v4l2_window_claim_next_requeue(0, NULL) == -1);
    assert(window_lock_calls == 1 && !memcmp(&meta, &before, sizeof(meta)));
    pending(1); pending(7); pending(31);
    assert(shared_v4l2_window_claim_next_requeue(2, &meta) == 7 && meta.index == 7);
    assert(shared_v4l2_window_claim_next_requeue(2, &meta) == 31 && meta.index == 31);
    assert(shared_v4l2_window_claim_next_requeue(2, &meta) == -1);
    shared_v4l2_window_finish_requeue(7, false);
    assert(shared_v4l2_window_claim_next_requeue(8, &meta) == -1); /* No wrap backward. */
    assert(shared_v4l2_window_claim_next_requeue(0, &meta) == 1);
    assert(shared_v4l2_window_claim_next_requeue(0, &meta) == 7);
    setup(32, 0);
    for (int i = 0; i < 32; i++) pending(i);
    for (int i = 0; i < 32; i++)
        assert(shared_v4l2_window_claim_next_requeue(0, &meta) == i && meta.index == (u32)i);
    assert(shared_v4l2_window_claim_next_requeue(0, &meta) == -1);
    setup(0, 0);
    assert(shared_v4l2_window_claim_next_requeue(0, &meta) == -1);
}

static void producer_passes(void)
{
    setup(32, 0);
    window_lock_calls = 0;
    producer_requeue_ready();
    assert(window_lock_calls == 1 && !qbuf_count); /* One scan lock, previously K. */
    pending(1); pending(7); pending(31);
    qbuf_failures[1] = -1; qbuf_failures[7] = 1;
    producer_requeue_ready();
    assert(qbuf_count == 3 && qbuf_log[0].idx == 1 && qbuf_log[1].idx == 7 && qbuf_log[2].idx == 31);
    producer_requeue_ready();
    assert(qbuf_count == 5 && qbuf_log[3].idx == 1 && qbuf_log[4].idx == 7);
    qbuf_failures[1] = 0;
    producer_requeue_ready();
    assert(qbuf_count == 6 && qbuf_log[5].idx == 1);
    window_lock_calls = 0;
    producer_requeue_ready();
    assert(window_lock_calls == 1 && qbuf_count == 6);
    check_pins();
}

static void second_worker(void)
{ active_worker = 2; producer_requeue_ready(); active_worker = 1; }
static void interleaving_and_last_put(void)
{
    setup(8, 0);
    pending(1); pending(4); pending(7);
    active_worker = 1; window_unlock_hook = second_worker;
    producer_requeue_ready();
    assert(qbuf_count == 3);
    assert(qbuf_log[0].worker == 2 && qbuf_log[0].idx == 4);
    assert(qbuf_log[1].worker == 2 && qbuf_log[1].idx == 7);
    assert(qbuf_log[2].worker == 1 && qbuf_log[2].idx == 1);
    check_pins();
    setup(4, 1);
    for (int i = 0; i < 4; i++) complete(i, 200 + i);
    pin(0, true); pin(0, false);
    struct shared_v4l2_window_frame frame;
    struct v4l2_buffer meta;
    assert(shared_v4l2_window_begin_oldest_eviction(&frame) && frame.index == 0);
    check_pins();
    assert(!shared_v4l2_window_finish_eviction(0)); check_pins();
    assert(shared_v4l2_window_claim_next_requeue(0, &meta) == -1);
    shared_v4l2_producer_holder_put(0); check_pins();
    assert(!producer.requeue_work.requests);
    shared_v4l2_producer_holder_put(0); check_pins();
    assert(producer.requeue_work.requests == 1);
    producer_requeue_ready();
    assert(qbuf_count == 1 && qbuf_log[0].idx == 0);
}

static void allocation_snapshot_boundaries(void)
{
    u32 lengths[4] = {99, 99, 99, 99};
    setup(4, 2);
    for (int i = 0; i < 4; i++) {
        struct v4l2_buffer meta = {.index = i, .length = 4096U * (i + 1)};
        shared_v4l2_window_cache_meta(i, &meta);
    }
    assert(shared_v4l2_window_allocation_snapshot(lengths, 3) == -ENOSPC);
    for (int i = 0; i < 4; i++) assert(lengths[i] == 99);
    assert(shared_v4l2_window_allocation_snapshot(lengths, 4) == 4);
    for (int i = 0; i < 4; i++) assert(lengths[i] == 4096U * (u32)(i + 1));
    shared_v4l2_window_reset(0);
    assert(shared_v4l2_window_allocation_snapshot(lengths, 0) == 0);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    if (!strcmp(argv[1], "holder")) holder_boundaries();
    else if (!strcmp(argv[1], "diagnostics")) diagnostics_and_reset();
    else if (!strcmp(argv[1], "random")) random_lifecycle();
    else if (!strcmp(argv[1], "claim")) claim_boundaries();
    else if (!strcmp(argv[1], "producer")) producer_passes();
    else if (!strcmp(argv[1], "interleave")) interleaving_and_last_put();
    else if (!strcmp(argv[1], "allocation")) allocation_snapshot_boundaries();
    else return 2;
    return 0;
}
"""


class KernelWindowBehavior(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which("cc")
        if not compiler:
            raise unittest.SkipTest("cc is required for production window checks")
        temporary = tempfile.TemporaryDirectory(prefix="sharedv4l2-window-")
        cls.addClassCleanup(temporary.cleanup)
        directory = Path(temporary.name)
        (directory / "linux").mkdir()
        (directory / "compat.h").write_text(COMPAT + PRIMITIVES, encoding="utf-8")
        for name in ("atomic", "kernel", "module", "spinlock"):
            (directory / "linux" / f"{name}.h").write_text('#include "compat.h"\n')
        (directory / "linux/types.h").write_text('#include_next <linux/types.h>\n#include "compat.h"\n')
        producer = (CORE / "v4l2-shared-producer.c").read_text(encoding="utf-8")
        holder_put = re.search(r"^void shared_v4l2_producer_holder_put\([^;]*?\)\n\{.*?^\}",
                               producer, re.MULTILINE | re.DOTALL)
        if not holder_put:
            raise AssertionError("Production holder_put wrapper not found")
        counter = re.search(r"^static atomic64_t recycle_inline_fallbacks = .*?;",
                            producer, re.MULTILINE)
        if not counter:
            raise AssertionError("Production fallback diagnostic not found")
        helpers = "\n".join((counter.group(), function(producer, "producer_requeue_ready_mode"),
                             function(producer, "producer_requeue_ready"), holder_put.group()))
        header = (CORE.parent / "include/media/v4l2-shared-adapter.h").read_text(encoding="utf-8")
        source_ops = re.search(r"^struct v4l2_shared_source_ops \{.*?^\};", header,
                               re.MULTILINE | re.DOTALL)
        if not source_ops:
            raise AssertionError("Production source operations not found")
        harness = directory / "behavior.c"
        harness.write_text(HARNESS.replace("/* PRODUCTION_SOURCE_OPS */", source_ops.group())
                           .replace("/* PRODUCER_FUNCTIONS */", helpers), encoding="utf-8")
        cls.binary = directory / "behavior"
        result = subprocess.run(
            [compiler, "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror",
             "-fsanitize=undefined", "-fno-sanitize-recover=all",
             "-I", str(directory), "-I", str(CORE), str(harness), "-o", str(cls.binary)],
            capture_output=True, text=True, timeout=30,
        )
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def run_case(self, name):
        result = subprocess.run([str(self.binary), name], capture_output=True,
                                text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_shared_holders_and_headroom_limit(self): self.run_case("holder")
    def test_force_drop_underflow_and_reset_preserve_scan_count(self): self.run_case("diagnostics")
    def test_random_lifecycle_matches_original_pin_scan(self): self.run_case("random")
    def test_requeue_claim_boundaries_order_and_exclusivity(self): self.run_case("claim")
    def test_producer_retries_next_pass_and_empty_scan_locks_once(self): self.run_case("producer")
    def test_interleaved_workers_and_final_holder_put_schedule(self): self.run_case("interleave")
    def test_allocation_snapshot_capacity_and_lengths(self): self.run_case("allocation")


if __name__ == "__main__":
    unittest.main()
