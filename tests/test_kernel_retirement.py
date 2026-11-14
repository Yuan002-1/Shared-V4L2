#!/usr/bin/env python3
"""Execute private-pool retirement and PI actuation in the production C.

The existing serial shim provides memory allocation and kernel primitives;
pool, history, policy and control decisions are compiled without substitution.
These checks cover backing lifetime and refill exclusion, not real VM mappings,
concurrent kernel execution or camera performance.
"""

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

from test_kernel_fastpath import COMPAT, CORE


HARNESS = r"""
#include <errno.h>
#include <stdio.h>
#include "v4l2-shared-policy.h"
void (*test_mutex_unlocked)(struct mutex *);

static void start(struct shared_v4l2_history *h, int count)
{
    struct shared_v4l2_policy_resize_result result;
    shared_v4l2_history_init(h);
    shared_v4l2_policy_apply_static(h, count, 8, 4096, &result);
    assert(result.error == 0 && result.capacity_after == count);
    assert(h->pool.retiring_slots == 0);
}

static void store(struct shared_v4l2_history *h, int index, u32 sequence)
{
    struct v4l2_buffer meta = { .sequence = sequence, .bytesused = 4 };
    assert(shared_v4l2_history_store_locked(h, index, &meta,
                                           &sequence, sizeof(sequence)) == 4);
}

static void fill(struct shared_v4l2_history *h)
{
    for (int i = 0; i < h->pool.capacity; i++)
        store(h, i, 100 + i);
}

static void invalidate(struct shared_v4l2_history *h, int index)
{
    assert(shared_v4l2_history_invalidate_slot_locked(h, index));
}

static void resize(struct shared_v4l2_history *h, int target, int maximum)
{
    struct shared_v4l2_policy_resize_result result;
    shared_v4l2_policy_resize_locked(h, target, maximum, 4096, &result);
    assert(result.error == 0);
}

static void drain_without_refill(void)
{
    struct shared_v4l2_history h;
    struct shared_v4l2_policy_resize_result result;
    start(&h, 4);
    mutex_lock(&h.lock);
    fill(&h);
    shared_v4l2_policy_resize_locked(&h, 2, 2, 4096, &result);
    assert(result.capacity_before == 4 && result.capacity_after == 4);
    assert(result.released == 0 && h.pool.retiring_slots == 2);
    /* Existing history remains deliverable while the tail drains. */
    assert(shared_v4l2_pool_find_seq_locked(&h.pool, 102) == 2);
    assert(shared_v4l2_pool_find_seq_locked(&h.pool, 103) == 3);
    invalidate(&h, 3);
    assert(h.pool.capacity == 4); /* Invalidation does not hide reclamation. */
    assert(shared_v4l2_pool_find_free_locked(&h.pool) == -1);
    assert(shared_v4l2_pool_trim_retired_locked(&h.pool) == 1);
    assert(h.pool.capacity == 3 && h.pool.retiring_slots == 1);
    assert(!h.pool.slots[3].allocated && !h.pool.slots[3].data);
    invalidate(&h, 2);
    assert(shared_v4l2_pool_find_free_locked(&h.pool) == -1);
    assert(shared_v4l2_pool_trim_retired_locked(&h.pool) == 1);
    assert(h.pool.capacity == 2 && h.pool.retiring_slots == 0);
    invalidate(&h, 0);
    assert(shared_v4l2_pool_find_free_locked(&h.pool) == 0);
    assert(h.pool.release_slots == 2 && h.pool.used == 1);
    mutex_unlock(&h.lock);
    shared_v4l2_history_reset(&h);
}

static void blocked_tail_order(void)
{
    struct shared_v4l2_history h;
    start(&h, 4);
    mutex_lock(&h.lock);
    fill(&h);
    resize(&h, 2, 2);
    invalidate(&h, 2); /* Lower retiring slot returns first. */
    assert(shared_v4l2_pool_trim_retired_locked(&h.pool) == 0);
    assert(h.pool.capacity == 4 && h.pool.retiring_slots == 2);
    assert(h.pool.slots[2].allocated && h.pool.slots[3].valid);
    assert(shared_v4l2_pool_find_free_locked(&h.pool) == -1);
    invalidate(&h, 3);
    assert(shared_v4l2_pool_trim_retired_locked(&h.pool) == 2);
    assert(h.pool.capacity == 2 && h.pool.retiring_slots == 0);
    mutex_unlock(&h.lock);
    shared_v4l2_history_reset(&h);
}

static void payload_and_mapping_protection(void)
{
    struct shared_v4l2_history h;
    void *backing;
    start(&h, 1);
    mutex_lock(&h.lock);
    fill(&h);
    backing = h.pool.slots[0].data;
    resize(&h, 0, 1);
    /* Valid but unmapped history cannot be silently discarded. */
    assert(shared_v4l2_pool_trim_retired_locked(&h.pool) == 0);
    assert(h.pool.slots[0].data == backing && h.pool.used == 1);
    h.pool.slots[0].mapped_idx = 7;
    assert(shared_v4l2_pool_trim_retired_locked(&h.pool) == 0);
    invalidate(&h, 0);
    /* Model a remaining mapping independently of the valid bit. */
    h.pool.slots[0].mapped_idx = 7;
    assert(shared_v4l2_pool_trim_retired_locked(&h.pool) == 0);
    assert(h.pool.slots[0].data == backing && h.pool.capacity == 1);
    h.pool.slots[0].mapped_idx = -1;
    assert(shared_v4l2_pool_trim_retired_locked(&h.pool) == 1);
    assert(h.pool.capacity == 0 && !h.pool.slots[0].data);
    mutex_unlock(&h.lock);
    shared_v4l2_history_reset(&h);
}

static void target_rebound(void)
{
    struct shared_v4l2_history h;
    void *backing;
    start(&h, 4);
    mutex_lock(&h.lock);
    fill(&h);
    backing = h.pool.slots[3].data;
    resize(&h, 2, 2);
    resize(&h, 3, 2); /* Cancel only the lower retiring slot. */
    assert(h.pool.retiring_slots == 1);
    invalidate(&h, 2);
    assert(shared_v4l2_pool_find_free_locked(&h.pool) == 2);
    assert(shared_v4l2_pool_trim_retired_locked(&h.pool) == 0);
    resize(&h, 4, 2); /* No change in allocation; cancel retirement. */
    assert(h.pool.retiring_slots == 0 && h.pool.slots[3].data == backing);
    invalidate(&h, 3);
    assert(shared_v4l2_pool_trim_retired_locked(&h.pool) == 0);
    store(&h, 2, 202);
    assert(shared_v4l2_pool_find_free_locked(&h.pool) == 3);
    assert(h.pool.alloc_slots == 4 && h.pool.release_slots == 0);
    mutex_unlock(&h.lock);
    shared_v4l2_history_reset(&h);
}

static void growth_cancels_retirement(void)
{
    struct shared_v4l2_history h;
    start(&h, 4);
    mutex_lock(&h.lock);
    fill(&h);
    resize(&h, 2, 2);
    resize(&h, 8, 2);
    assert(h.pool.capacity == 6 && h.pool.retiring_slots == 0);
    assert(h.pool.slots[2].valid && h.pool.slots[3].valid);
    assert(h.pool.alloc_slots == 6 && h.pool.release_slots == 0);
    assert(shared_v4l2_pool_find_free_locked(&h.pool) == 4);
    mutex_unlock(&h.lock);
    shared_v4l2_history_reset(&h);
}

static void bounded_retirement(void)
{
    struct shared_v4l2_history h;
    start(&h, 8);
    mutex_lock(&h.lock);
    fill(&h);
    resize(&h, 0, 2);
    assert(h.pool.retiring_slots == 2 && h.pool.capacity == 8);
    resize(&h, 0, 2);
    assert(h.pool.retiring_slots == 2); /* Retries do not accumulate intent. */
    for (int i = 0; i < 8; i++) invalidate(&h, i);
    assert(shared_v4l2_pool_trim_retired_locked(&h.pool) == 2);
    assert(h.pool.capacity == 6 && h.pool.retiring_slots == 0);
    resize(&h, 0, 2);
    assert(h.pool.capacity == 4);
    resize(&h, 0, 0);
    assert(h.pool.capacity == 4);
    resize(&h, 0, 2);
    assert(h.pool.capacity == 2);
    resize(&h, 0, 2);
    assert(h.pool.capacity == 0 && h.pool.release_slots == 8);
    mutex_unlock(&h.lock);
    shared_v4l2_history_reset(&h);
}

static void safety_does_not_reuse_retiring_policy(void)
{
    struct shared_v4l2_history h;
    int index;
    start(&h, 4);
    mutex_lock(&h.lock);
    fill(&h);
    resize(&h, 2, 2);
    invalidate(&h, 2); /* Retiring hole, blocked behind the live tail. */
    assert(shared_v4l2_pool_find_safety_free_locked(&h.pool, 4096, 4) == -ENOSPC);
    index = shared_v4l2_pool_find_safety_free_locked(&h.pool, 4096, 6);
    assert(index == 5 && h.pool.slots[index].safety_only);
    assert(!h.pool.slots[2].safety_only && h.pool.retiring_slots == 2);
    assert(shared_v4l2_pool_find_safety_free_locked(&h.pool, 4096, 6) == index);
    invalidate(&h, 3);
    assert(shared_v4l2_pool_trim_retired_locked(&h.pool) == 2);
    assert(h.pool.capacity == 2 && h.pool.safety_slots == 1);
    assert(h.pool.slots[index].allocated); /* Independent safety lifetime. */
    mutex_unlock(&h.lock);
    shared_v4l2_history_reset(&h);
}

static void zero_step_cancels_pending_retirement(void)
{
    struct shared_v4l2_history h;
    start(&h, 4);
    mutex_lock(&h.lock);
    fill(&h);
    resize(&h, 2, 2);
    assert(h.pool.retiring_slots == 2);
    resize(&h, 0, 0);
    assert(h.pool.capacity == 4 && h.pool.retiring_slots == 0);
    invalidate(&h, 3);
    assert(shared_v4l2_pool_trim_retired_locked(&h.pool) == 0);
    assert(shared_v4l2_pool_find_free_locked(&h.pool) == 3);
    mutex_unlock(&h.lock);
    shared_v4l2_history_reset(&h);
}

static void reset_and_static(void)
{
    struct shared_v4l2_history h;
    struct shared_v4l2_policy_resize_result result;
    start(&h, 4);
    mutex_lock(&h.lock);
    fill(&h);
    resize(&h, 2, 2);
    mutex_unlock(&h.lock);
    shared_v4l2_history_reset(&h);
    assert(h.pool.capacity == 0 && h.pool.retiring_slots == 0);
    for (int i = 0; i < SHARED_V4L2_GHOST_MAX_ENTRIES; i++) {
        assert(!h.pool.slots[i].allocated && !h.pool.slots[i].data);
        assert(h.pool.slots[i].mapped_idx == -1);
    }
    shared_v4l2_policy_apply_static(&h, 8, 8, 4096, &result);
    assert(result.capacity_after == 8 && h.pool.retiring_slots == 0);
    mutex_lock(&h.lock);
    fill(&h);
    invalidate(&h, 7);
    assert(shared_v4l2_pool_find_free_locked(&h.pool) == 7);
    assert(shared_v4l2_pool_trim_retired_locked(&h.pool) == 0);
    mutex_unlock(&h.lock);
    shared_v4l2_history_reset(&h);
}

static struct shared_v4l2_policy_control_config config(void)
{
    return (struct shared_v4l2_policy_control_config) {
        .actuator = {
            .kp_x1000 = 600, .ki_x1000 = 50,
            .integral_limit_x1000 = 64000, .max_step = 2,
            .capacity_limit = 8,
        },
    };
}

static void pi_reclaims_despite_continued_refill(void)
{
    struct shared_v4l2_history h;
    struct shared_v4l2_policy_control_config cfg = config();
    struct shared_v4l2_policy_control_input input = {
        .frame_size = 4096, .history_slots = 1,
    };
    struct shared_v4l2_policy_control_result output;
    start(&h, 4);
    mutex_lock(&h.lock);
    fill(&h);
    mutex_unlock(&h.lock);
    input.history_slots = 4;
    shared_v4l2_policy_control(&h, &cfg, &input, &output);
    assert(output.demand == 4 && !output.actuator.step);
    input.history_slots = 1;
    for (int round = 0; round < 8; round++) {
        shared_v4l2_policy_control(&h, &cfg, &input, &output);
        assert(output.raw_demand == 1 && output.actuator.step >= -2);
        assert(output.demand == (round < 2 ? 4 : 1));
        if (round < 2) assert(!h.pool.retiring_slots && h.pool.capacity == 4);
        mutex_lock(&h.lock);
        /* Consumer drains existing frames while the producer keeps refilling. */
        for (int i = h.pool.capacity - 1; i >= 0; i--) {
            int next;
            if (h.pool.slots[i].valid) invalidate(&h, i);
            shared_v4l2_pool_trim_retired_locked(&h.pool);
            next = shared_v4l2_pool_find_free_locked(&h.pool);
            if (next >= 0) {
                assert(next < h.pool.capacity - h.pool.retiring_slots);
                store(&h, next, 1000 + 32 * round + i);
            }
        }
        mutex_unlock(&h.lock);
    }
    assert(h.pool.capacity == 1 && h.pool.retiring_slots == 0);
    assert(h.pool.release_slots == 3 && h.pool.used == 1);
    shared_v4l2_history_reset(&h);
}

static void controller_rebound(void)
{
    struct shared_v4l2_history h;
    struct shared_v4l2_policy_control_config cfg = config();
    struct shared_v4l2_policy_control_input input = {
        .frame_size = 4096, .history_slots = 1,
    };
    struct shared_v4l2_policy_control_result output;
    start(&h, 4);
    mutex_lock(&h.lock);
    fill(&h);
    mutex_unlock(&h.lock);
    input.history_slots = 4;
    shared_v4l2_policy_control(&h, &cfg, &input, &output);
    input.history_slots = 1;
    for (int i = 0; i < 2; i++) {
        shared_v4l2_policy_control(&h, &cfg, &input, &output);
        assert(output.raw_demand == 1 && output.demand == 4);
        assert(!output.actuator.step && !h.pool.retiring_slots);
    }
    shared_v4l2_policy_control(&h, &cfg, &input, &output);
    assert(output.actuator.step == -2 && h.pool.retiring_slots == 2);
    input.history_slots = 4;
    shared_v4l2_policy_control(&h, &cfg, &input, &output);
    assert(output.actuator.step == 0 && h.pool.retiring_slots == 0);
    input.history_slots = 8;
    shared_v4l2_policy_control(&h, &cfg, &input, &output);
    assert(output.actuator.step == 2 && h.pool.capacity == 6);
    assert(h.pool.retiring_slots == 0);
    shared_v4l2_history_reset(&h);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    if (!strcmp(argv[1], "drain")) drain_without_refill();
    else if (!strcmp(argv[1], "tail")) blocked_tail_order();
    else if (!strcmp(argv[1], "protection")) payload_and_mapping_protection();
    else if (!strcmp(argv[1], "rebound")) target_rebound();
    else if (!strcmp(argv[1], "growth")) growth_cancels_retirement();
    else if (!strcmp(argv[1], "bounded")) bounded_retirement();
    else if (!strcmp(argv[1], "safety")) safety_does_not_reuse_retiring_policy();
    else if (!strcmp(argv[1], "zero_step")) zero_step_cancels_pending_retirement();
    else if (!strcmp(argv[1], "reset")) reset_and_static();
    else if (!strcmp(argv[1], "pi")) pi_reclaims_despite_continued_refill();
    else if (!strcmp(argv[1], "controller_rebound")) controller_rebound();
    else return 2;
    return 0;
}
"""


