#!/usr/bin/env python3
"""Run current C window/copy/pool/history/semantics headroom regressions.

These device-free, serial tests exercise the entire production C units.  The
allocator, trace sink and kernel lock primitives are userspace shims; explicit
unlock hooks check selected interleavings, not arbitrary kernel concurrency.
"""

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

from test_kernel_fastpath import COMPAT, CORE
from test_kernel_window import PRIMITIVES


TRACE_SHIM = r"""
#pragma once
#include "compat.h"
/* TRACE_CONSTANTS */
static inline bool trace_v4l2_shared_frame_enabled(void) { return false; }
static inline void trace_v4l2_shared_frame(u8 event, int fd, int pid, u32 seq,
        int idx, u8 backing, u8 reason, u32 bytes, int user, u64 ns)
{
    (void)event; (void)fd; (void)pid; (void)seq; (void)idx; (void)backing;
    (void)reason; (void)bytes; (void)user; (void)ns;
}
"""

HARNESS = r"""
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include "v4l2-shared-copy.h"
#include "v4l2-shared-policy.h"
/* Include this whole unit to configure headroom and observe slot lifecycle. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#include "v4l2-shared-window.c"
#include "v4l2-shared-policy.c"
#pragma GCC diagnostic pop

spinlock_t *counted_lock = &window_lock;
unsigned int window_lock_calls;
void (*window_unlock_hook)(void), (*test_mutex_unlocked)(struct mutex *);
static int fail_after = -1, live_allocations;
static bool fail_once;
static unsigned int allocation_attempts;
static void (*allocation_hook)(void);
static long long invariants[SHARED_V4L2_INV_COUNT];
void shared_v4l2_invariant_inc(enum shared_v4l2_invariant i) { invariants[i]++; }
void shared_v4l2_invariant_add(enum shared_v4l2_invariant i, long long n)
{ invariants[i] += n; }
void *test_vmalloc(size_t size)
{
    void *p;
    allocation_attempts++;
    if (fail_after == 0) {
        if (fail_once) { fail_after = -1; fail_once = false; }
        return NULL;
    }
    if (fail_after > 0) fail_after--;
    p = calloc(1, size);
    if (p) live_allocations++;
    if (allocation_hook) {
        void (*hook)(void) = allocation_hook;
        allocation_hook = NULL;
        hook();
    }
    return p;
}
void test_vfree(void *p) { if (p) live_allocations--; free(p); }

#define CLIENTS 2
#define PAYLOAD 32
static struct shared_v4l2_history histories[CLIENTS];
static struct shared_v4l2_semantics semantics[CLIENTS];
static struct shared_v4l2_copy_client clients[CLIENTS];
static unsigned char payload[4][PAYLOAD];
static bool initialized, release_during_fanout;
static unsigned int callback_calls, callback_pressure_calls;

static void assert_unlocked(void)
{
    assert(!window_lock);
    for (int i = 0; i < CLIENTS; i++) {
        assert(!histories[i].lock.held);
        assert(!semantics[i].ghost.lock);
    }
}

static void fanout(const struct v4l2_buffer *meta, const void *src,
                   size_t bytes, bool headroom_pressure)
{
    struct shared_v4l2_copy_eviction_config config = {
        .headroom_pressure = headroom_pressure,
    };
    assert_unlocked();
    assert(meta->index < 4 && bytes == PAYLOAD);
    assert(window_slots[meta->index].lifecycle == SHARED_V4L2_WINDOW_SLOT_EVICTING);
    assert(shared_v4l2_window_seq_eviction_in_progress(meta->sequence));
    assert(!shared_v4l2_window_seq_resident(meta->sequence, NULL));
    assert(src == payload[meta->index]);
    callback_calls++;
    callback_pressure_calls += headroom_pressure;
    for (int i = 0; i < CLIENTS; i++) {
        if (i == 1 && release_during_fanout) {
            shared_v4l2_window_holder_put(0);
            assert(shared_v4l2_window_pinned_slots() == 1);
            release_during_fanout = false;
        }
        shared_v4l2_semantics_note_eviction(&semantics[i], 4, meta->sequence);
        shared_v4l2_copy_on_eviction(&clients[i], &config, meta, src, bytes);
    }
    assert_unlocked();
    /* Payload must remain protected until every client has been visited. */
    assert(window_slots[meta->index].lifecycle == SHARED_V4L2_WINDOW_SLOT_EVICTING);
}

static void setup(int limit)
{
    assert_unlocked();
    if (initialized)
        for (int i = 0; i < CLIENTS; i++) shared_v4l2_history_reset(&histories[i]);
    assert(live_allocations == 0);
    fail_after = -1;
    fail_once = false;
    allocation_attempts = 0;
    allocation_hook = NULL;
    callback_calls = callback_pressure_calls = 0;
    release_during_fanout = false;
    test_mutex_unlocked = NULL;
    window_unlock_hook = NULL;
    memset(invariants, 0, sizeof(invariants));
    adapter_hw_headroom = 2;
    shared_v4l2_window_reset(4);
    for (int i = 0; i < CLIENTS; i++) {
        shared_v4l2_history_init(&histories[i]);
        shared_v4l2_semantics_init(&semantics[i]);
        shared_v4l2_semantics_set_capacity(&semantics[i], 4);
        clients[i] = (struct shared_v4l2_copy_client) {
            .history = &histories[i], .semantics = &semantics[i],
            .semantic_capacity = 4, .capacity_limit = limit,
            .configured_frame_size = PAYLOAD, .fd_id = i, .comm = "test",
            .pre_eviction = fanout,
        };
    }
    initialized = true;
}

static void complete(int idx, u32 seq)
{
    struct v4l2_buffer meta = {
        .index = idx, .sequence = seq, .length = PAYLOAD, .bytesused = PAYLOAD,
    };
    for (int j = 0; j < PAYLOAD; j++) payload[idx][j] = (seq + j * 17) & 255;
    shared_v4l2_window_complete(idx, &meta, payload[idx]);
}

static void pin(int idx, u32 seq)
{
    int found = -1;
    bool fresh = false;
    complete(idx, seq);
    assert(shared_v4l2_window_holder_get(seq, &found, &fresh) ==
           SHARED_V4L2_WINDOW_HOLDER_OK);
    assert(found == idx && fresh);
}

static void two_holders(void)
{
    pin(0, 206); pin(1, 212);
    assert(shared_v4l2_window_pinned_slots() == 2);
    assert(shared_v4l2_window_resident_target() == 2);
}

static void admit(u32 seq)
{
    for (int i = 0; i < CLIENTS; i++)
        assert(shared_v4l2_semantics_admit(&semantics[i], 4, seq, NULL) ==
               SHARED_V4L2_GHOST_ADMITTED);
}

static int evict_to_target(void)
{
    struct shared_v4l2_window_frame frame;
    int count = 0;
    while (shared_v4l2_window_begin_oldest_eviction(&frame)) {
        fanout(&frame.meta, frame.data, frame.meta.bytesused, frame.headroom_pressure);
        assert(!shared_v4l2_window_finish_eviction(frame.index));
        assert(++count <= 4);
    }
    return count;
}

static void requeue_ready(void)
{
    struct v4l2_buffer meta;
    int idx;
    while ((idx = shared_v4l2_window_claim_next_requeue(0, &meta)) >= 0) {
        assert(!atomic_read(&window_slots[idx].consumer_refcnt));
        shared_v4l2_window_finish_requeue(idx, true);
    }
}

static int verify_private(int client, u32 seq)
{
    struct v4l2_buffer meta;
    void *data;
    size_t size;
    int idx = shared_v4l2_history_lookup(&histories[client], seq, &meta, &data, &size);
    assert(idx >= 0 && meta.sequence == seq && size == PAYLOAD);
    assert(meta.bytesused == PAYLOAD);
    for (int j = 0; j < PAYLOAD; j++)
        assert(((unsigned char *)data)[j] == ((seq + j * 17) & 255));
    assert(histories[client].pool.slots[idx].safety_only);
    assert(histories[client].pool.capacity == 0);
    return idx;
}

static void consume(int client, u32 seq)
{
    struct shared_v4l2_semantic_pop_result pop;
    verify_private(client, seq);
    shared_v4l2_semantics_pop(&semantics[client], 4, &pop);
    assert(pop.popped && pop.seq == seq && pop.observed);
    shared_v4l2_semantics_account_delivery(&semantics[client],
                                         SHARED_V4L2_SEMANTIC_HISTORY, PAYLOAD);
    shared_v4l2_copy_reclaim_nonlive(&clients[client]);
}

static void sustained_pressure_then_recovery(void)
{
    struct shared_v4l2_window_frame frame;
    setup(4); two_holders();
    for (u32 seq = 213; seq <= 218; seq++) {
        int slot = 2 + (seq & 1);
        complete(slot, seq); admit(seq);
        assert(evict_to_target() == (seq == 213 ? 3 : 1));
        assert(!shared_v4l2_window_seq_resident(seq, NULL));
        for (int i = 0; i < CLIENTS; i++) verify_private(i, seq);
        requeue_ready();
        /* Overwrite the actual capture backing before validating delivery. */
        memset(payload[slot], 0xee, PAYLOAD);
        consume(0, seq);
        if (seq > 213) consume(1, seq - 1);
        assert(histories[0].pool.safety_slots == 0);
        assert(histories[1].pool.safety_slots == 1);
    }
    consume(1, 218);
    for (int i = 0; i < CLIENTS; i++) {
        assert(histories[i].copy_ops == 6 && histories[i].headroom_copy_ops == 6);
        assert(histories[i].copy_bytes == 6 * PAYLOAD);
        assert(histories[i].pool.safety_slots == 0 && histories[i].pool.used == 0);
        assert(histories[i].pool.peak_safety_slots <= 2);
        assert(semantics[i].history_hits == 6 && !semantics[i].misses);
        assert(!histories[i].slot_full_misses && !histories[i].headroom_failures);
    }
    assert(callback_calls == 8 && callback_pressure_calls == 8);
    assert(shared_v4l2_window_holder_put(0)); requeue_ready();
    complete(2, 219); admit(219);
    assert(evict_to_target() == 0);
    assert(shared_v4l2_window_seq_resident(219, NULL));
    assert(shared_v4l2_window_snapshot(2, &frame) && !frame.headroom_pressure);
    for (int i = 0; i < CLIENTS; i++) {
        int idx;
        bool fresh;
        struct shared_v4l2_semantic_pop_result pop;
        assert(shared_v4l2_window_holder_get(219, &idx, &fresh) ==
               SHARED_V4L2_WINDOW_HOLDER_OK);
        assert(idx == 2 && fresh);
        shared_v4l2_semantics_pop_zero(&semantics[i], 4, PAYLOAD, &pop);
        assert(pop.popped && pop.seq == 219);
        shared_v4l2_window_holder_put(idx);
        assert(histories[i].copy_ops == 6 && !histories[i].pool.safety_slots);
    }
}

static void producer_pressure_is_latched(void)
{
    struct shared_v4l2_window_frame frame;
    setup(4); two_holders(); complete(2, 213); admit(213);
    /* First retire held frames.  They remain pinned in EVICT_PENDING. */
    for (int i = 0; i < 2; i++) {
        assert(shared_v4l2_window_begin_oldest_eviction(&frame));
        assert(frame.index == i && frame.headroom_pressure);
        assert(!shared_v4l2_window_finish_eviction(frame.index));
    }
    assert(shared_v4l2_window_begin_oldest_eviction(&frame));
    assert(frame.index == 2 && frame.headroom_pressure);
    release_during_fanout = true;
    fanout(&frame.meta, frame.data, PAYLOAD, frame.headroom_pressure);
    assert(!release_during_fanout && shared_v4l2_window_pinned_slots() == 1);
    assert(!shared_v4l2_window_finish_eviction(2));
    for (int i = 0; i < CLIENTS; i++) consume(i, 213);
}

static void ordinary_eviction_without_headroom(void)
{
    struct shared_v4l2_window_frame frame;
    setup(4);
    for (int i = 0; i < 3; i++) complete(i, 300 + i);
    admit(300);
    assert(shared_v4l2_window_begin_oldest_eviction(&frame));
    assert(frame.meta.sequence == 300 && !frame.headroom_pressure);
    fanout(&frame.meta, frame.data, PAYLOAD, frame.headroom_pressure);
    assert(!shared_v4l2_window_finish_eviction(frame.index));
    for (int i = 0; i < CLIENTS; i++) {
        assert(!histories[i].copy_ops && !histories[i].pool.safety_slots);
        assert(histories[i].slot_full_misses == 1);
    }
    assert(!allocation_attempts);
}

static void fallback_fanout_and_duplicate(void)
{
    bool wake = false;
    int idx;
    bool fresh;
    setup(4); two_holders(); complete(2, 213); admit(213);
    assert(shared_v4l2_window_holder_get(213, &idx, &fresh) ==
           SHARED_V4L2_WINDOW_HOLDER_HEADROOM);
    assert(idx == 2 && !fresh);
    assert(!shared_v4l2_copy_headroom_fallback(&clients[0], 2, 213, &wake));
    assert(wake && callback_calls == 1 && callback_pressure_calls == 1);
    assert(window_slots[2].lifecycle == SHARED_V4L2_WINDOW_SLOT_EVICT_PENDING);
    for (int i = 0; i < CLIENTS; i++) {
        verify_private(i, 213);
        assert(histories[i].copy_ops == 1 && histories[i].headroom_copy_ops == 1);
        assert(histories[i].pool.safety_slots == 1);
    }
    requeue_ready(); memset(payload[2], 0, PAYLOAD);
    for (int i = 0; i < CLIENTS; i++) consume(i, 213);
    assert(live_allocations == 0);

    /* A previously materialized claimant must not copy its payload twice. */
    setup(4); two_holders(); complete(2, 213); admit(213);
    struct shared_v4l2_copy_eviction_config config = { .headroom_pressure = true };
    assert(shared_v4l2_copy_on_eviction(&clients[0], &config,
                                      &window_slots[2].meta, payload[2], PAYLOAD));
    assert(!shared_v4l2_copy_headroom_fallback(&clients[0], 2, 213, &wake));
    assert(wake && callback_calls == 1);
    for (int i = 0; i < CLIENTS; i++) {
        assert(histories[i].copy_ops == 1 && histories[i].pool.used == 1);
        consume(i, 213);
    }
}

static void fallback_release_before_claim(void)
{
    bool wake;
    int idx;
    bool fresh;
    setup(4); two_holders(); complete(2, 213); admit(213);
    assert(shared_v4l2_window_holder_get(213, &idx, &fresh) ==
           SHARED_V4L2_WINDOW_HOLDER_HEADROOM);
    shared_v4l2_window_holder_put(0);
    assert(shared_v4l2_window_pinned_slots() == 1);
    assert(!shared_v4l2_copy_headroom_fallback(&clients[0], idx, 213, &wake));
    assert(wake && callback_calls == 1 && callback_pressure_calls == 1);
    for (int i = 0; i < CLIENTS; i++) consume(i, 213);
}

static void fallback_uses_full_source_extent(void)
{
    struct shared_v4l2_semantic_pop_result pop;
    bool wake;
    setup(4); two_holders(); complete(2, 213); admit(213);
    /* A synthetic small claimant must not truncate another client's copy. */
    clients[0].configured_frame_size = PAYLOAD / 2;
    assert(!shared_v4l2_copy_headroom_fallback(&clients[0], 2, 213, &wake));
    assert(wake && callback_calls == 1);
    assert(histories[0].copy_ops == 1 && histories[0].copy_bytes == PAYLOAD / 2);
    assert(histories[1].copy_ops == 1 && histories[1].copy_bytes == PAYLOAD);
    verify_private(1, 213);
    memset(payload[2], 0, PAYLOAD);
    consume(1, 213);
    shared_v4l2_semantics_pop(&semantics[0], 4, &pop);
    assert(pop.popped && pop.seq == 213);
    shared_v4l2_copy_reclaim_nonlive(&clients[0]);
    assert(!live_allocations);
}

static void reuse_between_snapshot_and_claim(void)
{
    assert(histories[0].lock.held && !window_lock);
    assert(!callback_calls);
    /* The source generation changes after the snapshot, before its claim. */
    complete(2, 214);
}

static void failed_claim_releases_unused_safety(void)
{
    bool wake = true;
    setup(4); two_holders(); complete(2, 213); admit(213);
    allocation_hook = reuse_between_snapshot_and_claim;
    assert(shared_v4l2_copy_headroom_fallback(&clients[0], 2, 213, &wake) == -EAGAIN);
    assert(!allocation_hook && !wake && !callback_calls);
    assert(!live_allocations && allocation_attempts == 1);
    assert(!histories[0].pool.used && !histories[0].pool.safety_slots);
    assert(histories[0].pool.alloc_slots == 1 && histories[0].pool.release_slots == 1);
    assert(histories[0].headroom_retries == 1 && !histories[0].headroom_failures);
    assert(!histories[0].copy_ops);
    assert(shared_v4l2_window_seq_resident(214, NULL));
    assert(!shared_v4l2_window_seq_eviction_in_progress(214));
    for (int i = 0; i < CLIENTS; i++)
        assert(shared_v4l2_semantics_contains(&semantics[i], 4, 213));

    /* Missing fanout cannot silently retire a peer's only source. */
    setup(4); two_holders(); complete(2, 213); admit(213);
    clients[0].pre_eviction = NULL;
    assert(shared_v4l2_copy_headroom_fallback(&clients[0], 2, 213, &wake) == -EINVAL);
    assert(!wake && !callback_calls && !allocation_attempts);
    assert(shared_v4l2_window_seq_resident(213, NULL));
}

static void bounded_and_allocation_failure(void)
{
    bool wake = true;
    setup(2); two_holders();
    for (u32 seq = 213; seq <= 215; seq++) {
        complete(2, seq); admit(seq); evict_to_target(); requeue_ready();
    }
    for (int i = 0; i < CLIENTS; i++) {
        assert(histories[i].pool.safety_slots == 2 && histories[i].pool.used == 2);
        assert(histories[i].copy_ops == 2 && histories[i].headroom_failures == 1);
        assert(histories[i].slot_full_misses == 1);
        verify_private(i, 213); verify_private(i, 214);
        assert(shared_v4l2_semantics_contains(&semantics[i], 4, 215));
    }
    assert(allocation_attempts == 4 && live_allocations == 4);
    setup(2); two_holders(); complete(2, 213); admit(213);
    fail_after = 0;
    assert(evict_to_target() == 3);
    for (int i = 0; i < CLIENTS; i++) {
        assert(!histories[i].pool.used && !histories[i].pool.safety_slots);
        assert(!histories[i].copy_ops && histories[i].headroom_failures == 1);
        assert(histories[i].slot_full_misses == 1);
        assert(shared_v4l2_semantics_contains(&semantics[i], 4, 213));
    }
    assert(allocation_attempts == 2 && !live_allocations);
    setup(2); two_holders(); complete(2, 213); admit(213); fail_after = 0;
    assert(shared_v4l2_copy_headroom_fallback(&clients[0], 2, 213, &wake) == -ENOMEM);
    assert(!wake && !callback_calls && !live_allocations);
    assert(shared_v4l2_window_seq_resident(213, NULL));
    assert(!shared_v4l2_window_seq_eviction_in_progress(213));
    assert(histories[0].headroom_failures == 1);
    fail_after = -1;
    assert(!shared_v4l2_copy_headroom_fallback(&clients[0], 2, 213, &wake));
    for (int i = 0; i < CLIENTS; i++) consume(i, 213);
}

static void mapped_safety_is_retained_until_return(void)
{
    struct shared_v4l2_semantic_pop_result pop;
    bool wake;
    setup(4); two_holders(); complete(2, 213); admit(213);
    assert(!shared_v4l2_copy_headroom_fallback(&clients[0], 2, 213, &wake));
    int slot = verify_private(0, 213);
    assert(!shared_v4l2_history_mark_mapped(&histories[0], slot, 0));
    shared_v4l2_semantics_pop(&semantics[0], 4, &pop);
    assert(pop.popped && pop.seq == 213);
    shared_v4l2_copy_reclaim_nonlive(&clients[0]);
    assert(histories[0].pool.used == 1 && histories[0].pool.safety_slots == 1);
    verify_private(0, 213);
    mutex_lock(&histories[0].lock);
    histories[0].pool.slots[slot].mapped_idx = -1;
    histories[0].private_slot[0] = -1;
    mutex_unlock(&histories[0].lock);
    shared_v4l2_copy_reclaim_nonlive(&clients[0]);
    assert(!histories[0].pool.used && !histories[0].pool.safety_slots);
    consume(1, 213);
    assert(!live_allocations);
}

static unsigned int eager_admit_calls, eager_reject_calls;

static bool eager_admit(void *owner, u32 seq, bool emit_trace)
{
    struct shared_v4l2_copy_client *client = owner;
    (void)emit_trace;
    eager_admit_calls++;
    /* The real eager path must never admit an uncopied obligation. */
    assert(client->history->lock.held);
    assert(shared_v4l2_pool_find_seq_locked(&client->history->pool, seq) >= 0);
    return shared_v4l2_semantics_admit(client->semantics, 4, seq, NULL) ==
           SHARED_V4L2_GHOST_ADMITTED;
}

static void eager_reject(void *owner, u32 seq)
{
    struct shared_v4l2_copy_client *client = owner;
    assert(!client->history->lock.held);
    eager_reject_calls++;
    shared_v4l2_semantics_note_full(client->semantics, seq, NULL);
}

static void eager_setup(void)
{
    setup(4);
    eager_admit_calls = eager_reject_calls = 0;
    clients[0].owner = &clients[0];
    clients[0].admit = eager_admit;
    clients[0].admit_skip_full = eager_reject;
    mutex_lock(&histories[0].lock);
    for (int i = 0; i < 4; i++) {
        assert(!shared_v4l2_pool_prepare_policy_locked(&histories[0].pool,
                                                      i, PAYLOAD));
        histories[0].pool.capacity++;
    }
    mutex_unlock(&histories[0].lock);
}

static bool eager_publish(u32 seq)
{
    struct v4l2_buffer meta = {
        .sequence = seq, .length = PAYLOAD, .bytesused = PAYLOAD / 2,
    };
    memset(payload[0], seq & 255, PAYLOAD);
    return shared_v4l2_copy_fixed_publish(&clients[0], &meta, payload[0],
                                         meta.bytesused);
}

static void eager_success_and_duplicate(void)
{
    eager_setup();
    assert(eager_publish(10));
    assert(eager_admit_calls == 1 && !eager_reject_calls);
    assert(histories[0].copy_ops == 1 && histories[0].copy_bytes == PAYLOAD / 2);
    assert(histories[0].pool.capacity == 4 && histories[0].pool.used == 1);
    assert(semantics[0].ghost.admitted == 1 && semantics[0].ghost.count == 1);
    int slot = shared_v4l2_pool_find_seq_locked(&histories[0].pool, 10);
    assert(slot >= 0);
    assert(!memcmp(histories[0].pool.slots[slot].data, payload[0], PAYLOAD / 2));
    assert(!eager_publish(10));
    assert(eager_admit_calls == 1 && eager_reject_calls == 1);
    assert(histories[0].copy_ops == 1 && semantics[0].ghost.admitted == 1);
    assert(!semantics[0].ghost.skipped_full); /* Duplicate remains ignored. */
}

static void eager_full_and_no_private_slot(void)
{
    struct shared_v4l2_semantic_pop_result pop;
    eager_setup();
    for (u32 seq = 10; seq < 14; seq++) assert(eager_publish(seq));
    assert(!eager_publish(14));
    assert(eager_admit_calls == 4 && eager_reject_calls == 1);
    assert(histories[0].copy_ops == 4 && histories[0].copy_bytes == 2 * PAYLOAD);
    assert(semantics[0].ghost.admitted == 4 && semantics[0].ghost.skipped_full == 1);

    /* A dequeued, still mapped frame consumes a slot even with FIFO space. */
    int slot = shared_v4l2_pool_find_seq_locked(&histories[0].pool, 10);
    assert(!shared_v4l2_history_mark_mapped(&histories[0], slot, 0));
    shared_v4l2_semantics_pop(&semantics[0], 4, &pop);
    assert(pop.popped && pop.seq == 10 && semantics[0].ghost.count == 3);
    assert(!eager_publish(15));
    assert(eager_admit_calls == 4 && eager_reject_calls == 2);
    assert(histories[0].copy_ops == 4 && semantics[0].ghost.admitted == 4);
    assert(semantics[0].ghost.skipped_full == 2);
}

static void pop_after_full_check(void)
{
    struct shared_v4l2_semantic_pop_result pop;
    assert(!semantics[0].ghost.lock && semantics[0].ghost.count == 4);
    shared_v4l2_semantics_pop(&semantics[0], 4, &pop);
    assert(pop.popped && pop.seq == 10 && semantics[0].ghost.count == 3);
}

static void eager_full_check_then_dqbuf(void)
{
    eager_setup();
    for (u32 seq = 10; seq < 14; seq++) assert(eager_publish(seq));
    /* The first ghost unlock is can_admit's. Model a DQBUF at that boundary. */
    counted_lock = &semantics[0].ghost.lock;
    window_unlock_hook = pop_after_full_check;
    assert(!eager_publish(14));
    counted_lock = &window_lock;
    assert(!window_unlock_hook && semantics[0].ghost.count == 3);
    assert(eager_admit_calls == 4 && eager_reject_calls == 1);
    assert(!shared_v4l2_semantics_contains(&semantics[0], 4, 14));
    assert(histories[0].copy_ops == 4 && histories[0].copy_bytes == 2 * PAYLOAD);
    assert(semantics[0].ghost.admitted == 4 && semantics[0].ghost.skipped_full == 1);
    /* The following source frame can be copied and admitted normally. */
    assert(eager_publish(15));
    assert(histories[0].copy_ops == 5 && semantics[0].ghost.admitted == 5);
}

static void unified_copy_totals(void)
{
    struct shared_v4l2_copy_eviction_config config = {0};
    struct v4l2_buffer meta = {
        .sequence = 90, .length = PAYLOAD, .bytesused = PAYLOAD,
    };
    bool wake = false;
    eager_setup();
    assert(shared_v4l2_semantics_admit(&semantics[0], 4, 90, NULL) ==
           SHARED_V4L2_GHOST_ADMITTED);
    assert(shared_v4l2_copy_on_eviction(&clients[0], &config, &meta,
                                       payload[0], PAYLOAD));
    assert(histories[0].copy_ops == 1 && histories[0].copy_bytes == PAYLOAD);
    assert(!histories[0].holder_copy_ops && !histories[0].headroom_copy_ops);

    setup(4); pin(0, 90); admit(90);
    assert(!shared_v4l2_copy_snapshot_held(&clients[0], 0, 90, &wake));
    assert(wake && histories[0].copy_ops == 1 && histories[0].copy_bytes == PAYLOAD);
    assert(histories[0].holder_copy_ops == 1 && histories[0].holder_copy_bytes == PAYLOAD);
    assert(!histories[0].headroom_copy_ops);
    assert(!shared_v4l2_copy_snapshot_held(&clients[0], 0, 90, &wake));
    assert(histories[0].copy_ops == 1); /* Existing backing is reused. */

    setup(4); two_holders(); complete(2, 213); admit(213);
    assert(!shared_v4l2_copy_headroom_fallback(&clients[0], 2, 213, &wake));
    for (int i = 0; i < CLIENTS; i++) {
        assert(histories[i].copy_ops == 1 && histories[i].copy_bytes == PAYLOAD);
        assert(histories[i].headroom_copy_ops == 1);
        assert(histories[i].headroom_copy_bytes == PAYLOAD);
        assert(!histories[i].holder_copy_ops);
    }
}

static void bounded_setup(int limit)
{
    setup(limit);
    for (int i = 0; i < CLIENTS; i++) {
        clients[i].semantic_capacity = limit;
        shared_v4l2_semantics_set_capacity(&semantics[i], limit);
        shared_v4l2_semantics_set_bounded(&semantics[i], true);
    }
}

static void bounded_hold(int client, u32 seq, int user)
{
    struct shared_v4l2_semantic_pop_result pop;
    int slot = shared_v4l2_pool_find_seq_locked(&histories[client].pool, seq);
    assert(slot >= 0);
    assert(!shared_v4l2_history_mark_mapped(&histories[client], slot, user));
    assert(!shared_v4l2_semantics_transfer(&semantics[client],
        clients[client].semantic_capacity, user, seq,
        SHARED_V4L2_SEMANTIC_HISTORY, PAYLOAD, &pop));
    assert(pop.popped && pop.seq == seq);
}

static void bounded_return(int client, int user)
{
    mutex_lock(&histories[client].lock);
    int slot = histories[client].private_slot[user];
    assert(slot >= 0 && histories[client].pool.slots[slot].mapped_idx == user);
    histories[client].pool.slots[slot].mapped_idx = -1;
    histories[client].private_slot[user] = -1;
    assert(shared_v4l2_history_invalidate_slot_locked(&histories[client], slot));
    if (histories[client].pool.slots[slot].safety_only)
        shared_v4l2_pool_release_locked(&histories[client].pool, slot);
    mutex_unlock(&histories[client].lock);
    assert(!shared_v4l2_semantics_release(&semantics[client], user));
}

static void bounded_ordinary_eviction(void)
{
    struct shared_v4l2_window_frame frame;
    bounded_setup(4);
    /* A normal recycle, with zero PI allocation and no pinned source. */
    for (int i = 0; i < 3; i++) complete(i, 300 + i);
    admit(300);
    assert(shared_v4l2_window_begin_oldest_eviction(&frame));
    assert(!frame.headroom_pressure);
    fanout(&frame.meta, frame.data, PAYLOAD, frame.headroom_pressure);
    assert(!shared_v4l2_window_finish_eviction(frame.index));
    requeue_ready(); memset(payload[0], 0xee, PAYLOAD);
    for (int i = 0; i < CLIENTS; i++) {
        verify_private(i, 300);
        assert(histories[i].copy_ops == 1 && histories[i].pool.safety_slots == 1);
        assert(!histories[i].slot_full_misses && !histories[i].headroom_fallbacks);
        assert(!shared_v4l2_semantics_error(&semantics[i]));
        bounded_hold(i, 300, 0);
        shared_v4l2_copy_reclaim_nonlive(&clients[i]);
        verify_private(i, 300); /* Reclaim must not touch a mapped obligation. */
        bounded_return(i, 0);
        assert(!histories[i].pool.safety_slots);
    }
    assert(!live_allocations && allocation_attempts == CLIENTS);
}

static void bounded_holding_six_and_policy_promotion(void)
{
    struct shared_v4l2_copy_eviction_config config = {0};
    struct v4l2_buffer meta = {.length = PAYLOAD, .bytesused = PAYLOAD};
    bounded_setup(8);
    for (u32 seq = 400; seq < 408; seq++) {
        meta.sequence = seq;
        for (int j = 0; j < PAYLOAD; j++) payload[0][j] = (seq + j * 17) & 255;
        assert(shared_v4l2_semantics_admit(&semantics[0], 8, seq, NULL) ==
               SHARED_V4L2_GHOST_ADMITTED);
        assert(shared_v4l2_copy_on_eviction(&clients[0], &config, &meta,
                                          payload[0], PAYLOAD));
        if (seq < 406) bounded_hold(0, seq, seq - 400);
    }
    assert(semantics[0].ghost.count == 2 && semantics[0].held_obligations == 6);
    assert(histories[0].pool.used == 8 && histories[0].pool.safety_slots == 8);
    assert(shared_v4l2_semantics_admit(&semantics[0], 8, 408, NULL) ==
           SHARED_V4L2_GHOST_FULL);
    unsigned before = allocation_attempts;
    /* PI catches up without waiting for every safety payload to be returned. */
    mutex_lock(&histories[0].lock);
    void *backing[8];
    for (int i = 0; i < 8; i++) backing[i] = histories[0].pool.slots[i].data;
    struct shared_v4l2_policy_resize_result resize;
    shared_v4l2_policy_resize_locked(&histories[0], 8, 8, PAYLOAD, &resize);
    assert(!resize.error && resize.capacity_before == 0 && resize.capacity_after == 8);
    for (int i = 0; i < 8; i++) {
        assert(histories[0].pool.slots[i].data == backing[i]);
        assert(histories[0].pool.slots[i].valid);
    }
    mutex_unlock(&histories[0].lock);
    assert(allocation_attempts == before && before == 8);
    assert(!histories[0].pool.safety_slots && histories[0].pool.capacity == 8);
    for (u32 seq = 400; seq < 408; seq++) {
        int slot = shared_v4l2_pool_find_seq_locked(&histories[0].pool, seq);
        assert(slot >= 0);
        for (int j = 0; j < PAYLOAD; j++)
            assert(((unsigned char *)histories[0].pool.slots[slot].data)[j] ==
                   ((seq + j * 17) & 255));
    }
    /* A pending shrink cannot strand free backing below a held tail. */
    bounded_return(0, 2); /* Safety allocated in reverse: seq402 occupies slot5. */
    histories[0].pool.retiring_slots = 4;
    assert(shared_v4l2_pool_find_free_locked(&histories[0].pool) < 0);
    assert(shared_v4l2_pool_find_safety_free_locked(&histories[0].pool,
                                                  PAYLOAD, 8) == 5);
    assert(allocation_attempts == before);
    meta.sequence = 409;
    assert(shared_v4l2_semantics_admit(&semantics[0], 8, 409, NULL) ==
           SHARED_V4L2_GHOST_ADMITTED);
    assert(shared_v4l2_copy_on_eviction(&clients[0], &config, &meta,
                                      payload[0], PAYLOAD));
    assert(histories[0].pool.used == 8 && allocation_attempts == before);
    assert(!shared_v4l2_semantics_error(&semantics[0]));
}

static void bounded_failure_is_local_and_explicit(void)
{
    struct shared_v4l2_copy_eviction_config config = {0};
    struct shared_v4l2_window_frame frame;
    bounded_setup(4);
    for (int i = 0; i < 3; i++) complete(i, 500 + i);
    admit(500);
    fail_after = 0; fail_once = true;
    assert(shared_v4l2_window_begin_oldest_eviction(&frame));
    assert(!frame.headroom_pressure);
    fanout(&frame.meta, frame.data, PAYLOAD, false);
    assert(!shared_v4l2_window_finish_eviction(frame.index));
    requeue_ready(); memset(payload[0], 0xee, PAYLOAD);
    assert(!shared_v4l2_window_seq_resident(500, NULL));
    assert(shared_v4l2_semantics_error(&semantics[0]) == -ENOMEM);
    assert(semantics[0].preservation_failures == 1);
    assert(semantics[0].preservation_seq == 500);
    assert(semantics[0].ghost.count == 1 && !semantics[0].misses);
    verify_private(1, 500);
    assert(!shared_v4l2_semantics_error(&semantics[1]));
    assert(histories[1].pool.used == 1 && histories[0].pool.used == 0);
    /* Restoring allocator availability cannot silently erase the first fault. */
    assert(!shared_v4l2_copy_on_eviction(&clients[0], &config, &frame.meta,
                                       payload[0], PAYLOAD));
    assert(semantics[0].preservation_failures == 1 && !histories[0].copy_ops);
}

static void bounded_missing_or_short_payload_is_failure(void)
{
    struct shared_v4l2_copy_eviction_config config = {0};
    struct v4l2_buffer meta = {.sequence = 510, .length = PAYLOAD,
                               .bytesused = PAYLOAD};
    bounded_setup(4); admit(510);
    assert(!shared_v4l2_copy_on_eviction(&clients[0], &config, &meta, NULL, PAYLOAD));
    assert(shared_v4l2_semantics_error(&semantics[0]) == -EIO);
    clients[1].configured_frame_size = PAYLOAD / 2;
    assert(!shared_v4l2_copy_on_eviction(&clients[1], &config, &meta,
                                       payload[0], PAYLOAD));
    assert(shared_v4l2_semantics_error(&semantics[1]) == -EMSGSIZE);
    assert(!allocation_attempts && !histories[0].copy_ops && !histories[1].copy_ops);
    bool wake = true;
    bounded_setup(4); two_holders(); complete(2, 213); admit(213);
    clients[0].configured_frame_size = PAYLOAD / 2;
    assert(shared_v4l2_copy_headroom_fallback(&clients[0], 2, 213, &wake) == -EMSGSIZE);
    assert(!wake && !callback_calls && !allocation_attempts);
    assert(shared_v4l2_semantics_error(&semantics[0]) == -EMSGSIZE);
}

static void bounded_eager_cannot_hide_missing_backing(void)
{
    eager_setup();
    shared_v4l2_semantics_set_bounded(&semantics[0], true);
    /* Static pool allocation/availability does not match the accepted budget. */
    histories[0].pool.retiring_slots = 4;
    assert(!eager_publish(600));
    assert(shared_v4l2_semantics_error(&semantics[0]) == -ENOSPC);
    assert(!semantics[0].ghost.admitted && !semantics[0].ghost.skipped_full);
    assert(!eager_admit_calls && !eager_reject_calls && !histories[0].copy_ops);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    if (!strcmp(argv[1], "sustained")) sustained_pressure_then_recovery();
    else if (!strcmp(argv[1], "latch")) producer_pressure_is_latched();
    else if (!strcmp(argv[1], "gates")) ordinary_eviction_without_headroom();
    else if (!strcmp(argv[1], "fallback")) fallback_fanout_and_duplicate();
    else if (!strcmp(argv[1], "release")) fallback_release_before_claim();
    else if (!strcmp(argv[1], "extent")) fallback_uses_full_source_extent();
    else if (!strcmp(argv[1], "claim")) failed_claim_releases_unused_safety();
    else if (!strcmp(argv[1], "bounds")) bounded_and_allocation_failure();
    else if (!strcmp(argv[1], "mapped")) mapped_safety_is_retained_until_return();
    else if (!strcmp(argv[1], "eager-success")) eager_success_and_duplicate();
    else if (!strcmp(argv[1], "eager-full")) eager_full_and_no_private_slot();
    else if (!strcmp(argv[1], "eager-race")) eager_full_check_then_dqbuf();
    else if (!strcmp(argv[1], "copy-totals")) unified_copy_totals();
    else if (!strcmp(argv[1], "bounded-ordinary")) bounded_ordinary_eviction();
    else if (!strcmp(argv[1], "bounded-held")) bounded_holding_six_and_policy_promotion();
    else if (!strcmp(argv[1], "bounded-failure")) bounded_failure_is_local_and_explicit();
    else if (!strcmp(argv[1], "bounded-payload")) bounded_missing_or_short_payload_is_failure();
    else if (!strcmp(argv[1], "bounded-eager")) bounded_eager_cannot_hide_missing_backing();
    else return 2;
    assert_unlocked();
    for (int i = 0; i < SHARED_V4L2_INV_COUNT; i++) assert(!invariants[i]);
    for (int i = 0; i < CLIENTS; i++) shared_v4l2_history_reset(&histories[i]);
    assert(!live_allocations);
    return 0;
}
"""


