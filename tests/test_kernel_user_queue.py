#!/usr/bin/env python3
"""Serial production-C queue checks; no real kernel concurrency or wakeups.

Reuse the fastpath primitive shim, adding only bitops.  The reference selector
walks state fields independently of ready_mask and the production bit selector.
"""

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

from test_kernel_fastpath import COMPAT, CORE


BITOPS = r"""
#undef static_assert
#define static_assert(expr, ...) _Static_assert(expr, #expr)
#define BIT(bit) (1UL << (bit))
#define GENMASK(high,low) ((~0UL << (low)) & (~0UL >> (BITS_PER_LONG-1-(high))))
static inline unsigned long __ffs(unsigned long bits)
{ assert(bits); return __builtin_ctzl(bits); }
"""

HARNESS = r"""
#include <errno.h>
#include <stdio.h>
#include "v4l2-shared-user-buffer.h"
void (*test_mutex_unlocked)(struct mutex *);

static bool is_ready(const struct shared_v4l2_user_buffer_queue *q, int idx)
{ return q->buffers[idx].queued && !q->buffers[idx].transition; }

static void check(struct shared_v4l2_user_buffer_queue *q)
{
    unsigned long expected = 0;
    bool available = false;
    assert(!q->lock);
    for (int i = 0; i < 32; i++) {
        assert(!q->buffers[i].queued || !q->buffers[i].transition);
        if (is_ready(q, i)) expected |= 1UL << i;
    }
    assert(q->ready_mask == expected);
    assert(!shared_v4l2_user_queue_available(q, -1));
    for (int count = 0; count <= 32; count++) {
        if (count && is_ready(q, count - 1)) available = true;
        assert(shared_v4l2_user_queue_available(q, count) == available);
    }
    assert(shared_v4l2_user_queue_available(q, 33) == available);
}

static void enqueue(struct shared_v4l2_user_buffer_queue *q, int idx)
{ shared_v4l2_user_queue_finish_return(q, 32, idx); check(q); }

static void reset(struct shared_v4l2_user_buffer_queue *q)
{
    unsigned long flags;
    spin_lock_irqsave(&q->lock, flags);
    shared_v4l2_user_queue_reset_locked(q);
    spin_unlock_irqrestore(&q->lock, flags);
    check(q);
    assert(q->next_idx == 0 && q->ready_mask == 0);
    for (int i = 0; i < 32; i++) {
        assert(!q->buffers[i].queued && !q->buffers[i].transition);
        assert(q->buffers[i].backing_kind == SHARED_V4L2_USER_BACKING_NONE);
        assert(q->buffers[i].backing_idx == -1 && !q->buffers[i].holder_valid);
    }
}

static void lifecycle(void)
{
    struct shared_v4l2_user_buffer_queue q;
    enum shared_v4l2_user_backing_kind kind;
    int backing;
    shared_v4l2_user_queue_init(&q);
    check(&q);
    assert(shared_v4l2_user_queue_claim(&q, 0, 0, -1, false) == -ENOBUFS);
    assert(shared_v4l2_user_queue_begin_return(&q, 0, 0, &kind, &backing) == -EINVAL);
    assert(!shared_v4l2_user_queue_finish_return(&q, 0, 31));
    check(&q); /* Outside count is recorded, but cannot produce a wake edge. */
    assert(!shared_v4l2_user_queue_available(&q, 31));
    assert(shared_v4l2_user_queue_available(&q, 32));
    assert(!shared_v4l2_user_queue_rollback(&q, 8, 31));
    assert(shared_v4l2_user_queue_finish_return(&q, 8, 0));
    assert(!shared_v4l2_user_queue_finish_return(&q, 8, 1));
    check(&q);
    reset(&q);

    assert(shared_v4l2_user_queue_begin_return(&q, 32, 31, &kind, &backing) == 0);
    assert(kind == SHARED_V4L2_USER_BACKING_NONE && backing == -1);
    check(&q);
    assert(shared_v4l2_user_queue_finish_return(&q, 32, 31));
    assert(!shared_v4l2_user_queue_finish_return(&q, 32, 31));
    assert(shared_v4l2_user_queue_begin_return(&q, 32, 31, &kind, &backing) == -EINVAL);
    assert(shared_v4l2_user_queue_claim(&q, 32, 8, 31, false) == 31);
    assert(q.next_idx == 0);
    check(&q);
    assert(shared_v4l2_user_queue_begin_return(&q, 32, 31, &kind, &backing) == -EBUSY);
    shared_v4l2_user_queue_commit(&q, 31, SHARED_V4L2_USER_BACKING_PRIVATE, 17);
    check(&q);
    assert(shared_v4l2_user_queue_begin_return(&q, 32, 31, &kind, &backing) == 0);
    assert(kind == SHARED_V4L2_USER_BACKING_PRIVATE && backing == 17);
    check(&q);
    assert(shared_v4l2_user_queue_begin_return(&q, 32, 31, &kind, &backing) == -EBUSY);
    assert(shared_v4l2_user_queue_finish_return(&q, 32, 31));
    assert(shared_v4l2_user_queue_claim(&q, 32, 8, -1, false) == 31);
    assert(shared_v4l2_user_queue_rollback(&q, 32, 31));
    assert(!shared_v4l2_user_queue_rollback(&q, 32, 31));
    check(&q);
    reset(&q);
}

static void failed_return(void)
{
    for (int source = SHARED_V4L2_USER_BACKING_NONE;
         source <= SHARED_V4L2_USER_BACKING_PRIVATE; source++) {
        struct shared_v4l2_user_buffer_queue q, before;
        enum shared_v4l2_user_backing_kind kind;
        int backing;
        shared_v4l2_user_queue_init(&q);
        if (source != SHARED_V4L2_USER_BACKING_NONE) {
            enqueue(&q, 7);
            assert(shared_v4l2_user_queue_claim(&q, 10, 4, 7, false) == 7);
            shared_v4l2_user_queue_commit(&q, 7, source, 2);
            q.buffers[7].holder_valid = true;
            q.buffers[7].holder_producer_seq = 123;
            q.buffers[7].holder_dq_ns = 456;
        }
        before = q;
        assert(shared_v4l2_user_queue_begin_return(&q, 10, 7,
                                                  &kind, &backing) == 0);
        assert((int)kind == source && q.buffers[7].transition);
        /* Failed unbinding must not publish a free index or lose its holder. */
        shared_v4l2_user_queue_cancel_return(&q, 7);
        assert(!memcmp(&q, &before, sizeof(q)));
        check(&q);
        shared_v4l2_user_queue_cancel_return(&q, -1);
        shared_v4l2_user_queue_cancel_return(&q, 32);
        assert(!memcmp(&q, &before, sizeof(q)));
        /* A subsequent successful QBUF can still return this same backing. */
        assert(shared_v4l2_user_queue_begin_return(&q, 10, 7,
                                                  &kind, &backing) == 0);
        assert((int)kind == source);
        assert(backing == (source == SHARED_V4L2_USER_BACKING_NONE ? -1 : 2));
        assert(shared_v4l2_user_queue_finish_return(&q, 10, 7));
        assert(!q.buffers[7].holder_valid);
        assert(shared_v4l2_user_queue_claim(&q, 10, 4, 7, false) == 7);
        check(&q);
    }
}

static int reference(const struct shared_v4l2_user_buffer_queue *q,
                     int count, int hardware, int preferred, bool private)
{
    int n = count < 0 ? 0 : count > 32 ? 32 : count;
    if (!n) return -ENOBUFS;
    if (preferred >= 0 && preferred < n && is_ready(q, preferred)) return preferred;
    if (private && n > hardware) {
        int low = hardware < 0 ? 0 : hardware;
        int candidate = q->next_idx;
        /* Independent mathematical wrap, including starts below private range. */
        while (candidate < low) candidate += n - low;
        while (candidate >= n) candidate -= n - low;
        for (int i = 0; i < n - low; i++) {
            if (is_ready(q, candidate)) return candidate;
            if (++candidate == n) candidate = low;
        }
    }
    int start = q->next_idx < 0 ? 0 : q->next_idx >= n ? n - 1 : q->next_idx;
    for (int i = 0; i < n; i++) {
        int candidate = (start + i) % n;
        if (is_ready(q, candidate)) return candidate;
    }
    return -EAGAIN;
}

static int trial_id = -1;
static int compare_claim(struct shared_v4l2_user_buffer_queue *q,
                         int count, int hardware, int preferred, bool private)
{
    struct shared_v4l2_user_buffer_queue before = *q;
    int expected = reference(q, count, hardware, preferred, private);
    int got = shared_v4l2_user_queue_claim(q, count, hardware, preferred, private);
    bool valid = got == expected;
    if (valid && got < 0) valid = !memcmp(&before, q, sizeof(*q));
    else if (valid) {
        int n = count > 32 ? 32 : count;
        valid = !q->buffers[got].queued && q->buffers[got].transition &&
                q->next_idx == (got + 1) % n &&
                q->ready_mask == (before.ready_mask & ~(1UL << got));
        for (int i = 0; i < 32; i++)
            if (i != got && memcmp(&before.buffers[i], &q->buffers[i],
                                  sizeof(q->buffers[i]))) valid = false;
    }
    if (!valid) {
        fprintf(stderr, "seed=0x594c3201 trial=%d count=%d hardware=%d preferred=%d "
                "private=%d next_idx=%d ready=0x%lx expected=%d actual=%d "
                "after_next=%d after_ready=0x%lx\n", trial_id, count, hardware,
                preferred, private, before.next_idx, before.ready_mask,
                expected, got, q->next_idx, q->ready_mask);
        abort();
    }
    check(q);
    return got;
}

static void ordering(void)
{
    struct shared_v4l2_user_buffer_queue q;
    shared_v4l2_user_queue_init(&q);
    for (int i = 0; i < 12; i++) enqueue(&q, i);
    assert(compare_claim(&q, 12, 4, -1, true) == 8); /* Preserve old rotation. */
    reset(&q);
    enqueue(&q, 0); enqueue(&q, 5); enqueue(&q, 7);
    assert(compare_claim(&q, 8, 6, 0, false) == 0); /* Reach next_idx=1 normally. */
    assert(compare_claim(&q, 8, 6, -1, true) == 7); /* Old signed remainder chose 5. */
    assert(compare_claim(&q, 8, 6, -1, true) == 5); /* Fall back when private empty. */
    reset(&q);
    enqueue(&q, 2); enqueue(&q, 7); enqueue(&q, 31);
    q.next_idx = 8;
    assert(compare_claim(&q, 32, 8, 2, true) == 2); /* Preferred overrides private. */
    assert(compare_claim(&q, 32, 8, -1, false) == 7);
    assert(compare_claim(&q, 32, 8, -1, false) == 31);
    enqueue(&q, 2); enqueue(&q, 7);
    q.next_idx = 30;
    assert(compare_claim(&q, 32, 8, -1, false) == 2); /* Wrap across zero. */
    reset(&q);
}

static u32 random_state = 0x594c3201;
static u32 next_random(void)
{ random_state = random_state * 1664525U + 1013904223U; return random_state; }

static void differential(void)
{
    for (int trial = 0; trial < 10000; trial++) {
        struct shared_v4l2_user_buffer_queue q;
        enum shared_v4l2_user_backing_kind kind;
        int backing;
        trial_id = trial;
        shared_v4l2_user_queue_init(&q);
        for (int i = 0; i < 32; i++) {
            int mode = trial % 8 == 0 ? 0 : trial % 8 == 1 ? 1 :
                       trial % 8 == 2 ? (i == 31) : (int)(next_random() % 5);
            if (mode >= 1 && mode <= 3) {
                enqueue(&q, i);
                if (mode >= 2) {
                    assert(shared_v4l2_user_queue_claim(&q, 32, 8, i, false) == i);
                    if (mode == 3)
                        shared_v4l2_user_queue_commit(&q, i, SHARED_V4L2_USER_BACKING_HW, i);
                }
            } else if (mode == 4)
                assert(shared_v4l2_user_queue_begin_return(&q, 32, i, &kind, &backing) == 0);
        }
        q.next_idx = next_random() % 32;
        check(&q);
        int count = (int)(next_random() % 35) - 1;
        int hardware = (int)(next_random() % 35) - 1;
        int preferred = (int)(next_random() % 36) - 2;
        bool private = !!(next_random() & 1);
        compare_claim(&q, count, hardware, preferred, private);
    }
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    if (!strcmp(argv[1], "lifecycle")) lifecycle();
    else if (!strcmp(argv[1], "failed_return")) failed_return();
    else if (!strcmp(argv[1], "ordering")) ordering();
    else if (!strcmp(argv[1], "differential")) differential();
    else return 2;
    return 0;
}
"""


