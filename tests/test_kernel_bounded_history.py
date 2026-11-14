#!/usr/bin/env python3
"""Exercise production bounded-credit C, QBUF ordering and competing publishers.

The host shim uses pthread mutexes for the Ghost/user locks. It validates these
state transitions, not MMU/device behavior or kernel IRQ lock implementation.
"""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from test_kernel_catchup import extract_function

CORE = Path(__file__).resolve().parents[1] / "kernel/sharedv4l2/core"
COMPAT = r'''
#pragma once
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <stdatomic.h>
#include <errno.h>
typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef pthread_mutex_t spinlock_t;
#define min(a,b) ((a)<(b)?(a):(b))
#define max(a,b) ((a)>(b)?(a):(b))
#define min_t(t,a,b) min((t)(a),(t)(b))
#define clamp_t(t,v,lo,hi) min(max((t)(v),(t)(lo)),(t)(hi))
#define READ_ONCE(v) __atomic_load_n(&(v), __ATOMIC_RELAXED)
#define WRITE_ONCE(v,x) __atomic_store_n(&(v),(x),__ATOMIC_RELAXED)
#define BITS_PER_LONG (__SIZEOF_LONG__ * 8)
#define BIT(n) (1UL << (n))
#define GENMASK(h,l) ((~0UL >> (BITS_PER_LONG-1-(h))) & (~0UL << (l)))
#define __ffs(v) __builtin_ctzl(v)
#define static_assert _Static_assert
#define spin_lock_init(p) assert(!pthread_mutex_init((p),NULL))
#define spin_lock_irqsave(p,f) do { (f)=0; assert(!pthread_mutex_lock(p)); } while(0)
#define spin_unlock_irqrestore(p,f) do { (void)(f); assert(!pthread_mutex_unlock(p)); } while(0)
static inline u64 ktime_get_ns(void) { return 12345; }
'''

