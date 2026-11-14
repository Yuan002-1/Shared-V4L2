#!/usr/bin/env python3
"""Run the production demand confirmation, PI and pool lifetime code.

Only kernel primitives/allocation use the serial test shim. These checks do
not substitute an estimator, reset real request queues, or touch a camera.
"""
import subprocess
import unittest

from test_kernel_catchup import compile_harness


HARNESS = r'''
#include <limits.h>
#include "v4l2-shared-policy.h"
void (*test_mutex_unlocked)(struct mutex *);
static const struct shared_v4l2_policy_control_config cfg = {
    .actuator = {.kp_x1000=600, .ki_x1000=50, .integral_limit_x1000=12000,
                 .capacity_limit=8, .max_step=2},
};
static struct shared_v4l2_policy_control_result settle(
    struct shared_v4l2_history *h, int history, int holder)
{
    struct shared_v4l2_policy_control_input in = {
        .history_slots=history, .holder_reserve=holder, .frame_size=4096,
    };
    struct shared_v4l2_policy_control_result out;
    shared_v4l2_policy_control(h, &cfg, &in, &out);
    assert(!out.resize.error);
    assert(out.raw_demand >= 0 && out.raw_demand <= 8);
    assert(out.demand >= 0 && out.demand <= 8);
    assert(abs(out.actuator.step) <= 2);
    return out;
}
static void full(struct shared_v4l2_history *h)
{
    shared_v4l2_history_init(h);
    for (int i=0;i<20;i++) settle(h, 8, 0);
    assert(h->pool.capacity == 8 && !h->pool.retiring_slots);
}
static void bounds_and_initial_growth(void)
{
    struct shared_v4l2_demand_state state;
    struct shared_v4l2_history h;
    shared_v4l2_control_demand_reset(&state);
    assert(shared_v4l2_control_confirm_demand(&state, INT_MIN, 8) == 0);
    assert(shared_v4l2_control_confirm_demand(&state, INT_MAX, 8) == 8);
    assert(shared_v4l2_control_confirm_demand(&state, 2, 3) == 3);
    assert(shared_v4l2_control_confirm_demand(&state, 8, -1) == 0);
    shared_v4l2_control_demand_reset(&state);
    assert(shared_v4l2_control_confirm_demand(&state, 0, 8) == 0);
    shared_v4l2_history_init(&h);
    struct shared_v4l2_policy_control_result r = settle(&h, 6, 2);
    assert(r.raw_demand == 8 && r.demand == 8);
    assert(r.actuator.step == 2 && r.resize.allocated == 2);
    shared_v4l2_history_reset(&h);
}
static void alternating_no_retirement(void)
{
    struct shared_v4l2_history h;
    full(&h);
    for (int i=0;i<100;i++) {
        int raw = i%2 ? 8 : 7;
        struct shared_v4l2_policy_control_result r = settle(&h, raw, 0);
        assert(r.raw_demand == raw && r.demand == 8);
        assert(r.actuator.step == 0 && !r.resize.allocated && !r.resize.released);
        assert(h.pool.capacity == 8 && !h.pool.retiring_slots);
    }
    assert(!h.pool.release_slots && h.pool.alloc_slots == 8);
    shared_v4l2_history_reset(&h);
}
static void two_round_dip_and_rebound(void)
{
    struct shared_v4l2_history h;
    full(&h);
    for (int repetition=0;repetition<4;repetition++) {
        for (int low=0;low<2;low++) {
            struct shared_v4l2_policy_control_result r = settle(&h, 0, 0);
            assert(!r.raw_demand && r.demand == 8);
            assert(!r.actuator.step && !h.pool.retiring_slots);
        }
        assert(settle(&h, 8, 0).demand == 8);
    }
    assert(h.pool.capacity == 8 && !h.pool.release_slots);
    shared_v4l2_history_reset(&h);
}
static void sustained_decline(void)
{
    struct shared_v4l2_demand_state state;
    shared_v4l2_control_demand_reset(&state);
    const int inputs[] = {8, 3, 4, 2, 2, 2, 0, 0, 0};
    const int outputs[] = {8, 8, 8, 4, 4, 2, 2, 2, 0};
    for (unsigned i=0;i<sizeof(inputs)/sizeof(*inputs);i++)
        assert(shared_v4l2_control_confirm_demand(&state, inputs[i], 8) == outputs[i]);
}
static void continued_fast_reclaims_to_zero(void)
{
    struct shared_v4l2_history h;
    full(&h);
    assert(settle(&h, 0, 0).demand == 8);
    assert(settle(&h, 0, 0).demand == 8);
    struct shared_v4l2_policy_control_result r = settle(&h, 0, 0);
    assert(r.demand == 0 && r.resize.released == 2 && h.pool.capacity == 6);
    for (int i=0;i<20;i++) {
        int before = h.pool.capacity;
        r = settle(&h, 0, 0);
        assert(!r.demand && !r.resize.allocated);
        assert(before-h.pool.capacity <= 2 && h.pool.capacity <= before);
    }
    assert(!h.pool.capacity && h.pool.release_slots == 8);
    assert(!h.controller.integral_x1000 && !h.pool.retiring_slots);
    shared_v4l2_history_reset(&h);
}
static void mapped_tail_rebound(void)
{
    struct shared_v4l2_history h;
    full(&h);
    mutex_lock(&h.lock);
    struct v4l2_buffer meta = {.sequence=107, .bytesused=4};
    u32 payload = 107;
    assert(shared_v4l2_history_store_locked(&h, 7, &meta, &payload, 4) == 4);
    mutex_unlock(&h.lock);
    assert(shared_v4l2_history_mark_mapped(&h, 7, 3) == 0);
    void *backing = h.pool.slots[7].data;
    assert(settle(&h, 0, 0).demand == 8);
    assert(settle(&h, 0, 0).demand == 8);
    struct shared_v4l2_policy_control_result r = settle(&h, 0, 0);
    assert(!r.demand && r.actuator.step == -2 && !r.resize.released);
    assert(h.pool.retiring_slots == 2 && h.pool.capacity == 8);
    assert(h.pool.slots[7].mapped_idx == 3 && h.pool.slots[7].valid);
    r = settle(&h, 8, 0);
    assert(r.demand == 8 && !r.actuator.step && !h.pool.retiring_slots);
    assert(h.pool.slots[7].data == backing && h.pool.slots[7].mapped_idx == 3);
    assert(h.private_slot[3] == 7 && *(u32 *)backing == 107);
    mutex_lock(&h.lock);
    h.pool.slots[7].mapped_idx = -1;
    assert(shared_v4l2_history_invalidate_slot_locked(&h, 7));
    assert(!shared_v4l2_pool_trim_retired_locked(&h.pool));
    assert(h.pool.capacity == 8 && h.pool.slots[7].data == backing);
    assert(!h.pool.release_slots);
    mutex_unlock(&h.lock);
    shared_v4l2_history_reset(&h);
}
static void lifecycle_reset(void)
{
    struct shared_v4l2_history h;
    full(&h);
    assert(settle(&h, 0, 0).demand == 8);
    assert(settle(&h, 0, 0).demand == 8);
    shared_v4l2_history_reset(&h);
    struct shared_v4l2_policy_control_result r = settle(&h, 0, 0);
    assert(!r.raw_demand && !r.demand && !h.pool.capacity);
    r = settle(&h, 0, 2);
    assert(r.raw_demand == 2 && r.demand == 2 && r.actuator.step > 0);
    shared_v4l2_history_reset(&h);
    assert(settle(&h, 0, 0).demand == 0);
    shared_v4l2_history_reset(&h);
}
static void independent_consumers(void)
{
    struct shared_v4l2_history a, b;
    full(&a); shared_v4l2_history_init(&b);
    for (int i=0;i<9;i++) {
        assert(settle(&b, 0, 0).demand == 0);
        assert(settle(&a, i%2?7:8, 0).demand == 8);
    }
    assert(a.pool.capacity == 8 && b.pool.capacity == 0);
    shared_v4l2_history_reset(&a);
    shared_v4l2_history_reset(&b);
}
static void successful_dq_clock(void)
{
    struct shared_v4l2_history h;
    full(&h);
    for (int round=0;round<3;round++) {
        for (int dq=0;dq<8;dq++) {
            bool due = shared_v4l2_policy_observe_dq(&h, 8);
            assert(due == (dq == 7));
            if (due) {
                struct shared_v4l2_policy_control_result r = settle(&h, 0, 0);
                assert(r.demand == (round<2 ? 8 : 0));
            } else {
                assert(h.pool.capacity == 8 && !h.pool.retiring_slots);
            }
        }
    }
    assert(h.control_ticks == 3 && h.pool.capacity == 6);
    shared_v4l2_history_reset(&h);
}
int main(int argc, char **argv)
{
    assert(argc == 2);
    if (!strcmp(argv[1], "bounds")) bounds_and_initial_growth();
    else if (!strcmp(argv[1], "alternating")) alternating_no_retirement();
    else if (!strcmp(argv[1], "dip")) two_round_dip_and_rebound();
    else if (!strcmp(argv[1], "decline")) sustained_decline();
    else if (!strcmp(argv[1], "zero")) continued_fast_reclaims_to_zero();
    else if (!strcmp(argv[1], "mapped")) mapped_tail_rebound();
    else if (!strcmp(argv[1], "reset")) lifecycle_reset();
    else if (!strcmp(argv[1], "independent")) independent_consumers();
    else if (!strcmp(argv[1], "clock")) successful_dq_clock();
    else return 2;
    return 0;
}
'''


class KernelDemandConfirmation(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compile_harness(cls, HARNESS, "demand-confirm")

    def run_case(self, name):
        result = subprocess.run([str(self.binary), name], capture_output=True,
                                text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_clamps_inputs_and_growth_enters_pi_immediately(self): self.run_case("bounds")
    def test_alternating_seven_eight_never_retires(self): self.run_case("alternating")
    def test_two_low_rounds_then_rebound_do_not_shrink(self): self.run_case("dip")
    def test_sustained_decreases_follow_confirmed_window(self): self.run_case("decline")
    def test_continued_zero_demand_reclaims_multiple_slots_to_zero(self): self.run_case("zero")
    def test_rebound_cancels_retirement_without_releasing_mapped_tail(self): self.run_case("mapped")
    def test_stream_reset_clears_old_confirmation(self): self.run_case("reset")
    def test_confirmation_is_per_consumer(self): self.run_case("independent")
    def test_confirmation_advances_only_when_successful_dq_window_settles(self): self.run_case("clock")


if __name__ == "__main__":
    unittest.main()
