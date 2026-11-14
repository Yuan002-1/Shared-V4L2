#!/usr/bin/env python3
"""Behavioral checks of production Ghost membership and backlog observation.

The serial host shim does not model kernel concurrency; production mutations
share the Ghost lock. No consumer class or confirmation event is injected.
"""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[1]
CORE = REPO_ROOT / "kernel/sharedv4l2/core"
COMPAT = r"""
#pragma once
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int spinlock_t;
#define min(a,b) ((a)<(b)?(a):(b))
#define max(a,b) ((a)>(b)?(a):(b))
#define min_t(t,a,b) min((t)(a),(t)(b))
#define clamp_t(t,a,b,c) min(max((t)(a),(t)(b)),(t)(c))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x,v) ((x)=(v))
#define spin_lock_init(x) (*(x)=0)
#define spin_lock_irqsave(x,f) do { assert(!*(x)); *(x)=1; (f)=0; } while(0)
#define spin_unlock_irqrestore(x,f) do { assert(*(x)==1); *(x)=0; (void)(f); } while(0)
"""
HARNESS = r"""
#include "compat.h"
#include "v4l2-shared-semantics.h"

static void init(struct shared_v4l2_semantics *s, u32 n)
{
    shared_v4l2_semantics_init(s);
    shared_v4l2_semantics_set_capacity(s,n);
}
static void admit(struct shared_v4l2_semantics *s, u32 seq)
{
    u32 after;
    assert(shared_v4l2_semantics_admit(s,1,seq,&after)==SHARED_V4L2_GHOST_ADMITTED);
}
static struct shared_v4l2_semantic_pop_result pop(struct shared_v4l2_semantics *s)
{
    struct shared_v4l2_semantic_pop_result r;
    shared_v4l2_semantics_pop(s,1,&r);
    return r;
}
static void observation(void)
{
    struct shared_v4l2_semantics s;
    init(&s,4);
    admit(&s,100); admit(&s,101); admit(&s,102);
    assert(!shared_v4l2_semantics_note_eviction(&s,1,99));
    assert(shared_v4l2_semantics_note_eviction(&s,1,100));
    assert(shared_v4l2_semantics_note_eviction(&s,1,100));
    assert(s.offwindow_count==1);
    assert(shared_v4l2_semantics_note_eviction(&s,1,101));
    assert(shared_v4l2_semantics_take_peak(&s)==2);
    struct shared_v4l2_semantic_pop_result r=pop(&s);
    assert(r.popped && r.seq==100 && r.depth_before==3 && r.observed);
    assert(s.offwindow_count==1);
    r=pop(&s);
    assert(r.seq==101 && r.observed && s.offwindow_count==0);
    r=pop(&s);
    assert(r.seq==102 && !r.observed);
    assert(shared_v4l2_semantics_take_peak(&s)==2);
    assert(shared_v4l2_semantics_take_peak(&s)==0);
    r=pop(&s);
    assert(!r.popped && !r.observed && r.depth_before==0);
}
static void outstanding_demand(void)
{
    struct shared_v4l2_semantics s;
    init(&s,4);
    for (u32 seq=0; seq<4;seq++) { admit(&s,seq); shared_v4l2_semantics_note_eviction(&s,1,seq); }
    for (u32 round=0;round<10;round++) assert(shared_v4l2_semantics_take_peak(&s)==4);
    assert(pop(&s).observed);
    assert(pop(&s).observed);
    assert(shared_v4l2_semantics_take_peak(&s)==4);
    assert(shared_v4l2_semantics_take_peak(&s)==2);
    assert(s.offwindow_count==2);
}
static void resync(void)
{
    struct shared_v4l2_semantics s;
    u32 seqs[]={8,9,10,11,12}, accepted=0;
    init(&s,4);
    admit(&s,1); shared_v4l2_semantics_note_eviction(&s,1,1);
    assert(!shared_v4l2_semantics_resync_if_empty(&s,1,seqs,5,&accepted));
    assert(pop(&s).observed);
    assert(!shared_v4l2_semantics_resync_if_empty(&s,1,seqs,0,&accepted));
    assert(shared_v4l2_semantics_resync_if_empty(&s,1,seqs,5,&accepted));
    assert(accepted==4 && s.offwindow_count==0);
    assert(shared_v4l2_semantics_take_peak(&s)==1);
    assert(shared_v4l2_semantics_take_peak(&s)==0);
    for (u32 i=0;i<4;i++) { struct shared_v4l2_semantic_pop_result r=pop(&s); assert(r.seq==seqs[i] && !r.observed); }
    struct shared_v4l2_semantic_stats stats;
    shared_v4l2_semantics_snapshot(&s,&stats);
    assert(stats.resyncs==1 && stats.resync_frames==4);
}
static void bounded_fifo(void)
{
    for (u32 n=1;n<=SHARED_V4L2_GHOST_MAX_ENTRIES;n++) {
        struct shared_v4l2_semantics s;
        u32 after=0;
        init(&s,n);
        for (u32 seq=1;seq<=n;seq++) admit(&s,seq);
        assert(shared_v4l2_semantics_admit(&s,1,n+1,&after)==SHARED_V4L2_GHOST_FULL);
        assert(after==n && !shared_v4l2_semantics_contains(&s,1,n+1));
        assert(!shared_v4l2_semantics_note_eviction(&s,1,n+1));
        for (u32 seq=1;seq<=n;seq++) shared_v4l2_semantics_note_eviction(&s,1,seq);
        assert(shared_v4l2_semantics_take_peak(&s)==n);
        for (u32 seq=1;seq<=n;seq++) { struct shared_v4l2_semantic_pop_result r=pop(&s); assert(r.seq==seq && r.observed); }
        assert(s.offwindow_count==0 && shared_v4l2_semantics_count(&s)==0);
    }
}
static void raw_results_and_reset(void)
{
    struct shared_v4l2_semantics s;
    struct shared_v4l2_semantic_stats stats;
    struct shared_v4l2_semantic_pop_result r;
    init(&s,8); admit(&s,100);
    assert(shared_v4l2_semantics_begin_request(&s)==1);
    shared_v4l2_semantics_pop_zero(&s,1,1000,&r);
    assert(r.popped && !r.observed);
    shared_v4l2_semantics_account_delivery(&s,SHARED_V4L2_SEMANTIC_HISTORY,2000);
    shared_v4l2_semantics_account_delivery(&s,SHARED_V4L2_SEMANTIC_HOLDER,3000);
    shared_v4l2_semantics_account_miss(&s);
    shared_v4l2_semantics_snapshot(&s,&stats);
    assert(stats.zero_hits==1 && stats.history_hits==1 && stats.holder_hits==1);
    assert(stats.zero_bytes==1000 && stats.history_bytes==2000 && stats.holder_bytes==3000);
    assert(stats.misses==1 && stats.expiry_stalls==0 && stats.dq_requests==1);
    assert(shared_v4l2_semantics_take_peak(&s)==0); /* Counts are not slot demand. */
    admit(&s,101); shared_v4l2_semantics_note_eviction(&s,1,101);
    shared_v4l2_semantics_reset(&s);
    assert(shared_v4l2_semantics_capacity(&s,1)==8);
    assert(shared_v4l2_semantics_count(&s)==0 && shared_v4l2_semantics_take_peak(&s)==0);
    shared_v4l2_semantics_snapshot(&s,&stats);
    assert(!stats.zero_hits && !stats.history_hits && !stats.holder_hits && !stats.dq_requests);
    assert(!stats.misses && !stats.expiry_stalls);
}
int main(int argc,char **argv)
{
    assert(argc==2);
    if (!strcmp(argv[1],"observation")) observation();
    else if (!strcmp(argv[1],"outstanding")) outstanding_demand();
    else if (!strcmp(argv[1],"resync")) resync();
    else if (!strcmp(argv[1],"bounded")) bounded_fifo();
    else if (!strcmp(argv[1],"results")) raw_results_and_reset();
    else return 2;
    return 0;
}
"""