class KernelRetirementBehavior(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which("cc")
        if not compiler:
            raise unittest.SkipTest("cc is required for production C retirement checks")
        temporary = tempfile.TemporaryDirectory(prefix="sharedv4l2-retirement-")
        cls.addClassCleanup(temporary.cleanup)
        directory = Path(temporary.name)
        (directory / "linux").mkdir()
        (directory / "trace/events").mkdir(parents=True)
        (directory / "compat.h").write_text(COMPAT + "\n#include <limits.h>\n")
        for name in ("kernel", "string", "spinlock", "mutex", "vmalloc",
                     "math64", "bitmap"):
            (directory / "linux" / f"{name}.h").write_text('#include "compat.h"\n')
        (directory / "linux/types.h").write_text(
            '#include_next <linux/types.h>\n#include "compat.h"\n'
        )
        # Only trace enum values are stubbed; policy event generation still runs.
        events = sorted(set(re.findall(
            r"V4L2_SHARED_EV_\w+", (CORE / "v4l2-shared-policy.c").read_text()
        )))
        (directory / "trace/events/v4l2_shared.h").write_text(
            "\n".join(f"#define {event} {index}" for index, event in enumerate(events))
            + "\n"
        )
        harness = directory / "retirement.c"
        harness.write_text(HARNESS)
        cls.binary = directory / "retirement"
        sources = [CORE / f"v4l2-shared-{name}.c" for name in
                   ("pool", "history", "control", "policy")]
        result = subprocess.run(
            [compiler, "-std=gnu11", "-Wall", "-Wextra", "-Werror",
             "-Wno-sign-compare", "-I", str(directory), "-I", str(CORE),
             str(harness), *map(str, sources), "-o", str(cls.binary)],
            capture_output=True, text=True, timeout=30,
        )
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def run_case(self, name):
        result = subprocess.run([str(self.binary), name], capture_output=True,
                                text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_retiring_slots_drain_without_becoming_copy_destinations(self):
        self.run_case("drain")

    def test_out_of_order_returns_wait_for_the_contiguous_tail(self):
        self.run_case("tail")

    def test_valid_or_mapped_payload_is_never_freed(self):
        self.run_case("protection")

    def test_target_rebound_cancels_only_the_unneeded_retirement(self):
        self.run_case("rebound")

    def test_growth_cancels_retirement_without_losing_existing_history(self):
        self.run_case("growth")

    def test_retirement_and_release_obey_maximum_step(self):
        self.run_case("bounded")

    def test_safety_allocator_does_not_repurpose_a_retiring_policy_slot(self):
        self.run_case("safety")

    def test_zero_adjustment_budget_cancels_pending_retirement(self):
        self.run_case("zero_step")

    def test_reset_clears_retirement_and_static_capacity_remains_reusable(self):
        self.run_case("reset")

    def test_real_pi_policy_reclaims_while_producer_keeps_refilling(self):
        self.run_case("pi")

    def test_real_pi_cancels_pending_retirement_after_demand_rebound(self):
        self.run_case("controller_rebound")



class RetirementIntegrationBoundary(unittest.TestCase):
    """Check integration points beyond the serial pool model above."""

    def test_qbuf_reclaims_only_after_private_mapping_is_removed(self):
        source = (CORE / "v4l2-shared-adapter.c").read_text()
        start = source.index("static int adapter_private_history_release_mapping_idx(")
        end = source.index("static void adapter_private_history_release_mappings(", start)
        release = source[start:end]
        failed_unbind = re.search(r"if \(remap_ret\)\s+return remap_ret;", release)
        self.assertIsNotNone(failed_unbind)
        invalidation = release.index("adapter_private_history_invalidate_slot_locked")
        trim = release.index("shared_v4l2_pool_trim_retired_locked")
        self.assertLess(failed_unbind.end(), invalidation)
        self.assertLess(invalidation, trim)

    def test_copy_gc_trims_after_expiring_only_unmapped_nonlive_history(self):
        source = (CORE / "v4l2-shared-copy.c").read_text()
        start = source.index("void shared_v4l2_copy_reclaim_nonlive(")
        end = source.index("bool shared_v4l2_copy_fixed_publish(", start)
        reclaim = source[start:end]
        self.assertRegex(reclaim, r"shared_v4l2_semantics_contains\([^;]+\)\s+continue;")
        self.assertIn("slot->mapped_idx < 0", reclaim)
        self.assertLess(reclaim.index("copy_invalidate_slot_locked"),
                        reclaim.index("shared_v4l2_pool_trim_retired_locked"))


if __name__ == "__main__":
    unittest.main()
