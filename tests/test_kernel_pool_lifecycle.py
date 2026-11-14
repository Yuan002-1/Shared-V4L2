#!/usr/bin/env python3
"""Exercise production adapter close/shutdown functions with a serial C shim.

This is a lifecycle regression, not a camera experiment or a substitute for
Linux VMA/locking validation. The production function bodies are compiled
unchanged; the shim records cleanup, live openers and lock recursion.
"""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


SOURCE = (Path(__file__).resolve().parents[1] /
          "kernel/sharedv4l2/core/v4l2-shared-adapter.c")


def function_body(text, name):
    # These definitions have no braces in strings/comments before their body.
    import re
    match = re.search(r"static (?:bool|void|int) " + name +
                      r"\([^;]*?\)\n\{", text)
    if not match:
        raise AssertionError(f"missing production function: {name}")
    start = text.index("{", match.start())
    depth = 1
    end = start + 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[match.start():end]


SHIM = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define READ_ONCE(x) (x)
#define pr_info(...) ((void)0)
enum { OPENER_UNSET, OPENER_SECOND, OPENER_OTHER, OPENER_HW };
struct mutex { bool held; };
static void mutex_lock(struct mutex *m) { assert(!m->held); m->held = true; }
static void mutex_unlock(struct mutex *m) { assert(m->held); m->held = false; }
typedef int atomic_t;
static int atomic_read(atomic_t *n) { return *n; }
static int atomic_dec_return(atomic_t *n) { assert(*n > 0); return --*n; }
static void atomic_dec(atomic_t *n) { (void)atomic_dec_return(n); }
static struct mutex afh_lock;
#define spin_lock_irqsave(lock, flags) do { (flags) = 0; mutex_lock(lock); } while (0)
#define spin_unlock_irqrestore(lock, flags) do { (void)(flags); mutex_unlock(lock); } while (0)
struct uvc_adapter_fh;
struct file { struct uvc_adapter_fh *ctx; bool released; };
struct kref { bool released; };
struct uvc_adapter_fh {
    struct uvc_adapter_fh *next;
    struct file *file;
    int role;
    bool streaming, closing;
    struct kref refcount;
    int history;
    unsigned cleanups;
};
struct { struct uvc_adapter_fh *first; } afh_list;
#define list_for_each_entry(a, head, node) for ((a) = (head)->first; (a); (a) = (a)->next)
static bool adapter_bypass, started;
static atomic_t adapter_consumer_count, adapter_consumer_stream_count, adapter_open_count;
static struct mutex adapter_hw_init_mutex, queue_mutex;
static unsigned shutdowns, wakeups, rcu_waits;
static struct file *hw_file;
static struct mutex *shared_v4l2_producer_queue_lock(void) { return &queue_mutex; }
static bool shared_v4l2_producer_started(void) { return started; }
static void adapter_hw_shutdown_if_idle(bool, const struct uvc_adapter_fh *);
static int adapter_release(struct file *);
static struct uvc_adapter_fh *afh_find(struct file *f) { return f->ctx; }
static void afh_remove_locked(struct uvc_adapter_fh *a)
{
    struct uvc_adapter_fh **p = &afh_list.first;
    assert(afh_lock.held);
    while (*p != a) { assert(*p); p = &(*p)->next; }
    *p = a->next;
    a->closing = true;
}
static void synchronize_rcu(void) { assert(!afh_lock.held); rcu_waits++; }
static void adapter_fh_release_ref(struct kref *k) { (void)k; }
static void kref_put(struct kref *k, void (*release)(struct kref *))
{ assert(!k->released); k->released = true; release(k); }
static void adapter_native_wake_fd(struct uvc_adapter_fh *a) { assert(a); wakeups++; }
static void adapter_private_history_release_mappings(struct uvc_adapter_fh *a)
{ a->cleanups |= 1; }
static void adapter_synthetic_mappings_unbind(struct uvc_adapter_fh *a)
{ a->cleanups |= 2; }
static void adapter_user_buffers_release_all(struct uvc_adapter_fh *a)
{ a->cleanups |= 4; }
static void shared_v4l2_history_reset(int *history) { (*history)++; }
static int original_release(struct file *f)
{ assert(!f->released); f->released = true; return 17; }
static struct { int (*release)(struct file *); } orig_fops = { original_release };
static void shared_v4l2_producer_shutdown_locked(void)
{
    struct file *f = hw_file;
    assert(queue_mutex.held && adapter_hw_init_mutex.held);
    assert(!afh_lock.held);
    assert(started && adapter_consumer_count == 0);
    started = false;
    shutdowns++;
    hw_file = NULL;
    /* The real fput may enter release synchronously or later. Neither may
     * recurse into the lifecycle mutexes or adjust consumer counters. */
    if (f) assert(adapter_release(f) == 17);
}
static void add(struct uvc_adapter_fh *a, struct file *f, int role, bool streaming)
{
    memset(a, 0, sizeof(*a));
    memset(f, 0, sizeof(*f));
    f->ctx = a;
    a->file = f;
    a->role = role;
    a->streaming = streaming;
    a->next = afh_list.first;
    afh_list.first = a;
    adapter_open_count++;
    if (streaming && role != OPENER_HW) {
        adapter_consumer_count++;
        adapter_consumer_stream_count++;
    }
}
static void reset(void)
{
    afh_list.first = NULL;
    adapter_open_count = adapter_consumer_count = adapter_consumer_stream_count = 0;
    adapter_bypass = started = false;
    shutdowns = wakeups = rcu_waits = 0;
    hw_file = NULL;
    memset(&queue_mutex, 0, sizeof(queue_mutex));
    memset(&adapter_hw_init_mutex, 0, sizeof(adapter_hw_init_mutex));
    memset(&afh_lock, 0, sizeof(afh_lock));
}
static void pool(struct uvc_adapter_fh *a, struct file *f)
{ add(a, f, OPENER_HW, false); started = true; hw_file = f; }
"""

CASES = r"""
int main(void)
{
    struct uvc_adapter_fh a, b, hw;
    struct file fa, fb, fhw;

    /* Original failure: REQBUFS succeeded but external STREAMON never ran. */
    reset(); add(&a, &fa, OPENER_UNSET, false); pool(&hw, &fhw);
    assert(adapter_release(&fa) == 17);
    assert(a.cleanups == 7 && a.history == 1);
    assert(!started && shutdowns == 1);
    assert(fa.released && fhw.released && adapter_open_count == 0);
    assert(adapter_consumer_count == 0 && adapter_consumer_stream_count == 0);

    /* One pre-stream opener must not destroy another's prepared mappings. */
    reset(); add(&a, &fa, OPENER_UNSET, false);
    add(&b, &fb, OPENER_UNSET, false); pool(&hw, &fhw);
    adapter_release(&fa);
    assert(started && shutdowns == 0 && b.cleanups == 0 && !fhw.released);
    adapter_release(&fb);
    assert(!started && shutdowns == 1 && adapter_open_count == 0);

    /* Last streaming close, with a peer that has not reached STREAMON. */
    reset(); add(&a, &fa, OPENER_SECOND, true);
    add(&b, &fb, OPENER_UNSET, false); pool(&hw, &fhw);
    adapter_release(&fa);
    assert(started && shutdowns == 0 && wakeups == 1);
    assert(adapter_consumer_count == 0 && adapter_consumer_stream_count == 0);
    adapter_release(&fb);
    assert(!started && shutdowns == 1);

    /* STREAMOFF excludes only its own now-stopped opener, not its peer. */
    reset(); add(&a, &fa, OPENER_SECOND, false);
    add(&b, &fb, OPENER_UNSET, false); pool(&hw, &fhw);
    mutex_lock(&queue_mutex);
    adapter_hw_shutdown_if_idle(true, &a);
    mutex_unlock(&queue_mutex);
    assert(started && shutdowns == 0);
    adapter_release(&fb);
    assert(started && shutdowns == 0); /* a still owns an open file */
    mutex_lock(&queue_mutex);
    adapter_hw_shutdown_if_idle(true, &a);
    mutex_unlock(&queue_mutex);
    assert(!started && shutdowns == 1 && !fa.released);
    adapter_release(&fa);
    assert(shutdowns == 1 && adapter_open_count == 0);

    /* Open-only / failed startup closes do not run a synthetic shutdown. */
    reset(); add(&a, &fa, OPENER_UNSET, false);
    adapter_release(&fa);
    assert(shutdowns == 0 && adapter_open_count == 0 && a.cleanups == 7);

    /* Active peer streams keep the existing producer. */
    reset(); add(&a, &fa, OPENER_UNSET, false);
    add(&b, &fb, OPENER_SECOND, true); pool(&hw, &fhw);
    adapter_release(&fa);
    assert(started && shutdowns == 0 && adapter_consumer_count == 1);
    adapter_release(&fb);
    assert(!started && shutdowns == 1);

    /* Native bypass never enters the shared producer shutdown path. */
    reset(); adapter_bypass = true;
    add(&a, &fa, OPENER_UNSET, true); /* native counters are separate */
    adapter_consumer_count = adapter_consumer_stream_count = 0;
    adapter_release(&fa);
    assert(shutdowns == 0 && adapter_consumer_count == 0);
    puts("pool lifecycle: 7 scenarios passed");
    return 0;
}
"""


class PoolLifecycleTest(unittest.TestCase):
    def test_production_close_and_shutdown(self):
        compiler = shutil.which("cc")
        self.assertIsNotNone(compiler, "C compiler is required for lifecycle regression")
        text = SOURCE.read_text()
        functions = "\n\n".join(function_body(text, name) for name in (
            "adapter_has_other_external_openers",
            "adapter_hw_shutdown_if_idle", "adapter_release"))
        with tempfile.TemporaryDirectory(prefix="shared-pool-lifecycle-") as tmp:
            src = Path(tmp) / "test.c"
            binary = Path(tmp) / "test"
            src.write_text(SHIM + functions + CASES)
            compile_result = subprocess.run(
                [compiler, "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                 str(src), "-o", str(binary)], capture_output=True, text=True)
            self.assertEqual(compile_result.returncode, 0, compile_result.stderr)
            run = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertIn("7 scenarios passed", run.stdout)


if __name__ == "__main__":
    unittest.main()
