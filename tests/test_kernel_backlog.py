#!/usr/bin/env python3
"""Execute the default backlog policy, PI and storage logic in production C.

Serial userspace stubs replace locks and allocation only; these tests do not
claim physical camera, DMA, or concurrent VMA coverage.
"""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

from test_kernel_fastpath import COMPAT, CORE

HARNESS = r'''
#include <limits.h>
#include <stdio.h>
#include "v4l2-shared-policy.h"
#include "v4l2-shared-semantics.h"
void (*test_mutex_unlocked)(struct mutex *);
static const struct shared_v4l2_policy_control_config cfg = {
    .actuator = {.kp_x1000 = 600, .ki_x1000 = 50,
        .integral_limit_x1000 = 12000, .max_step = 2, .capacity_limit = 8},
};
static struct shared_v4l2_policy_control_result settle(
    struct shared_v4l2_history *h, int observed, int holder)
{
    struct shared_v4l2_policy_control_result r;
    struct shared_v4l2_policy_control_input in = {
        .history_slots = observed, .holder_reserve = holder, .frame_size = 4096,
    };
    shared_v4l2_policy_control(h, &cfg, &in, &r);
    assert(!r.resize.error);
    assert(abs(r.actuator.step) <= 2);
    assert(r.demand >= 0 && r.demand <= 8);
    return r;
}
static void bounds(void)
{
    int values[] = {INT_MIN, -1, 0, 1, 8, 32, INT_MAX};
    for (unsigned l=0;l<sizeof(values)/sizeof(*values);l++)
        for (unsigned d=0;d<sizeof(values)/sizeof(*values);d++)
            for (unsigned h=0;h<sizeof(values)/sizeof(*values);h++) {
                long long limit = values[l] < 0 ? 0 : values[l];
                long long a = values[d] < 0 ? 0 : values[d];
                long long b = values[h] < 0 ? 0 : values[h];
                long long expected = a + b > limit ? limit : a + b;
                assert(shared_v4l2_control_backlog_demand(values[d], values[h],
                       values[l]) == expected);
            }
}
static void unclassified_observations(void)
{
    struct shared_v4l2_history h;
    shared_v4l2_history_init(&h);
    /* No producer generation or intervening QBUF proof is needed. */
    for (int i=0;i<8;i++) {
        shared_v4l2_history_observe_success(&h, 1, 2);
        assert(shared_v4l2_policy_observe_dq(&h, 8) == (i == 7));
    }
    assert(h.period_history_hits == 8 && h.period_ordered_skips == 16);
    assert(h.history_used == 8 && h.ordered_skips == 16 && !h.pool.capacity);
    struct shared_v4l2_policy_control_result r = settle(&h, 6, 0);
    assert(r.demand == 6 && r.history_target == 6 && r.history_hits == 8);
    assert(r.ordered_skips == 16);
    assert(r.resize.allocated == 2 && h.pool.capacity == 2);
    assert(!h.period_history_hits && !h.period_ordered_skips);
    shared_v4l2_history_reset(&h);
}
static void feedback_is_not_demand(void)
{
    struct shared_v4l2_history h;
    shared_v4l2_history_init(&h);
    mutex_lock(&h.lock);
    for (int i=0;i<100;i++)
        shared_v4l2_history_note_slot_full_locked(&h);
    mutex_unlock(&h.lock);
    struct shared_v4l2_policy_control_result r = settle(&h, 3, 0);
    assert(r.demand == 3 && r.slot_full_misses == 100);
    r = settle(&h, 3, 0);
    assert(r.demand == 3 && r.slot_full_misses == 0);
    r = settle(&h, 0, 2);
    assert(r.raw_demand == 2 && r.demand == 3 && r.history_target == 0);
    r = settle(&h, 0, 2);
    assert(r.demand == 3);
    r = settle(&h, 0, 2);
    assert(r.demand == 2);
    shared_v4l2_history_reset(&h);
}
static void grow_then_shrink(void)
{
    struct shared_v4l2_history h;
    shared_v4l2_history_init(&h);
    assert(settle(&h, 8, 0).resize.allocated == 2);
    for (int i=0;i<20;i++) settle(&h, 8, 0);
    assert(h.pool.capacity == 8);
    assert(settle(&h, 0, 0).resize.released == 0);
    assert(settle(&h, 0, 0).resize.released == 0);
    assert(settle(&h, 0, 0).resize.released == 2);
    for (int i=0;i<20;i++) settle(&h, 0, 0);
    assert(h.pool.capacity == 0);
    shared_v4l2_history_reset(&h);
}
static void idle_retains_and_resize_protects(void)
{
    struct shared_v4l2_history h;
    struct v4l2_buffer meta = {.sequence = 100, .bytesused = 4};
    u32 payload = 100;
    shared_v4l2_history_init(&h);
    for (int i=0;i<20;i++) settle(&h, 8, 0);
    mutex_lock(&h.lock);
    assert(shared_v4l2_history_store_locked(&h, 7, &meta, &payload, 4) == 4);
    h.pool.slots[7].mapped_idx = 3;
    mutex_unlock(&h.lock);
    for (int i=0;i<SHARED_V4L2_DEMAND_CONFIRM_ROUNDS-1;i++) {
        assert(settle(&h, 0, 0).demand == 8);
        assert(h.pool.retiring_slots == 0);
    }
    assert(settle(&h, 0, 0).resize.released == 0);
    assert(h.pool.retiring_slots == 2);
    assert(h.pool.slots[7].valid && h.pool.slots[7].mapped_idx == 3);
    mutex_lock(&h.lock);
    h.pool.slots[7].mapped_idx = -1;
    assert(shared_v4l2_history_invalidate_slot_locked(&h, 7));
    assert(shared_v4l2_pool_trim_retired_locked(&h.pool) == 2);
    mutex_unlock(&h.lock);
    for (int i=0;i<20;i++) settle(&h, 0, 0);
    assert(h.pool.capacity == 0);
    shared_v4l2_history_reset(&h);
}
static void reset_retains_default_policy(void)
{
    struct shared_v4l2_history h;
    shared_v4l2_history_init(&h);
    assert(settle(&h, 7, 0).resize.allocated == 2);
    h.control_last_ns = 1234;
    shared_v4l2_history_observe_success(&h, 3, 5);
    assert(!shared_v4l2_policy_observe_dq(&h, 8));
    shared_v4l2_history_reset(&h);
    assert(h.control_last_ns == 1234);
    assert(!h.pool.capacity && !h.control_count);
    assert(!h.period_history_hits && !h.period_ordered_skips);
    assert(settle(&h, 7, 0).resize.allocated == 2);
    shared_v4l2_history_reset(&h);
}
int main(int argc, char **argv) {
    assert(argc == 2);
    if (!strcmp(argv[1], "bounds")) bounds();
    else if (!strcmp(argv[1], "observations")) unclassified_observations();
    else if (!strcmp(argv[1], "feedback")) feedback_is_not_demand();
    else if (!strcmp(argv[1], "adapt")) grow_then_shrink();
    else if (!strcmp(argv[1], "idle")) idle_retains_and_resize_protects();
    else if (!strcmp(argv[1], "old")) reset_retains_default_policy();
    else return 2;
    return 0;
}
'''