class KernelUserQueueBehavior(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which("cc")
        if not compiler:
            raise unittest.SkipTest("cc is required for production C queue checks")
        temporary = tempfile.TemporaryDirectory(prefix="sharedv4l2-user-queue-")
        cls.addClassCleanup(temporary.cleanup)
        directory = Path(temporary.name)
        (directory / "linux").mkdir()
        (directory / "compat.h").write_text(COMPAT + BITOPS, encoding="utf-8")
        for name in ("types", "spinlock", "kernel", "string", "bitops"):
            (directory / "linux" / f"{name}.h").write_text('#include "compat.h"\n')
        harness = directory / "behavior.c"
        harness.write_text(HARNESS, encoding="utf-8")
        cls.binary = directory / "behavior"
        result = subprocess.run(
            [compiler, "-std=gnu11", "-Wall", "-Wextra", "-Werror",
             "-fsanitize=undefined", "-fno-sanitize-recover=all",
             "-I", str(directory), "-I", str(CORE), str(harness),
             str(CORE / "v4l2-shared-user-buffer.c"), "-o", str(cls.binary)],
            capture_output=True, text=True, timeout=30,
        )
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def run_case(self, name):
        result = subprocess.run([str(self.binary), name], capture_output=True,
                                text=True, timeout=15)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_lifecycle_and_availability_edges(self):
        self.run_case("lifecycle")

    def test_preferred_ring_and_private_rotation(self):
        self.run_case("ordering")

    def test_failed_unbind_preserves_holder_and_allows_qbuf_retry(self):
        self.run_case("failed_return")

    def test_sparse_full_and_random_states_match_linear_reference(self):
        self.run_case("differential")

    def test_adapter_release_resets_queue_under_lock(self):
        source = (CORE / "v4l2-shared-adapter.c").read_text(encoding="utf-8")
        body = re.search(r"^static void adapter_user_buffers_release_all\([^;]*?\)\n"
                         r"\{.*?^\}", source, re.MULTILINE | re.DOTALL)
        self.assertIsNotNone(body)
        body = body.group()
        lock = body.index("spin_lock_irqsave(&a->user_queue.lock, flags)")
        reset = body.index("shared_v4l2_user_queue_reset_locked(&a->user_queue)")
        unlock = body.index("spin_unlock_irqrestore(&a->user_queue.lock, flags)")
        self.assertLess(lock, reset)
        self.assertLess(reset, unlock)


if __name__ == "__main__":
    unittest.main()
