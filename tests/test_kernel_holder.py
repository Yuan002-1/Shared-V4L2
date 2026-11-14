#!/usr/bin/env python3
"""Production-C checks for RTO leases, risk hysteresis, and holder lifetime.

Locks are serial userspace shims. These checks do not exercise DMA or camera
capture; they guard the retained holder policy and its queue return boundary.
"""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from test_kernel_fastpath import COMPAT, CORE
from test_kernel_user_queue import BITOPS


HARNESS = r'''
#include "v4l2-shared-holder.h"
void (*test_mutex_unlocked)(struct mutex *);

static const struct shared_v4l2_holder_risk_config risk_config = {
    .tracking_enabled = true, .enter_generations = 2,
    .enter_samples = 2, .recover_samples = 3,
};

static struct shared_v4l2_holder_lease_config lease_config(void)
{
    return (struct shared_v4l2_holder_lease_config) {
        .control_enabled = true, .new_hw_pin = true, .gate_enabled = true,
        .horizon_buffers = 3, .frame_period_ns = 1000,
        .pinned_slots = 3, .max_pinned_slots = 2,
    };
}

static void samples(void)
{
    struct shared_v4l2_holder h;
    shared_v4l2_holder_reset(&h);
    /* Only hardware holds crossing a producer generation train the RTO. */
    shared_v4l2_holder_record_sample(&h, SHARED_V4L2_USER_BACKING_PRIVATE,
                                    100000, 4, &risk_config);
    shared_v4l2_holder_record_sample(&h, SHARED_V4L2_USER_BACKING_HW,
                                    10, 0, &risk_config);
    assert(!h.hold_rto_samples && !h.hold_rto_srtt_ns && !h.hold_rto_var_ns);
    shared_v4l2_holder_record_sample(&h, SHARED_V4L2_USER_BACKING_HW,
                                    800, 2, &risk_config);
    assert(h.hold_rto_samples == 1 && h.hold_rto_srtt_ns == 800);
    assert(h.hold_rto_var_ns == 400);
    shared_v4l2_holder_record_sample(&h, SHARED_V4L2_USER_BACKING_HW,
                                    1600, 4, &risk_config);
    assert(h.hold_rto_samples == 2 && h.hold_rto_srtt_ns == 900);
    assert(h.hold_rto_var_ns == 500);
    shared_v4l2_holder_record_sample(&h, SHARED_V4L2_USER_BACKING_HW,
                                    400, 1, &risk_config);
    assert(h.hold_rto_samples == 3 && h.hold_rto_srtt_ns == 837);
    assert(h.hold_rto_var_ns == 500);
    struct shared_v4l2_holder_lease_config cfg = lease_config();
    struct shared_v4l2_holder_lease_decision d;
    assert(h.risk);
    assert(shared_v4l2_holder_decide_lease(&h, &cfg, &d) ==
           SHARED_V4L2_HOLDER_CONTROL_KEEP_SHORT_LEASE);
    assert(d.lease_valid && d.estimate_ns == 2837 && d.lease_budget_ns == 3000);
    shared_v4l2_holder_reset(&h);
    assert(!h.risk && !h.hold_rto_samples && !h.hold_rto_srtt_ns);
}

static void hysteresis(void)
{
    struct shared_v4l2_holder h = {0};
    for (int i = 0; i < 4; i++) {
        shared_v4l2_holder_record_sample(&h, SHARED_V4L2_USER_BACKING_PRIVATE,
                                        800, 2, &risk_config);
        assert(h.risk == (i >= 1));
    }
    assert(h.risk_high_run == 2 && !h.risk_low_run && !h.hold_rto_samples);
    shared_v4l2_holder_record_sample(&h, SHARED_V4L2_USER_BACKING_HW,
                                    800, 1, &risk_config);
    assert(h.risk && !h.risk_high_run && !h.risk_low_run);
    for (int i = 0; i < 4; i++) {
        shared_v4l2_holder_record_sample(&h, SHARED_V4L2_USER_BACKING_HW,
                                        1, 0, &risk_config);
        assert(h.risk == (i < 2));
    }
    assert(h.risk_low_run == 3 && h.hold_rto_samples == 1);
    struct shared_v4l2_holder_risk_config disabled = risk_config;
    disabled.tracking_enabled = false;
    for (int i = 0; i < 4; i++)
        shared_v4l2_holder_record_sample(&h, SHARED_V4L2_USER_BACKING_HW,
                                        800, 2, &disabled);
    assert(!h.risk && h.risk_low_run == 3 && h.hold_rto_samples == 5);
}

static void pin_and_enable_guards(void)
{
    struct shared_v4l2_holder h = {.risk = true, .hold_rto_samples = 1,
                                 .hold_rto_srtt_ns = 1};
    struct shared_v4l2_holder_lease_config cfg = lease_config();
    struct shared_v4l2_holder_lease_decision d;
    cfg.pinned_slots = cfg.max_pinned_slots;
    assert(shared_v4l2_holder_decide_lease(&h, &cfg, &d) ==
           SHARED_V4L2_HOLDER_CONTROL_NONE);
    cfg.pinned_slots++;
    cfg.gate_enabled = false;
    assert(shared_v4l2_holder_decide_lease(&h, &cfg, &d) ==
           SHARED_V4L2_HOLDER_CONTROL_SNAPSHOT);
    cfg.control_enabled = false;
    assert(shared_v4l2_holder_decide_lease(&h, &cfg, &d) == 0);
    cfg.control_enabled = true;
    cfg.new_hw_pin = false;
    assert(shared_v4l2_holder_decide_lease(&h, &cfg, &d) == 0);
    cfg.new_hw_pin = true;
    h.risk = false;
    assert(shared_v4l2_holder_decide_lease(&h, &cfg, &d) == 0);
    h.risk = true;
    cfg.max_pinned_slots = 0;
    assert(shared_v4l2_holder_decide_lease(&h, &cfg, &d) == 0);
}

static void lease_boundaries(void)
{
    struct shared_v4l2_holder h = {.risk = true, .hold_rto_samples = 1,
                                 .hold_rto_srtt_ns = 999, .hold_rto_var_ns = 500};
    struct shared_v4l2_holder_lease_config cfg = lease_config();
    struct shared_v4l2_holder_lease_decision d;
    assert(shared_v4l2_holder_decide_lease(&h, &cfg, &d) ==
           SHARED_V4L2_HOLDER_CONTROL_KEEP_SHORT_LEASE);
    assert(d.estimate_ns == 2999 && d.lease_budget_ns == 3000);
    h.hold_rto_srtt_ns++;
    assert(shared_v4l2_holder_decide_lease(&h, &cfg, &d) ==
           SHARED_V4L2_HOLDER_CONTROL_SNAPSHOT);
    assert(d.lease_valid && d.estimate_ns == d.lease_budget_ns);
    h.hold_rto_samples = 0;
    assert(shared_v4l2_holder_decide_lease(&h, &cfg, &d) ==
           SHARED_V4L2_HOLDER_CONTROL_SNAPSHOT);
    assert(!d.lease_valid);
    h.hold_rto_samples = 1;
    cfg.frame_period_ns = 0;
    assert(shared_v4l2_holder_decide_lease(&h, &cfg, &d) ==
           SHARED_V4L2_HOLDER_CONTROL_SNAPSHOT);
    assert(!d.lease_valid);
    cfg.frame_period_ns = 1000;
    cfg.horizon_buffers = 0;
    assert(shared_v4l2_holder_decide_lease(&h, &cfg, &d) ==
           SHARED_V4L2_HOLDER_CONTROL_SNAPSHOT);
    assert(!d.lease_valid);
}

static void saturation(void)
{
    struct shared_v4l2_holder h = {.risk = true, .hold_rto_samples = 1,
                                 .hold_rto_srtt_ns = U64_MAX - 3,
                                 .hold_rto_var_ns = 1};
    struct shared_v4l2_holder_lease_config cfg = lease_config();
    struct shared_v4l2_holder_lease_decision d;
    cfg.frame_period_ns = U64_MAX;
    assert(shared_v4l2_holder_decide_lease(&h, &cfg, &d) ==
           SHARED_V4L2_HOLDER_CONTROL_SNAPSHOT);
    assert(d.lease_valid && d.estimate_ns == U64_MAX && d.lease_budget_ns == U64_MAX);
    h.hold_rto_var_ns = 0;
    assert(shared_v4l2_holder_decide_lease(&h, &cfg, &d) ==
           SHARED_V4L2_HOLDER_CONTROL_KEEP_SHORT_LEASE);
    assert(d.estimate_ns == U64_MAX - 3 && d.lease_budget_ns == U64_MAX);
}

static void reserve(void)
{
    assert(shared_v4l2_holder_reserve(true, true, 8, 2, 2) == 0);
    assert(shared_v4l2_holder_reserve(true, true, 8, 6, 2) == 4);
    assert(shared_v4l2_holder_reserve(true, true, 8, 32, 2) == 8);
    assert(shared_v4l2_holder_reserve(false, true, 8, 6, 2) == 0);
    assert(shared_v4l2_holder_reserve(true, false, 8, 6, 2) == 0);
    assert(shared_v4l2_holder_reserve(true, true, -1, 6, 2) == 0);
    assert(shared_v4l2_holder_reserve(true, true, 0, 6, 2) == 0);
    assert(shared_v4l2_holder_reserve(true, true, 8, 6, 0) == 0);
    assert(shared_v4l2_holder_reserve(true, true, 8, 6, -1) == 0);
    assert(shared_v4l2_holder_reserve(true, true, 8, -1, 2) == 0);
}

static void delivery_lifetime(void)
{
    struct shared_v4l2_user_buffer_queue q;
    struct shared_v4l2_holder_delivery delivery = {.producer_seq=100, .dq_ns=800};
    struct shared_v4l2_holder_snapshot snapshot;
    enum shared_v4l2_user_backing_kind kind;
    int backing;
    shared_v4l2_user_queue_init(&q);
    assert(!shared_v4l2_holder_record_delivery(&q.buffers[0], &delivery));
    assert(shared_v4l2_user_queue_finish_return(&q, 4, 0));
    assert(shared_v4l2_user_queue_claim(&q, 4, 4, 0, false) == 0);
    assert(!shared_v4l2_holder_record_delivery(&q.buffers[0], &delivery));
    shared_v4l2_user_queue_commit(&q, 0, SHARED_V4L2_USER_BACKING_HW, 2);
    assert(shared_v4l2_holder_record_delivery(&q.buffers[0], &delivery));
    assert(!shared_v4l2_user_queue_begin_return(&q, 4, 0, &kind, &backing));
    assert(kind == SHARED_V4L2_USER_BACKING_HW && backing == 2);
    shared_v4l2_user_queue_cancel_return(&q, 0);
    assert(q.buffers[0].holder_valid && q.buffers[0].holder_producer_seq == 100);
    assert(shared_v4l2_holder_take_snapshot(&q.buffers[0], &snapshot));
    assert(snapshot.backing_kind == SHARED_V4L2_USER_BACKING_HW);
    assert(snapshot.producer_seq == 100 && snapshot.dq_ns == 800);
    assert(!shared_v4l2_holder_take_snapshot(&q.buffers[0], &snapshot));
    assert(shared_v4l2_user_queue_finish_return(&q, 4, 0));
    assert(!q.buffers[0].holder_valid && !q.buffers[0].holder_producer_seq);
    assert(!q.buffers[0].holder_dq_ns);
    assert(!shared_v4l2_holder_record_delivery(&q.buffers[0], &delivery));
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    if (!strcmp(argv[1], "samples")) samples();
    else if (!strcmp(argv[1], "hysteresis")) hysteresis();
    else if (!strcmp(argv[1], "guards")) pin_and_enable_guards();
    else if (!strcmp(argv[1], "lease")) lease_boundaries();
    else if (!strcmp(argv[1], "saturation")) saturation();
    else if (!strcmp(argv[1], "reserve")) reserve();
    else if (!strcmp(argv[1], "lifetime")) delivery_lifetime();
    else return 2;
    return 0;
}
'''


