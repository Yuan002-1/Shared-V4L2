#!/usr/bin/env python3
"""Run production pool/history with modeled memcg primitives, not VM evidence."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from test_kernel_fastpath import COMPAT, CORE

MEMCG = r"""
struct mem_cgroup { int refs; };
struct mm_struct { struct mem_cgroup *memcg; };
struct task_struct { struct mm_struct *mm; struct mem_cgroup *active_memcg; };
static struct task_struct fake_task;
#define current (&fake_task)
static struct mem_cgroup *charged;
static unsigned int alloc_flags;
static int fail_alloc;
#define GFP_KERNEL_ACCOUNT 1
#define __GFP_ZERO 2
static inline struct mem_cgroup *get_mem_cgroup_from_mm(struct mm_struct *mm)
{ if (!mm || !mm->memcg) return NULL; mm->memcg->refs++; return mm->memcg; }
static inline void mem_cgroup_put(struct mem_cgroup *m)
{ assert(m->refs > 0); m->refs--; }
static inline struct mem_cgroup *set_active_memcg(struct mem_cgroup *m)
{ struct mem_cgroup *old = current->active_memcg; current->active_memcg=m; return old; }
static inline void *__vmalloc(size_t n, unsigned int flags)
{ charged=current->active_memcg; alloc_flags=flags; return fail_alloc ? NULL : calloc(1,n); }
"""
HARNESS = r"""
#include "v4l2-shared-pool.c"
#include "v4l2-shared-history.c"
#include "v4l2-shared-control.c"
void (*test_mutex_unlocked)(struct mutex *);
int main(void)
{
    struct mem_cgroup owner={0}, worker={0}, outer={0};
    struct mm_struct mm={&owner};
    struct shared_v4l2_history h;
    current->mm=&mm;
    shared_v4l2_history_init(&h);
    assert(shared_v4l2_pool_account_current(&h.pool)==0);
    assert(shared_v4l2_pool_account_current(&h.pool)==0 && owner.refs==1);
    mm.memcg=&worker; current->active_memcg=&outer;
    assert(shared_v4l2_pool_prepare_policy_locked(&h.pool,0,5000)==0);
    assert(charged==&owner && current->active_memcg==&outer);
    assert(alloc_flags==(GFP_KERNEL_ACCOUNT|__GFP_ZERO));
    for (int i=0;i<5000;i++) assert(((char *)h.pool.slots[0].data)[i]==0);
    fail_alloc=1;
    assert(shared_v4l2_pool_prepare_policy_locked(&h.pool,1,5000)==-ENOMEM);
    assert(current->active_memcg==&outer && owner.refs==1);
    assert(!h.pool.slots[1].allocated);
    fail_alloc=0;
    assert(shared_v4l2_pool_find_safety_free_locked(&h.pool,5000,32)==31);
    assert(charged==&owner && current->active_memcg==&outer);
    shared_v4l2_history_reset(&h);
    assert(h.pool.memcg==&owner && owner.refs==1 && !h.pool.slots[0].data);
    assert(shared_v4l2_pool_prepare_policy_locked(&h.pool,0,5000)==0);
    assert(charged==&owner); /* reset did not rebind to the worker */
    shared_v4l2_pool_destroy_locked(&h.pool);
    assert(owner.refs==0 && h.pool.memcg==NULL && worker.refs==0);
    shared_v4l2_pool_destroy_locked(&h.pool); /* no double put */
    charged=NULL;
    assert(shared_v4l2_pool_prepare_policy_locked(&h.pool,0,5000)==0);
    assert(charged==NULL); /* opt-out still uses vmalloc_user */
    assert(shared_v4l2_pool_account_current(&h.pool)==-EBUSY);
    shared_v4l2_pool_destroy_locked(&h.pool);
    mm.memcg=NULL;
    assert(shared_v4l2_pool_account_current(&h.pool)==-EOPNOTSUPP);
    return 0;
}
"""

class KernelMemcgBehavior(unittest.TestCase):
    def test_owner_failure_reset_safety_and_opt_out(self):
        if not shutil.which("cc"):
            self.skipTest("cc required")
        with tempfile.TemporaryDirectory(prefix="sv4l2-memcg-c-") as tmp:
            root=Path(tmp)
            (root/"linux/sched").mkdir(parents=True)
            (root/"compat.h").write_text(COMPAT+MEMCG)
            for name in ("kernel", "string", "spinlock", "mutex", "vmalloc",
                         "math64", "bitmap", "memcontrol", "sched/mm"):
                (root/f"linux/{name}.h").write_text('#include "compat.h"\n')
            (root/"linux/types.h").write_text('#include_next <linux/types.h>\n#include "compat.h"\n')
            (root/"main.c").write_text(HARNESS)
            subprocess.run(["cc","-std=gnu11","-Wall","-Wextra","-Werror",
                            "-Wno-sign-compare","-DCONFIG_MEMCG=1","-I",str(root),
                            "-I",str(CORE),str(root/"main.c"),"-o",str(root/"check")],
                           check=True, capture_output=True, text=True)
            subprocess.run([str(root/"check")],check=True,timeout=10)

if __name__ == "__main__":
    unittest.main()