HARNESS = r'''
#include "compat.h"
#include <stdio.h>
#include <sched.h>
#include "v4l2-shared-semantics.h"
#include "v4l2-shared-user-buffer.h"

static void init(struct shared_v4l2_semantics *s, u32 n)
{
    shared_v4l2_semantics_init(s);
    shared_v4l2_semantics_set_capacity(s,n);
    shared_v4l2_semantics_set_bounded(s,true);
}
static void admit(struct shared_v4l2_semantics *s,u32 seq)
{
    assert(shared_v4l2_semantics_admit(s,8,seq,NULL)==SHARED_V4L2_GHOST_ADMITTED);
}
static void transfer(struct shared_v4l2_semantics *s,int idx,u32 seq)
{
    struct shared_v4l2_semantic_pop_result pop;
    assert(!shared_v4l2_semantics_transfer(s,8,idx,seq,
        SHARED_V4L2_SEMANTIC_HISTORY,123,&pop));
    assert(pop.popped && pop.seq==seq);
}
static void check(struct shared_v4l2_semantics *s,u32 pending,u32 held)
{
    struct shared_v4l2_semantic_stats stats;
    shared_v4l2_semantics_snapshot(s,&stats);
    assert(stats.ghost_depth==pending && stats.held_obligations==held);
    assert(stats.total_obligations==pending+held && stats.total_obligations<=8);
    assert(stats.peak_obligations<=8);
}
static void held_six(void)
{
    struct shared_v4l2_semantics s;
    init(&s,8);
    for(u32 seq=1;seq<=6;seq++) { admit(&s,seq); transfer(&s,seq-1,seq); }
    admit(&s,7); admit(&s,8); check(&s,2,6);
    assert(!shared_v4l2_semantics_can_admit(&s,8,9));
    assert(shared_v4l2_semantics_admit(&s,8,9,NULL)==SHARED_V4L2_GHOST_FULL);
    assert(s.ghost.capacity==8 && s.ghost.skipped_full==1);
    transfer(&s,6,7); check(&s,1,7);
    assert(shared_v4l2_semantics_admit(&s,8,10,NULL)==SHARED_V4L2_GHOST_FULL);
    assert(!shared_v4l2_semantics_release(&s,0));
    admit(&s,11); check(&s,2,6);
    u32 head; assert(shared_v4l2_semantics_peek(&s,8,&head) && head==8);
}
static void ring_wrap(void)
{
    struct shared_v4l2_semantics s;
    u32 expected[8],n=8,next=9,idx=0;
    init(&s,8);
    for(u32 i=0;i<8;i++) { expected[i]=i+1; admit(&s,i+1); }
    for(u32 round=0;round<4096;round++) {
        u32 head;
        assert(shared_v4l2_semantics_peek(&s,8,&head) && head==expected[0]);
        transfer(&s,idx,head); check(&s,7,1);
        assert(shared_v4l2_semantics_admit(&s,8,next++,NULL)==SHARED_V4L2_GHOST_FULL);
        assert(!shared_v4l2_semantics_release(&s,idx));
        memmove(expected,expected+1,(n-1)*sizeof(u32));
        expected[7]=next; admit(&s,next++); check(&s,8,0);
        assert(s.ghost.capacity==8);
        idx=(idx+1)%8;
    }
}
static void resync(void)
{
    struct shared_v4l2_semantics s;
    u32 seqs[]={2,3,4,5,6,7,8,9,10},accepted=99;
    init(&s,8);
    for(u32 seq=1;seq<=7;seq++) { admit(&s,seq); transfer(&s,seq-1,seq); }
    assert(shared_v4l2_semantics_resync_if_empty(&s,8,seqs,9,&accepted));
    assert(accepted==1); check(&s,1,7);
    transfer(&s,7,8); check(&s,0,8);
    assert(!shared_v4l2_semantics_resync_if_empty(&s,8,seqs,9,&accepted));
    assert(!accepted);
    assert(shared_v4l2_semantics_admit(&s,8,8,NULL)==SHARED_V4L2_GHOST_DUPLICATE);
    assert(shared_v4l2_semantics_admit(&s,8,9,NULL)==SHARED_V4L2_GHOST_FULL);
    assert(!shared_v4l2_semantics_release(&s,0));
    assert(shared_v4l2_semantics_resync_if_empty(&s,8,seqs,9,&accepted));
    assert(accepted==1); check(&s,1,7);
    u32 head; assert(shared_v4l2_semantics_peek(&s,8,&head) && head==10);
}
static void failure_reset(void)
{
    struct shared_v4l2_semantics s;
    struct shared_v4l2_semantic_pop_result pop;
    struct shared_v4l2_semantic_stats stats;
    init(&s,8); admit(&s,1); admit(&s,2); transfer(&s,0,1);
    shared_v4l2_semantics_fail(&s,2,-ENOMEM);
    shared_v4l2_semantics_fail(&s,3,-EIO);
    shared_v4l2_semantics_snapshot(&s,&stats);
    assert(stats.preservation_failures==1 && stats.preservation_errno==-ENOMEM);
    assert(stats.preservation_seq==2);
    assert(shared_v4l2_semantics_admit(&s,8,3,NULL)!=SHARED_V4L2_GHOST_ADMITTED);
    assert(shared_v4l2_semantics_transfer(&s,8,1,2,SHARED_V4L2_SEMANTIC_ZERO,2,&pop)==-ENOMEM);
    check(&s,1,1);
    assert(!shared_v4l2_semantics_release(&s,0)); check(&s,1,0);
    shared_v4l2_semantics_reset(&s);
    assert(shared_v4l2_semantics_bounded(&s) && !shared_v4l2_semantics_error(&s));
    assert(shared_v4l2_semantics_capacity(&s,1)==8); check(&s,0,0);
    admit(&s,0); transfer(&s,0,0); assert(!shared_v4l2_semantics_release(&s,0));
    assert(shared_v4l2_semantics_admit(&s,8,0,NULL)==SHARED_V4L2_GHOST_DUPLICATE);
}
static void eviction_completion_race(void)
{
    struct shared_v4l2_semantics s;
    init(&s,8); admit(&s,10); admit(&s,11); transfer(&s,0,10);
    /* The producer observed pending(10) before DQ transferred it. */
    assert(!shared_v4l2_semantics_fail_pending(&s,8,10,-ENOMEM));
    assert(!shared_v4l2_semantics_error(&s)); check(&s,1,1);
    assert(!shared_v4l2_semantics_release(&s,0));
    assert(!shared_v4l2_semantics_fail_pending(&s,8,10,-ENOMEM));
    assert(!shared_v4l2_semantics_error(&s)); check(&s,1,0);
    assert(shared_v4l2_semantics_fail_pending(&s,8,11,-ENOMEM));
    assert(shared_v4l2_semantics_error(&s)==-ENOMEM); check(&s,1,0);
    assert(s.preservation_seq==11 && s.preservation_failures==1);
}
static void invalid_transition(void)
{
    struct shared_v4l2_semantics s;
    struct shared_v4l2_semantic_pop_result pop;
    init(&s,8); admit(&s,1); admit(&s,2);
    assert(shared_v4l2_semantics_transfer(&s,8,0,2,SHARED_V4L2_SEMANTIC_ZERO,1,&pop)==-EIO);
    assert(!pop.popped); check(&s,2,0);
    shared_v4l2_semantics_reset(&s); admit(&s,1);
    shared_v4l2_semantics_set_capacity(&s,7);
    assert(shared_v4l2_semantics_error(&s)==-EBUSY && s.ghost.capacity==8);
    shared_v4l2_semantics_reset(&s); admit(&s,1);
    shared_v4l2_semantics_pop(&s,8,&pop);
    assert(!pop.popped && shared_v4l2_semantics_error(&s)==-EIO); check(&s,1,0);
    shared_v4l2_semantics_reset(&s); shared_v4l2_semantics_set_bounded(&s,false);
    admit(&s,1); shared_v4l2_semantics_pop(&s,8,&pop);
    assert(pop.popped && !shared_v4l2_semantics_error(&s));
}
static void capacities(void)
{
    for(u32 n=1;n<=SHARED_V4L2_GHOST_MAX_ENTRIES;n++) {
        struct shared_v4l2_semantics s;
        struct shared_v4l2_semantic_stats stats;
        init(&s,n);
        for(u32 i=0;i<n;i++) { admit(&s,i+1); transfer(&s,i,i+1); }
        assert(shared_v4l2_semantics_admit(&s,n,n+1,NULL)==SHARED_V4L2_GHOST_FULL);
        shared_v4l2_semantics_snapshot(&s,&stats);
        assert(stats.held_obligations==n && stats.total_obligations==n && stats.ghost_depth==0);
        assert(stats.peak_obligations==n && !stats.preservation_failures);
        for(u32 i=0;i<n;i++) assert(!shared_v4l2_semantics_release(&s,i));
        shared_v4l2_semantics_snapshot(&s,&stats);
        assert(stats.total_obligations==0 && s.ghost.capacity==n);
        pthread_mutex_destroy(&s.ghost.lock);
    }
}

static struct shared_v4l2_semantics concurrent;
static atomic_bool publisher_done;
static void *publish(void *unused)
{
    (void)unused;
    for(u32 seq=1;seq<=100000;seq++) {
        shared_v4l2_semantics_admit(&concurrent,8,seq,NULL);
        if((seq%31)==0) sched_yield();
        struct shared_v4l2_semantic_stats s;
        shared_v4l2_semantics_snapshot(&concurrent,&s);
        assert(s.total_obligations==s.ghost_depth+s.held_obligations);
        assert(s.total_obligations<=8 && s.peak_obligations<=8 && !s.preservation_failures);
    }
    atomic_store(&publisher_done,true); return NULL;
}
static void *consume(void *unused)
{
    (void)unused; int idx=0;
    for(;;) {
        u32 head;
        if(!shared_v4l2_semantics_peek(&concurrent,8,&head)) {
            if(atomic_load(&publisher_done)) break;
            sched_yield(); continue;
        }
        transfer(&concurrent,idx,head);
        sched_yield(); /* Admit attempts between transfer and return stay bounded. */
        assert(!shared_v4l2_semantics_release(&concurrent,idx));
        idx=(idx+1)%8;
    }
    return NULL;
}
static void concurrency(void)
{
    pthread_t p,c;
    init(&concurrent,8); atomic_init(&publisher_done,false);
    assert(!pthread_create(&p,NULL,publish,NULL));
    assert(!pthread_create(&c,NULL,consume,NULL));
    assert(!pthread_join(p,NULL) && !pthread_join(c,NULL));
    check(&concurrent,0,0);
    assert(concurrent.history_hits && concurrent.ghost.skipped_full);
    assert(concurrent.history_hits==concurrent.ghost.admitted);
}

/* Minimal external callbacks; QBUF and transfer helpers below are production. */
struct v4l2_buffer { u32 index; };
struct cadence { unsigned in_flight; };
struct ops {
    void (*release_history_mapping)(void *,int);
    int (*release_history_mapping_checked)(void *,int);
    int (*unbind)(void *,int);
    void (*holder_put)(void *,int);
    void (*holder_note_qbuf)(void *,int);
};
struct shared_v4l2_delivery_client {
    struct shared_v4l2_semantics *semantics;
    struct shared_v4l2_user_buffer_queue *user_queue;
    int buf_count,hardware_count,fd_id,pid;
    u32 semantic_capacity;
    void *owner;
    int *waitq;
    struct cadence *stats;
    const struct ops *ops;
};
static bool delivery_client_valid(const struct shared_v4l2_delivery_client *c)
{ return c && c->semantics && c->user_queue && c->ops; }
static void wake_up_all(int *q) { (*q)++; }
#define V4L2_SHARED_EV_USER_RETURN 1
#define V4L2_SHARED_EV_HISTORY_DELIVER 2
#define V4L2_SHARED_BACKING_HW 3
#define V4L2_SHARED_BACKING_HISTORY 4
#define V4L2_SHARED_BACKING_NONE 5
static unsigned returned_events,notes,releases,holder_puts;
static void adapter_rec_user_return(int event,int fd,int pid,u32 seq,int idx,u8 kind,int user,u64 ns)
{ (void)event;(void)fd;(void)pid;(void)seq;(void)idx;(void)kind;(void)user;(void)ns; returned_events++; }
static void adapter_rec_history_outcome(int fd,int pid,u8 event,u32 seq)
{ (void)fd;(void)pid;(void)event;(void)seq; }
/* PRODUCTION_HELPERS */
static struct shared_v4l2_semantics qs;
static struct shared_v4l2_user_buffer_queue qu;
static int release_result=1,unbind_result,wakes;
static u32 concurrent_admit_seq;
static bool assert_no_early_credit;
static int checked_release(void *owner,int idx)
{
    (void)owner;(void)idx; releases++;
    if(assert_no_early_credit) {
        check(&qs,7,1);
        assert(shared_v4l2_semantics_admit(&qs,8,concurrent_admit_seq++,NULL)==SHARED_V4L2_GHOST_FULL);
        assert(!returned_events);
    }
    return release_result;
}
static void old_release(void *owner,int idx) { (void)owner;(void)idx; releases++; }
static int unbind(void *owner,int idx) { (void)owner;(void)idx; return unbind_result; }
static void holder_put(void *owner,int idx)
{
    (void)owner;(void)idx; holder_puts++;
    if(assert_no_early_credit) {
        check(&qs,7,1);
        assert(shared_v4l2_semantics_admit(&qs,8,concurrent_admit_seq++,NULL)==SHARED_V4L2_GHOST_FULL);
    }
}
static void note(void *owner,int idx) { (void)owner;(void)idx; notes++; }
static const struct ops ops={old_release,checked_release,unbind,holder_put,note};
static struct cadence cadence;
static struct shared_v4l2_delivery_client qc;
static void init_q(void)
{
    init(&qs,8); shared_v4l2_user_queue_init(&qu);
    cadence.in_flight=0;
    qc=(struct shared_v4l2_delivery_client){.semantics=&qs,.user_queue=&qu,
        .buf_count=8,.hardware_count=4,.semantic_capacity=8,.waitq=&wakes,.stats=&cadence,.ops=&ops};
    for(u32 i=0;i<8;i++) {
        struct v4l2_buffer b={.index=i}; assert(!shared_v4l2_delivery_qbuf(&qc,&b));
    }
    check(&qs,0,0); returned_events=notes=releases=holder_puts=0; wakes=0;
}
static void claim_transfer(enum shared_v4l2_user_backing_kind kind,int idx)
{
    assert(shared_v4l2_user_queue_claim(&qu,8,4,idx,false)==idx);
    /* During mapping/claim the pending entry remains charged. */
    check(&qs,8,0);
    assert(shared_v4l2_semantics_admit(&qs,8,9,NULL)==SHARED_V4L2_GHOST_FULL);
    u32 depth;
    assert(!delivery_transfer(&qc,idx,1,123,SHARED_V4L2_SEMANTIC_HISTORY,&depth));
    assert(depth==8); check(&qs,7,1);
    shared_v4l2_user_queue_commit(&qu,idx,kind,0); cadence.in_flight=1;
}
static void return_order(void)
{
    init_q();
    for(u32 i=1;i<=8;i++) admit(&qs,i);
    claim_transfer(SHARED_V4L2_USER_BACKING_PRIVATE,0);
    assert_no_early_credit=true; concurrent_admit_seq=10;
    struct v4l2_buffer b={.index=0};
    assert(!shared_v4l2_delivery_qbuf(&qc,&b));
    check(&qs,7,0); assert(qu.buffers[0].queued && !qu.buffers[0].transition);
    assert(returned_events==1 && notes==1 && releases==1 && !cadence.in_flight);
    assert(shared_v4l2_delivery_qbuf(&qc,&b)==-EINVAL); /* Duplicate QBUF. */
    check(&qs,7,0); admit(&qs,11); check(&qs,8,0);
}
static void failed_return(void)
{
    init_q(); for(u32 i=1;i<=8;i++) admit(&qs,i);
    claim_transfer(SHARED_V4L2_USER_BACKING_PRIVATE,0);
    struct v4l2_buffer b={.index=0}; release_result=-ENOMEM;
    assert(shared_v4l2_delivery_qbuf(&qc,&b)==-ENOMEM);
    check(&qs,7,1); assert(!returned_events && !notes && cadence.in_flight==1);
    assert(!qu.buffers[0].queued && !qu.buffers[0].transition);
    assert(qu.buffers[0].backing_kind==SHARED_V4L2_USER_BACKING_PRIVATE);
    assert(shared_v4l2_semantics_error(&qs)==-ENOMEM);
    release_result=1; assert(!shared_v4l2_delivery_qbuf(&qc,&b));
    check(&qs,7,0); assert(returned_events==1 && notes==1);
}
static void missing_mapping(void)
{
    init_q(); for(u32 i=1;i<=8;i++) admit(&qs,i);
    claim_transfer(SHARED_V4L2_USER_BACKING_PRIVATE,0);
    struct v4l2_buffer b={.index=0}; release_result=0;
    assert(shared_v4l2_delivery_qbuf(&qc,&b)==-EIO);
    check(&qs,7,1); assert(!returned_events && !notes);
}
static void hardware_return(void)
{
    init_q(); for(u32 i=1;i<=8;i++) admit(&qs,i);
    claim_transfer(SHARED_V4L2_USER_BACKING_HW,4);
    struct v4l2_buffer b={.index=4}; unbind_result=-EFAULT;
    assert(shared_v4l2_delivery_qbuf(&qc,&b)==-EFAULT);
    check(&qs,7,1); assert(!holder_puts && !returned_events && !notes);
    unbind_result=0; assert_no_early_credit=true; concurrent_admit_seq=10;
    /* Already-failed consumer rejects further admissions, so no hook here. */
    assert_no_early_credit=false;
    assert(!shared_v4l2_delivery_qbuf(&qc,&b)); check(&qs,7,0);
    assert(holder_puts==1 && returned_events==1 && !cadence.in_flight);
}
static void claim_rollback(void)
{
    init_q(); for(u32 i=1;i<=8;i++) admit(&qs,i);
    int idx=shared_v4l2_user_queue_claim(&qu,8,4,-1,true);
    assert(idx>=0); check(&qs,8,0);
    shared_v4l2_user_queue_rollback(&qu,8,idx);
    assert(qu.buffers[idx].queued && !qu.buffers[idx].transition);
    check(&qs,8,0);
    assert(shared_v4l2_semantics_admit(&qs,8,9,NULL)==SHARED_V4L2_GHOST_FULL);
}
int main(int argc,char **argv)
{
    assert(argc==2);
    if(!strcmp(argv[1],"held-six")) held_six();
    else if(!strcmp(argv[1],"wrap")) ring_wrap();
    else if(!strcmp(argv[1],"resync")) resync();
    else if(!strcmp(argv[1],"failure-reset")) failure_reset();
    else if(!strcmp(argv[1],"eviction-race")) eviction_completion_race();
    else if(!strcmp(argv[1],"invalid")) invalid_transition();
    else if(!strcmp(argv[1],"capacities")) capacities();
    else if(!strcmp(argv[1],"concurrency")) concurrency();
    else if(!strcmp(argv[1],"return-order")) return_order();
    else if(!strcmp(argv[1],"failed-return")) failed_return();
    else if(!strcmp(argv[1],"missing-mapping")) missing_mapping();
    else if(!strcmp(argv[1],"hardware-return")) hardware_return();
    else if(!strcmp(argv[1],"rollback")) claim_rollback();
    else return 2;
    return 0;
}
'''