class ConsumerSemanticsBehavior(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which("cc")
        if not compiler:
            raise unittest.SkipTest("cc required for production semantics checks")
        tmp = tempfile.TemporaryDirectory(prefix="sharedv4l2-semantics-")
        cls.addClassCleanup(tmp.cleanup)
        directory = Path(tmp.name)
        (directory / "linux").mkdir()
        (directory / "compat.h").write_text(COMPAT)
        for name in ("types", "kernel", "string", "spinlock"):
            (directory / "linux" / f"{name}.h").write_text('#include "compat.h"\n')
        (directory / "test.c").write_text(HARNESS)
        cls.program = directory / "test"
        subprocess.run([compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
                        "-I", str(directory), "-I", str(CORE), str(directory / "test.c"),
                        str(CORE / "v4l2-shared-ghost.c"), str(CORE / "v4l2-shared-semantics.c"),
                        "-o", str(cls.program)], check=True, capture_output=True, text=True)

    def run_case(self, case):
        subprocess.run([str(self.program), case], check=True, capture_output=True, text=True)

    def test_unclassified_offwindow_membership_and_pop(self):
        self.run_case("observation")

    def test_each_round_inherits_actual_outstanding_demand(self):
        self.run_case("outstanding")

    def test_empty_resync_preserves_round_peak_and_fifo_order(self):
        self.run_case("resync")

    def test_all_capacities_keep_full_queue_and_reject_unadmitted_observation(self):
        self.run_case("bounded")

    def test_raw_outcomes_and_stream_reset(self):
        self.run_case("results")


if __name__ == "__main__":
    unittest.main()
