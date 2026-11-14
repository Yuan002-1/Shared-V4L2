#!/usr/bin/env python3
"""Drive the production Ghost, successful-DQ clock and capacity policy together.

These serial C checks do not model camera timing, concurrent VMAs or DMA.
"""

import subprocess
import unittest
from test_kernel_catchup import compile_harness

HARNESS = r'''
#include <stdio.h>
#include "v4l2-shared-policy.h"
#include "v4l2-shared-semantics.h"
void (*test_mutex_unlocked)(struct mutex *);
static const struct shared_v4l2_policy_control_config config = {
    .actuator={.kp_x1000=600, .ki_x1000=50, .integral_limit_x1000=12000,
               .max_step=2, .capacity_limit=8},
};
static void repeated_bursts(int size)
{
    struct shared_v4l2_history h;
    shared_v4l2_history_init(&h);
    u32 total = 0;
    for (int burst = 0; burst < 24; burst++) {
        for (int i = 0; i < size; i++) {
            shared_v4l2_history_observe_success(&h, 1, 2);
            total++;
            assert(shared_v4l2_policy_observe_dq(&h, 8) == (total % 8 == 0));
            assert(h.control_count == total % 8 && h.control_ticks == total / 8);
        }
        /* No successful DQ between bursts: the unfinished window is retained. */
        assert(h.period_history_hits == total && h.period_ordered_skips == 2*total);
    }
    shared_v4l2_history_reset(&h);
}
static void paused_backlog_and_recovery(void)
{
    struct shared_v4l2_history h;
    struct shared_v4l2_semantics sem;
    struct shared_v4l2_policy_control_result r;
    struct shared_v4l2_policy_control_input input = {.frame_size=4096};
    struct shared_v4l2_semantic_pop_result popped;
    u32 depth;
    shared_v4l2_history_init(&h);
    shared_v4l2_semantics_init(&sem);
    shared_v4l2_semantics_set_capacity(&sem, 8);
    for (u32 seq = 1; seq <= 8; seq++) {
        shared_v4l2_semantics_admit(&sem, 8, seq, &depth);
        shared_v4l2_semantics_note_eviction(&sem, 8, seq);
    }
    input.history_slots = shared_v4l2_semantics_take_peak(&sem);
    assert(input.history_slots == 8);
    for (int i=0; i<8; i++) shared_v4l2_policy_control(&h, &config, &input, &r);
    assert(h.pool.capacity == 8);
    for (int i=0; i<4; i++) assert(!shared_v4l2_policy_observe_dq(&h, 8));
    /* One hour of producer progress: full Ghost rejects new frames, not old ones. */
    for (u32 seq = 9; seq < 108009; seq++) {
        shared_v4l2_semantics_admit(&sem, 8, seq, &depth);
        shared_v4l2_semantics_note_eviction(&sem, 8, seq);
    }
    assert(shared_v4l2_semantics_count(&sem) == 8);
    assert(h.control_count == 4 && h.pool.capacity == 8);
    for (int i=0; i<8; i++) {
        shared_v4l2_semantics_pop(&sem, 8, &popped);
        assert(popped.popped && popped.seq == (u32)i+1);
        shared_v4l2_history_observe_success(&h, 1, 0);
        bool due = shared_v4l2_policy_observe_dq(&h, 8);
        assert(due == (i == 3));
        if (due) {
            input.history_slots = shared_v4l2_semantics_take_peak(&sem);
            assert(input.history_slots == 8);
            shared_v4l2_policy_control(&h, &config, &input, &r);
        }
    }
    /* Settle the remaining peak, then future shared-only windows have zero demand. */
    for (int i=0; i<4; i++) {
        bool due = shared_v4l2_policy_observe_dq(&h, 8);
        if (due) {
            input.history_slots = shared_v4l2_semantics_take_peak(&sem);
            assert(input.history_slots == 4);
            shared_v4l2_policy_control(&h, &config, &input, &r);
            assert(r.raw_demand == 4 && r.demand == 8);
        }
    }
    for (int window=0; window<12; window++) {
        for (int i=0; i<8; i++)
            assert(shared_v4l2_policy_observe_dq(&h, 8) == (i == 7));
        input.history_slots = shared_v4l2_semantics_take_peak(&sem);
        assert(input.history_slots == 0);
        shared_v4l2_policy_control(&h, &config, &input, &r);
        assert(r.raw_demand == 0 && r.resize.released <= 2);
        assert(r.demand == (window == 0 ? 8 : window == 1 ? 4 : 0));
        if (window == 0) assert(!r.resize.released && h.pool.capacity == 8);
    }
    assert(h.pool.capacity == 0);
    shared_v4l2_history_reset(&h);
}
static void invalid_windows(void)
{
    struct shared_v4l2_history h;
    shared_v4l2_history_init(&h);
    assert(!shared_v4l2_policy_observe_dq(&h, 0));
    assert(!shared_v4l2_policy_observe_dq(&h, -1));
    assert(!h.control_count && !h.control_ticks);
    assert(shared_v4l2_policy_observe_dq(&h, 1));
    assert(h.control_ticks == 1);
    shared_v4l2_history_reset(&h);
}
int main(int argc, char **argv)
{
    assert(argc == 2);
    if (!strcmp(argv[1], "four")) repeated_bursts(4);
    else if (!strcmp(argv[1], "two")) repeated_bursts(2);
    else if (!strcmp(argv[1], "one")) repeated_bursts(1);
    else if (!strcmp(argv[1], "recovery")) paused_backlog_and_recovery();
    else if (!strcmp(argv[1], "invalid")) invalid_windows();
    else return 2;
    return 0;
}
'''

class KernelControlWindow(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compile_harness(cls, HARNESS, "control-window", ("ghost", "semantics"))

    def run_case(self, name):
        result = subprocess.run([str(self.binary), name], capture_output=True,
                                text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_repeated_four_frame_bursts_settle(self): self.run_case("four")
    def test_repeated_two_frame_bursts_settle(self): self.run_case("two")
    def test_slow_single_frame_requests_settle(self): self.run_case("one")
    def test_producer_only_pause_preserves_fifo_then_drain_allows_reclaim(self): self.run_case("recovery")
    def test_window_one_settles_and_invalid_windows_do_not_advance(self): self.run_case("invalid")

if __name__ == "__main__":
    unittest.main()
