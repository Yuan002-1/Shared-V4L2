#!/usr/bin/env python3
"""Production C regressions for delivery feedback without catch-up classification.

The historical filename is retained so the existing focused test entry still
runs these checks. Producer-generation and QBUF-pair evidence no longer exists.
"""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from test_kernel_fastpath import COMPAT, CORE


def extract_function(source, signature):
    start = source.index(signature)
    opening = source.index("{", start)
    depth = 1
    end = opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


def compile_harness(test_class, harness, name, extra_sources=()):
    compiler = shutil.which("cc")
    if not compiler:
        raise unittest.SkipTest("cc required for production C checks")
    temporary = tempfile.TemporaryDirectory(prefix=f"sharedv4l2-{name}-")
    test_class.addClassCleanup(temporary.cleanup)
    directory = Path(temporary.name)
    (directory / "linux").mkdir()
    (directory / "compat.h").write_text(COMPAT + "\n#include <limits.h>\n")
    for header in ("kernel", "string", "spinlock", "mutex", "vmalloc",
                   "math64", "bitmap", "timekeeping"):
        (directory / "linux" / f"{header}.h").write_text('#include "compat.h"\n')
    (directory / "linux/types.h").write_text(
        '#include_next <linux/types.h>\n#include "compat.h"\n')
    (directory / "linux/kconfig.h").write_text('#define IS_ENABLED(x) 1\n')
    source = directory / f"{name}.c"
    source.write_text(harness)
    test_class.binary = directory / name
    sources = [CORE / f"v4l2-shared-{part}.c" for part in
               ("pool", "history", "control", "policy", *extra_sources)]
    result = subprocess.run(
        [compiler, "-std=gnu11", "-Wall", "-Wextra", "-Werror",
         "-Wno-sign-compare", "-I", str(directory), "-I", str(CORE),
         "-I", str(CORE.parent / "include"), str(source),
         *map(str, sources), "-o", str(test_class.binary)],
        capture_output=True, text=True, timeout=30)
    if result.returncode:
        raise AssertionError(result.stdout + result.stderr)


HARNESS = r'''
#include <stdio.h>
#include "v4l2-shared-policy.h"
void (*test_mutex_unlocked)(struct mutex *);

static void every_delivery_counts(void)
{
    struct shared_v4l2_history h;
    shared_v4l2_history_init(&h);
    /* Mixed shared/history delivery outcomes need no timing or QBUF proof. */
    u32 hits[] = {0, 1, 1, 0, 1, 0, 0, 1};
    u32 skips[] = {0, 3, 0, 1, 0, 2, 0, 0};
    for (int i = 0; i < 8; i++) {
        shared_v4l2_history_observe_success(&h, hits[i], skips[i]);
        assert(shared_v4l2_policy_observe_dq(&h, 8) == (i == 7));
    }
    assert(h.history_used == 4 && h.period_history_hits == 4);
    assert(h.ordered_skips == 6 && h.period_ordered_skips == 6);
    assert(h.control_count == 0 && h.control_ticks == 1);
    shared_v4l2_history_reset(&h);
}
static void feedback_saturates(void)
{
    struct shared_v4l2_history h;
    shared_v4l2_history_init(&h);
    shared_v4l2_history_observe_success(&h, U32_MAX, U32_MAX);
    shared_v4l2_history_observe_success(&h, 8, 4);
    assert(h.period_history_hits == U32_MAX);
    assert(h.period_ordered_skips == U32_MAX);
    assert(h.history_used == (u64)U32_MAX + 8);
    assert(h.ordered_skips == (u64)U32_MAX + 4);
    h.period_slot_full = U32_MAX;
    shared_v4l2_history_note_slot_full_locked(&h);
    assert(h.period_slot_full == U32_MAX && h.slot_full_misses == 1);
    assert(!h.control_count && !h.control_ticks);
    shared_v4l2_history_reset(&h);
}
static void settlement_keeps_total_feedback(void)
{
    struct shared_v4l2_history h;
    struct shared_v4l2_policy_control_result r;
    const struct shared_v4l2_policy_control_config config = {
        .actuator = {.kp_x1000=600, .ki_x1000=50,
          .integral_limit_x1000=12000, .capacity_limit=8, .max_step=2},
    };
    const struct shared_v4l2_policy_control_input input = {
        .history_slots=0, .holder_reserve=0, .frame_size=4096,
    };
    shared_v4l2_history_init(&h);
    shared_v4l2_history_observe_success(&h, 4, 6);
    shared_v4l2_history_note_slot_full_locked(&h);
    shared_v4l2_policy_control(&h, &config, &input, &r);
    assert(r.history_hits == 4 && r.ordered_skips == 6);
    assert(r.slot_full_misses == 1 && !r.demand && !h.pool.capacity);
    assert(!h.period_history_hits && !h.period_ordered_skips && !h.period_slot_full);
    assert(h.history_used == 4 && h.ordered_skips == 6 && h.slot_full_misses == 1);
    shared_v4l2_history_reset(&h);
}
int main(int argc, char **argv)
{
    assert(argc == 2);
    if (!strcmp(argv[1], "delivery")) every_delivery_counts();
    else if (!strcmp(argv[1], "saturate")) feedback_saturates();
    else if (!strcmp(argv[1], "settle")) settlement_keeps_total_feedback();
    else return 2;
    return 0;
}
'''


class KernelDeliveryFeedback(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compile_harness(cls, HARNESS, "delivery-feedback")

    def run_case(self, name):
        result = subprocess.run([str(self.binary), name], capture_output=True,
                                text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_all_delivery_outcomes_enter_observations(self): self.run_case("delivery")
    def test_large_skip_counts_saturate_without_triggering_control(self): self.run_case("saturate")
    def test_settlement_resets_window_but_preserves_totals(self): self.run_case("settle")


if __name__ == "__main__":
    unittest.main()