class KernelHeadroomProtection(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which("cc")
        if not compiler:
            raise unittest.SkipTest("cc is required for production C regressions")
        temporary = tempfile.TemporaryDirectory(prefix="sharedv4l2-headroom-")
        cls.addClassCleanup(temporary.cleanup)
        directory = Path(temporary.name)
        (directory / "linux").mkdir()
        (directory / "trace/events").mkdir(parents=True)
        compat = COMPAT.replace(
            "static inline void *vmalloc_user(size_t n) { return calloc(1, n); }",
            "void *test_vmalloc(size_t n);\n#define vmalloc_user test_vmalloc",
        ).replace(
            "static inline void vfree(void *p) { free(p); }",
            "void test_vfree(void *p);\n#define vfree test_vfree",
        )
        (directory / "compat.h").write_text(compat + PRIMITIVES, encoding="utf-8")
        for name in ("atomic", "bitmap", "delay", "kernel", "ktime", "math64",
                     "module", "mutex", "sched", "spinlock", "string",
                     "timekeeping", "vmalloc"):
            (directory / "linux" / f"{name}.h").write_text('#include "compat.h"\n')
        (directory / "linux/types.h").write_text(
            '#include_next <linux/types.h>\n#include "compat.h"\n'
        )
        trace = (CORE.parent / "include/trace/events/v4l2_shared.h").read_text()
        constants = "\n".join(re.findall(
            r"^#define V4L2_SHARED_(?:EV|BACKING|COPY)_\w+\s+\d+\s*$",
            trace, re.MULTILINE,
        ))
        (directory / "trace/events/v4l2_shared.h").write_text(
            TRACE_SHIM.replace("/* TRACE_CONSTANTS */", constants), encoding="utf-8"
        )
        harness = directory / "behavior.c"
        harness.write_text(HARNESS, encoding="utf-8")
        cls.binary = directory / "behavior"
        sources = [CORE / f"v4l2-shared-{name}.c" for name in
                   ("copy", "ghost", "semantics", "pool", "history", "control")]
        result = subprocess.run(
            [compiler, "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror",
             "-fsanitize=undefined", "-fno-sanitize-recover=all",
             "-I", str(directory), "-I", str(CORE), str(harness),
             *map(str, sources), "-o", str(cls.binary)],
            capture_output=True, text=True, timeout=30,
        )
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def run_case(self, name):
        result = subprocess.run([str(self.binary), name], capture_output=True,
                                text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_two_holders_preserve_both_fast_clients_and_then_regain_residency(self):
        self.run_case("sustained")

    def test_pressure_survives_holder_release_during_producer_fanout(self):
        self.run_case("latch")

    def test_ordinary_eviction_without_headroom_does_not_allocate_safety(self):
        self.run_case("gates")

    def test_dq_fallback_preserves_peers_before_requeue_without_duplicate_copy(self):
        self.run_case("fallback")

    def test_dq_claim_preserves_peers_after_initial_pressure_has_cleared(self):
        self.run_case("release")

    def test_safety_limits_and_allocator_failures_are_bounded(self):
        self.run_case("bounds")

    def test_short_claimant_backing_does_not_truncate_peer_payload(self):
        self.run_case("extent")

    def test_failed_claim_releases_allocation_and_missing_fanout_cannot_retire(self):
        self.run_case("claim")

    def test_mapped_safety_survives_reclaim_until_user_return(self):
        self.run_case("mapped")

    def test_eager_copy_counts_payload_and_does_not_recopy_duplicate(self):
        self.run_case("eager-success")

    def test_eager_rejects_full_fifo_and_unavailable_private_slot(self):
        self.run_case("eager-full")

    def test_eager_full_check_racing_with_dq_never_admits_uncopied_frame(self):
        self.run_case("eager-race")

    def test_copy_totals_include_policy_holder_and_headroom_without_double_count(self):
        self.run_case("copy-totals")

    def test_bounded_ordinary_eviction_preserves_before_pi_allocates(self):
        self.run_case("bounded-ordinary")

    def test_bounded_six_held_two_pending_and_busy_safety_promotion(self):
        self.run_case("bounded-held")

    def test_bounded_allocation_failure_is_latched_without_failing_peer(self):
        self.run_case("bounded-failure")

    def test_bounded_payload_absence_and_truncation_are_never_success(self):
        self.run_case("bounded-payload")

    def test_bounded_full_copy_backing_failure_is_not_a_full_queue_rejection(self):
        self.run_case("bounded-eager")


if __name__ == "__main__":
    unittest.main()