class KernelHolderBehavior(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which("cc")
        if not compiler:
            raise unittest.SkipTest("cc required for production C checks")
        temporary = tempfile.TemporaryDirectory(prefix="sharedv4l2-holder-")
        cls.addClassCleanup(temporary.cleanup)
        directory = Path(temporary.name)
        (directory / "linux").mkdir()
        (directory / "compat.h").write_text(
            COMPAT + BITOPS + "\n#define U64_MAX UINT64_MAX\n")
        for name in ("kernel", "string", "spinlock", "types", "bitops"):
            (directory / "linux" / f"{name}.h").write_text('#include "compat.h"\n')
        source = directory / "holder.c"
        source.write_text(HARNESS)
        cls.binary = directory / "holder"
        result = subprocess.run(
            [compiler, "-std=gnu11", "-Wall", "-Wextra", "-Werror",
             "-fsanitize=undefined", "-fno-sanitize-recover=all",
             "-I", str(directory), "-I", str(CORE), str(source),
             str(CORE / "v4l2-shared-holder.c"),
             str(CORE / "v4l2-shared-user-buffer.c"), "-o", str(cls.binary)],
            capture_output=True, text=True, timeout=30)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def run_case(self, name):
        result = subprocess.run([str(self.binary), name], capture_output=True,
                                text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_only_non_immediate_hardware_holds_train_rto(self): self.run_case("samples")
    def test_risk_requires_consecutive_samples_and_recovers(self): self.run_case("hysteresis")
    def test_exact_pin_budget_and_disabled_control_do_not_copy(self): self.run_case("guards")
    def test_unknown_or_equal_lease_budget_requires_snapshot(self): self.run_case("lease")
    def test_estimate_and_budget_saturate_without_wrapping(self): self.run_case("saturation")
    def test_reserve_begins_only_above_hardware_budget_and_stays_bounded(self): self.run_case("reserve")
    def test_failed_return_preserves_sample_and_success_clears_it(self): self.run_case("lifetime")


if __name__ == "__main__":
    unittest.main()