class BoundedHistory(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which("cc")
        if not compiler:
            raise unittest.SkipTest("cc required")
        temporary = tempfile.TemporaryDirectory(prefix="bounded-history-")
        cls.addClassCleanup(temporary.cleanup)
        directory = Path(temporary.name)
        (directory / "linux").mkdir()
        (directory / "compat.h").write_text(COMPAT)
        for name in ("types", "kernel", "string", "spinlock", "bitops"):
            (directory / "linux" / f"{name}.h").write_text('#include "compat.h"\n')
        source = (CORE / "v4l2-shared-delivery.c").read_text()
        signatures = ("static int delivery_fail(", "static int delivery_release_history(",
                      "static int delivery_transfer(", "static u8 delivery_backing_to_trace(",
                      "int shared_v4l2_delivery_qbuf(")
        production = "\n".join(extract_function(source, name) for name in signatures)
        (directory / "test.c").write_text(HARNESS.replace("/* PRODUCTION_HELPERS */", production))
        cls.binary = directory / "test"
        result = subprocess.run([compiler, "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                                 "-Wno-sign-compare", "-pthread", "-O2", "-I", str(directory),
                                 "-I", str(CORE), str(directory / "test.c"),
                                 *[str(CORE / f"v4l2-shared-{p}.c")
                                   for p in ("ghost", "semantics", "user-buffer")],
                                 "-o", str(cls.binary)], capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def run_case(self, case):
        result = subprocess.run([str(self.binary), case], capture_output=True, text=True, timeout=20)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_held_six_leaves_two_pending_credits(self): self.run_case("held-six")
    def test_fixed_ring_modulus_survives_4096_cycles(self): self.run_case("wrap")
    def test_resync_cannot_readmit_held_or_exceed_remaining_credits(self): self.run_case("resync")
    def test_first_fault_latches_and_reset_preserves_opt_in(self): self.run_case("failure-reset")
    def test_late_eviction_failure_does_not_poison_completed_obligation(self): self.run_case("eviction-race")
    def test_wrong_head_unguarded_pop_and_live_resize_fail_closed(self): self.run_case("invalid")
    def test_all_supported_capacities_bound_held_and_pending_together(self): self.run_case("capacities")
    def test_competing_publication_and_delivery_keep_total_bound(self): self.run_case("concurrency")
    def test_qbuf_releases_credit_only_after_backing_release(self): self.run_case("return-order")
    def test_failed_private_return_retains_credit_and_owned_slot(self): self.run_case("failed-return")
    def test_missing_private_mapping_does_not_release_credit(self): self.run_case("missing-mapping")
    def test_failed_hardware_unbind_retains_credit(self): self.run_case("hardware-return")
    def test_claim_rollback_keeps_pending_obligation(self): self.run_case("rollback")


if __name__ == "__main__":
    unittest.main()