class KernelBacklogBehavior(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which("cc")
        if not compiler:
            raise unittest.SkipTest("cc required for production C checks")
        temporary = tempfile.TemporaryDirectory(prefix="sharedv4l2-backlog-")
        cls.addClassCleanup(temporary.cleanup)
        directory = Path(temporary.name)
        (directory / "linux").mkdir()
        (directory / "trace/events").mkdir(parents=True)
        (directory / "compat.h").write_text(COMPAT + "\n#include <limits.h>\n")
        for name in ("kernel", "string", "spinlock", "mutex", "vmalloc",
                     "math64", "bitmap", "timekeeping"):
            (directory / "linux" / f"{name}.h").write_text('#include "compat.h"\n')
        (directory / "linux/types.h").write_text(
            '#include_next <linux/types.h>\n#include "compat.h"\n')
        (directory / "linux/kconfig.h").write_text('#define IS_ENABLED(x) 1\n')
        events = sorted(set(re.findall(
            r"V4L2_SHARED_EV_\w+", (CORE / "v4l2-shared-policy.c").read_text())))
        (directory / "trace/events/v4l2_shared.h").write_text(
            "\n".join(f"#define {e} {i}" for i, e in enumerate(events)) + "\n")
        source = directory / "backlog.c"
        source.write_text(HARNESS)
        cls.binary = directory / "backlog"
        sources = [CORE / f"v4l2-shared-{name}.c" for name in
                   ("pool", "history", "control", "policy")]
        result = subprocess.run(
            [compiler, "-std=gnu11", "-Wall", "-Wextra", "-Werror",
             "-Wno-sign-compare", "-I", str(directory), "-I", str(CORE),
             "-I", str(CORE.parent / "include"), str(source),
             *map(str, sources), "-o", str(cls.binary)],
            capture_output=True, text=True, timeout=30)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def run_case(self, name):
        result = subprocess.run([str(self.binary), name], capture_output=True,
                                text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_slot_demand_clamps_and_cannot_overflow(self): self.run_case("bounds")
    def test_slow_requests_enter_pi_without_generation_match(self): self.run_case("observations")
    def test_feedback_counts_are_not_added_to_slot_demand(self): self.run_case("feedback")
    def test_pi_allocates_and_reclaims_multiple_slots(self): self.run_case("adapt")
    def test_shrink_preserves_live_backing_until_return(self): self.run_case("idle")
    def test_stream_reset_keeps_default_backlog_policy(self): self.run_case("old")

if __name__ == "__main__": unittest.main()
