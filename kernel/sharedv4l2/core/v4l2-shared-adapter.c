// SPDX-License-Identifier: GPL-2.0
/*
 * v4l2-shared-adapter.c — SharedV4L2 multi-consumer capture adapter
 *
 * One internal vb2 session owns the physical device.  External file
 * descriptors retain independent V4L2 queue semantics through per-fd Ghost
 * FIFOs, share resident hardware backing, and receive private backing only
 * for off-window Ghost backlog or holder demand.
 *
 * file->private_data is never touched — it remains owned by the underlying
 * capture driver.
 */

#include <linux/atomic.h>
#include <linux/fs.h>
#include <linux/hashtable.h>
#include <linux/interrupt.h>
#include <linux/kref.h>
#include <linux/list.h>
#include <linux/lockdep.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/poll.h>
#include <linux/rculist.h>
#include <linux/rcupdate.h>
#include <linux/debugfs.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/timekeeping.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <linux/math64.h>
#include <linux/videodev2.h>
#include <media/v4l2-common.h>
#include <media/v4l2-dev.h>
#include <media/v4l2-device.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-shared-adapter.h>
#include <media/videobuf2-core.h>
#include <media/videobuf2-v4l2.h>
#include <trace/events/v4l2_shared.h>

#include "v4l2-shared-cadence.h"
#include "v4l2-shared-control.h"
#include "v4l2-shared-copy.h"
#include "v4l2-shared-delivery.h"
#include "v4l2-shared-history.h"
#include "v4l2-shared-holder.h"
#include "v4l2-shared-invariants.h"
#include "v4l2-shared-mapping.h"
#include "v4l2-shared-pool.h"
#include "v4l2-shared-policy.h"
#include "v4l2-shared-producer.h"
#include "v4l2-shared-records.h"
#include "v4l2-shared-semantics.h"
#include "v4l2-shared-stamp.h"
#include "v4l2-shared-user-buffer.h"
#include "v4l2-shared-window.h"

#define ADAPTER_MAX_BUFS SHARED_V4L2_GHOST_MAX_ENTRIES
#define ADAPTER_FH_SNAPSHOT_INLINE 32
#define ADAPTER_FH_SNAPSHOT_HEAP_MIN 256
#define ADAPTER_FH_HASH_BITS 6

/*
 * Synthetic buffer slots (index >= hw_buf_count) have no initial vb2 backing.
 * We synthesise their mmap offset as:
 *   m.offset = (ADAPTER_SHADOW_PGOFF_BASE + index) << PAGE_SHIFT
 * This puts them well above any real vb2 offset (~MBs range) so there is
 * no collision.  adapter_mmap installs a neutral VMA for this range; pages
 * are allocated only if userspace touches it before a real frame is bound.
 */
#define ADAPTER_SHADOW_PGOFF_BASE  0x00080000UL  /* = 512 MB / PAGE_SIZE */

/* bypass=1: skip all adapter logic, measure pure vb2 path as baseline */
static bool adapter_bypass;
module_param(adapter_bypass, bool, 0644);
MODULE_PARM_DESC(adapter_bypass, "0=normal, 1=passthrough (baseline measurement)");

/* attach=1: let V4L2 core wrap eligible capture devices at registration time */
static bool adapter_attach_enable = true;
module_param(adapter_attach_enable, bool, 0644);
MODULE_PARM_DESC(adapter_attach_enable,
	"Enable V4L2 core shared-capture adapter wrapping for eligible devices");

static bool adapter_recycle_inline_enable;
static int adapter_recycle_inline_set(const char *value,
				      const struct kernel_param *param);
static const struct kernel_param_ops adapter_recycle_inline_ops = {
	.set = adapter_recycle_inline_set,
	.get = param_get_bool,
};
module_param_cb(adapter_recycle_inline_enable, &adapter_recycle_inline_ops,
		&adapter_recycle_inline_enable, 0644);
MODULE_PARM_DESC(adapter_recycle_inline_enable,
	"Opt-in leased UVC work recycling; changes require no active Shared producer session");

/* Observes registration-time attachment; does not select or change a device. */
static int adapter_attached_video_nr = -1;
module_param(adapter_attached_video_nr, int, 0444);
MODULE_PARM_DESC(adapter_attached_video_nr,
	"Attached video device number, or -1 when no device is attached (read-only)");

static unsigned int adapter_pool_lifecycle_version = 1;
module_param(adapter_pool_lifecycle_version, uint, 0444);
MODULE_PARM_DESC(adapter_pool_lifecycle_version,
	"Pool lifecycle policy: 1=release last external opener, including pre-STREAMON probes");

static unsigned int adapter_input_selection_version = 1;
module_param(adapter_input_selection_version, uint, 0444);
MODULE_PARM_DESC(adapter_input_selection_version,
	"Input selection policy: 1=consumer reselect of current input is idempotent");

static unsigned int adapter_buffer_capabilities_version = 1;
module_param(adapter_buffer_capabilities_version, uint, 0444);
MODULE_PARM_DESC(adapter_buffer_capabilities_version,
	"Buffer capability policy: 1=external MMAP only, no DMA-BUF export");

static struct video_device *shared_adapter_vdev;

/* Opt-in accounting; no capacity/SP/CP policy change. Fixed for module life. */
static bool adapter_private_memcg_account;
module_param(adapter_private_memcg_account, bool, 0444);
MODULE_PARM_DESC(adapter_private_memcg_account,
	"Charge private image pages to the external opener's memory cgroup (default: off)");

/* Number of DMA capture buffers allocated by the internal hw session */
static int adapter_num_bufs = 4;
module_param(adapter_num_bufs, int, 0644);
MODULE_PARM_DESC(adapter_num_bufs, "Number of DMA capture buffers for hw session (default: 4)");

/* Enable holder reserve and proactive private snapshots. */
static bool adapter_holder_control_enable;
module_param(adapter_holder_control_enable, bool, 0644);
MODULE_PARM_DESC(adapter_holder_control_enable,
	"Apply Holder-aware PI reserve and pressure snapshots");

/* Keep a short RTO-estimated holder lease on hardware backing when it fits
 * within the configured capture horizon. The mandatory headroom fallback
 * still protects capture progress independently of this prediction.
 */
static bool adapter_holder_lease_gate_enable;
module_param(adapter_holder_lease_gate_enable, bool, 0644);
MODULE_PARM_DESC(adapter_holder_lease_gate_enable,
	"Defer proactive Holder snapshots when the selected hold estimate is shorter than frame period times the configured HW horizon");

/* 0 selects the actual internal hardware-buffer count K. */
static int adapter_holder_lease_horizon_buffers;
module_param(adapter_holder_lease_horizon_buffers, int, 0644);
MODULE_PARM_DESC(adapter_holder_lease_horizon_buffers,
	"Short-lease horizon in frame intervals; 0 uses the actual HW buffer count");

static int adapter_holder_risk_enter_generations = 2;
module_param(adapter_holder_risk_enter_generations, int, 0644);
MODULE_PARM_DESC(adapter_holder_risk_enter_generations,
	"Hold generations needed for a holder-risk sample (default: 2)");

static int adapter_holder_risk_enter_samples = 2;
module_param(adapter_holder_risk_enter_samples, int, 0644);
MODULE_PARM_DESC(adapter_holder_risk_enter_samples,
	"Consecutive risky QBUFs before holder-risk entry (default: 2)");

static int adapter_holder_risk_recover_samples = 4;
module_param(adapter_holder_risk_recover_samples, int, 0644);
MODULE_PARM_DESC(adapter_holder_risk_recover_samples,
	"Consecutive zero-generation QBUFs before holder-risk exit (default: 4)");

/* Optional measurement stamp shared by native and distributed routes.
 * Append mode records completion identity/time after the image payload.
 */
static bool adapter_stamp_enable = true;
module_param(adapter_stamp_enable, bool, 0644);
MODULE_PARM_DESC(adapter_stamp_enable,
	"Write the 24-byte frame-tail completion stamp carrying t0 (default true)");

static unsigned int adapter_stamp_mode;
static int adapter_stamp_mode_set(const char *value, const struct kernel_param *kp)
{
	unsigned int mode;
	int ret = kstrtouint(value, 0, &mode);

	if (ret || mode > SHARED_V4L2_STAMP_YUYV_INBAND)
		return -EINVAL;
	WRITE_ONCE(*(unsigned int *)kp->arg, mode);
	return 0;
}
static const struct kernel_param_ops adapter_stamp_mode_ops = {
	.set = adapter_stamp_mode_set,
	.get = param_get_uint,
};
module_param_cb(adapter_stamp_mode, &adapter_stamp_mode_ops, &adapter_stamp_mode, 0644);
MODULE_PARM_DESC(adapter_stamp_mode,
	"Completion stamp: 0=append-v1 (default), 1=640x480 YUYV in-band V4L2YUV1");
static bool adapter_source_queue_bound;
module_param(adapter_source_queue_bound, bool, 0444);
MODULE_PARM_DESC(adapter_source_queue_bound,
	"Exact selected capture queue is registered; unbound queues are never accepted");

/* Verbose per-frame traces are useful for debugging, but distort tail latency. */
static bool adapter_trace_verbose;
module_param(adapter_trace_verbose, bool, 0644);
MODULE_PARM_DESC(adapter_trace_verbose, "Enable verbose per-frame adapter traces");

/*
 * Per-fd history protection:
 *   per-fd ghost FIFO decides the exact seq to return;
 *   hardware resident window provides head-exact zero-copy;
 *   an adaptive private pool backs non-resident FIFO heads.
 */

static int adapter_pid_history_kp_x1000 = 600;
module_param(adapter_pid_history_kp_x1000, int, 0644);
MODULE_PARM_DESC(adapter_pid_history_kp_x1000,
	"PI private history proportional gain, fixed point x1000");

static int adapter_pid_history_ki_x1000 = 50;
module_param(adapter_pid_history_ki_x1000, int, 0644);
MODULE_PARM_DESC(adapter_pid_history_ki_x1000,
	"PI private history integral gain, fixed point x1000");

static int adapter_pid_history_max_step = ADAPTER_MAX_BUFS;
module_param(adapter_pid_history_max_step, int, 0644);
MODULE_PARM_DESC(adapter_pid_history_max_step,
	"Maximum requested private history slot adjustment per control tick, bounded by per-fd Ki");

static int adapter_pid_history_integral_limit = 12000;
module_param(adapter_pid_history_integral_limit, int, 0644);
MODULE_PARM_DESC(adapter_pid_history_integral_limit,
	"Private history PI integral clamp, fixed point x1000");

static int adapter_pid_history_static_capacity = -1;
static int adapter_static_capacity_set(const char *value,
				       const struct kernel_param *param)
{
	int capacity, ret = kstrtoint(value, 0, &capacity);

	if (ret || capacity == 0 || capacity < -1)
		return -EINVAL;
	WRITE_ONCE(*(int *)param->arg, capacity);
	return 0;
}
static const struct kernel_param_ops adapter_static_capacity_ops = {
	.set = adapter_static_capacity_set,
	.get = param_get_int,
};
module_param_cb(adapter_pid_history_static_capacity, &adapter_static_capacity_ops,
	       &adapter_pid_history_static_capacity, 0644);
MODULE_PARM_DESC(adapter_pid_history_static_capacity,
	"Private history capacity: -1=adaptive PI, >0=fixed slots");

static bool adapter_fixed_private_copy_enable;
module_param(adapter_fixed_private_copy_enable, bool, 0644);
MODULE_PARM_DESC(adapter_fixed_private_copy_enable,
	"Evaluation-only per-fd eager copy-all baseline; DQBUF returns private backing only");

/* Latched by each successful consumer REQBUFS; existing sessions keep their
 * contract.
 */
static bool adapter_bounded_history_enable;
module_param(adapter_bounded_history_enable, bool, 0644);
MODULE_PARM_DESC(adapter_bounded_history_enable,
	"Opt-in bounded pending-plus-held obligations with eviction-time preservation; latched at REQBUFS");

static bool adapter_route_trace_enable;
module_param(adapter_route_trace_enable, bool, 0644);
MODULE_PARM_DESC(adapter_route_trace_enable,
	"Trace one compact record for each successful semantic DQBUF");

/* ── Per-fd context ────────────────────────────────────────────────────────── */

enum uvc_opener_role {
	OPENER_UNSET  = 0,   /* not yet assigned — deferred to first STREAMON */
	OPENER_SECOND = 2,   /* first external streaming consumer             */
	OPENER_OTHER  = 3,   /* additional consumers                          */
	OPENER_HW     = 4,   /* internal handle owning hardware capture      */
};

/* ── Consumer routing ─────────────────────────────────────────────────────── */

/*
 * Both history kinds collapse onto BACKING_HISTORY: the record schema
 * distinguishes holder-private from history by a separate flag at delivery, not
 * by this enum, and return records exist to be paired by user_idx rather than
 * to attribute backing.
 */
static inline u8 adapter_user_backing_to_trace(
					enum shared_v4l2_user_backing_kind k)
{
	switch (k) {
	case SHARED_V4L2_USER_BACKING_HW:
		return V4L2_SHARED_BACKING_HW;
	case SHARED_V4L2_USER_BACKING_PRIVATE:
		return V4L2_SHARED_BACKING_HISTORY;
	case SHARED_V4L2_USER_BACKING_NONE:
	default:
		return V4L2_SHARED_BACKING_NONE;
	}
}

struct uvc_adapter_fh;
static int adapter_pid_history_limit(const struct uvc_adapter_fh *a);


static int  adapter_vma_remap_to_shadow(struct uvc_adapter_fh *a, int idx,
					void *shadow, size_t size);
static int  adapter_vma_remap_to_hw(struct uvc_adapter_fh *a, int idx,
				    int hw_idx);

struct uvc_adapter_fh {
	struct list_head     node;
	struct hlist_node    file_node;
	struct kref          refcount;
	struct file         *file;
	wait_queue_head_t    native_frame_wq;
	enum uvc_opener_role role;
	int                  opener_n;
	pid_t                owner_pid;
	char                 owner_comm[TASK_COMM_LEN];
	bool                 streaming;
	bool                 closing;

	int                         reqbufs_n;  /* accepted count from REQBUFS     */
	int                         buf_count;  /* actual buffer count after REQBUFS */
	struct shared_v4l2_cadence stats;

	/* Payload-free obligations, off-window backlog, and delivery outcomes. */
	struct shared_v4l2_semantics semantics;
	struct shared_v4l2_user_buffer_queue user_queue;
	struct shared_v4l2_holder holder;

	/* PID-gated per-fd private history protection. */
	struct shared_v4l2_history history;

	struct shared_v4l2_mapping_set mappings;
};

static LIST_HEAD(afh_list);
/* File lookup uses the index; producer fan-out still uses the RCU list. */
static DEFINE_HASHTABLE(afh_by_file, ADAPTER_FH_HASH_BITS);
static DEFINE_SPINLOCK(afh_lock);
static struct dentry *adapter_debugfs_dir;

static void adapter_fh_release_ref(struct kref *ref)
{
	struct uvc_adapter_fh *a = container_of(ref, struct uvc_adapter_fh,
						refcount);

	/* Mapping state remains alive until the last VMA releases its reference. */
	shared_v4l2_mapping_destroy(&a->mappings);
	shared_v4l2_pool_destroy_locked(&a->history.pool);

	kfree(a);
}

static void adapter_mapping_owner_get(void *owner)
{
	struct uvc_adapter_fh *a = owner;

	kref_get(&a->refcount);
}

static void adapter_mapping_owner_put(void *owner)
{
	struct uvc_adapter_fh *a = owner;

	kref_put(&a->refcount, adapter_fh_release_ref);
}

struct adapter_fh_snapshot {
	struct uvc_adapter_fh **entries;
	size_t count;
	struct uvc_adapter_fh *inline_entries[ADAPTER_FH_SNAPSHOT_INLINE];
};

/*
 * Return the complete non-closing membership count. Only a complete snapshot
 * acquires references; an undersized attempt leaves no references to unwind.
 * Raw pointers remain protected by afh_lock until all references are acquired.
 */
static size_t adapter_fh_snapshot_collect(struct uvc_adapter_fh **entries,
					 size_t capacity)
{
	struct uvc_adapter_fh *a;
	unsigned long flags;
	size_t count = 0;
	size_t i;

	spin_lock_irqsave(&afh_lock, flags);
	list_for_each_entry(a, &afh_list, node) {
		if (a->closing)
			continue;
		if (count < capacity)
			entries[count] = a;
		count++;
	}
	if (count <= capacity)
		for (i = 0; i < count; i++)
			kref_get(&entries[i]->refcount);
	spin_unlock_irqrestore(&afh_lock, flags);
	return count;
}

static int adapter_fh_snapshot_init(struct adapter_fh_snapshot *snapshot)
{
	size_t capacity = ARRAY_SIZE(snapshot->inline_entries);
	size_t count;

	snapshot->entries = snapshot->inline_entries;
	snapshot->count = 0;
	for (;;) {
		count = adapter_fh_snapshot_collect(snapshot->entries, capacity);
		if (count <= capacity) {
			snapshot->count = count;
			return 0;
		}

		/* Retry current membership after allocation, never a partial prefix. */
		if (snapshot->entries != snapshot->inline_entries)
			kfree(snapshot->entries);
		snapshot->entries = NULL;
		if (capacity > SIZE_MAX / 2)
			return -EOVERFLOW;
		capacity = max(count, capacity * 2);
		capacity = max_t(size_t, capacity, ADAPTER_FH_SNAPSHOT_HEAP_MIN);
		/* Every used entry is written under afh_lock; no zeroing is needed. */
		snapshot->entries = kmalloc_array(capacity,
						 sizeof(*snapshot->entries), GFP_KERNEL);
		if (!snapshot->entries)
			return -ENOMEM;
	}
}

/* Callers drop each entry's reference immediately after processing it. */
static void adapter_fh_snapshot_free(struct adapter_fh_snapshot *snapshot)
{
	if (snapshot->entries != snapshot->inline_entries)
		kfree(snapshot->entries);
}

static void adapter_native_wake_fd(struct uvc_adapter_fh *a)
{
	if (!a)
		return;
	wake_up_all(&a->native_frame_wq);
}

/*
 * A completed generation is relevant to every active Ghost FIFO.  Walk the
 * RCU-protected fd list and wake each per-fd queue without holding afh_lock
 * across scheduler/IPI work.
 */
static void adapter_native_wake_all_consumers_common(void)
{
	struct uvc_adapter_fh *a;
	rcu_read_lock();
	list_for_each_entry_rcu(a, &afh_list, node) {
		if (READ_ONCE(a->role) == OPENER_HW ||
		    !READ_ONCE(a->streaming) ||
		    READ_ONCE(a->closing))
			continue;
		wake_up_all(&a->native_frame_wq);
	}
	rcu_read_unlock();
}

/*
 * Cached producer format and stream params.  External consumers are answered
 * from these values, so they never enter vb2's busy queue configuration path.
 */
static struct v4l2_format     adapter_first_fmt;
static struct v4l2_streamparm adapter_first_parm;
static bool                   adapter_fmt_valid;
static bool                   adapter_parm_valid;

struct adapter_resource_snapshot {
	int policy_capacity;
	u32 allocated_slots;
	u32 safety_slots;
	u32 used_slots;
	u64 allocated_bytes;
	u64 allocated_page_bytes;
};

/* Caller holds the history mutex; report actual allocations, not targets. */
static void adapter_resources_collect_locked(
				const struct shared_v4l2_private_pool *pool,
				struct adapter_resource_snapshot *snapshot)
{
	int i;

	memset(snapshot, 0, sizeof(*snapshot));
	snapshot->policy_capacity = pool->capacity;
	for (i = 0; i < ADAPTER_MAX_BUFS; i++) {
		const struct shared_v4l2_private_slot *slot = &pool->slots[i];

		/* Include empty and mapped allocations, even outside policy C. */
		if (!slot->allocated)
			continue;
		snapshot->allocated_slots++;
		snapshot->allocated_bytes += slot->size;
		snapshot->allocated_page_bytes += PAGE_ALIGN(slot->size);
		if (slot->safety_only)
			snapshot->safety_slots++;
		if (slot->valid)
			snapshot->used_slots++;
	}
}

static int adapter_resources_show(struct seq_file *file, void *unused)
{
	struct adapter_fh_snapshot snapshot;
	u32 hardware_sizeimage;
	int hardware_slots;
	size_t i;
	int ret;

	ret = adapter_fh_snapshot_init(&snapshot);
	if (ret)
		return ret;
	hardware_slots = shared_v4l2_window_count();
	hardware_sizeimage = READ_ONCE(adapter_fmt_valid) ?
		READ_ONCE(adapter_first_fmt.fmt.pix.sizeimage) : 0;
	seq_puts(file, "fd_id,pid,policy_capacity,allocated_slots,safety_slots,used_slots,allocated_bytes,hardware_slots,hardware_sizeimage,allocated_page_bytes,neutral_pages,neutral_page_bytes\n");
	for (i = 0; i < snapshot.count; i++) {
		struct uvc_adapter_fh *a = snapshot.entries[i];
		struct adapter_resource_snapshot resources;
		unsigned long neutral_pages;

		if (READ_ONCE(a->role) != OPENER_HW) {
			mutex_lock(&a->history.lock);
			adapter_resources_collect_locked(&a->history.pool,
								 &resources);
			mutex_unlock(&a->history.lock);
			neutral_pages = atomic_long_read(&a->mappings.neutral_pages);
			/* Formatting and userspace copying do not hold the pool lock. */
			seq_printf(file, "%d,%d,%d,%u,%u,%u,%llu,%d,%u,%llu,%lu,%llu\n",
				a->opener_n, a->owner_pid,
				resources.policy_capacity, resources.allocated_slots,
				resources.safety_slots, resources.used_slots,
				resources.allocated_bytes, hardware_slots,
				hardware_sizeimage, resources.allocated_page_bytes,
				neutral_pages, (u64)neutral_pages * PAGE_SIZE);
		}
		kref_put(&a->refcount, adapter_fh_release_ref);
	}
	adapter_fh_snapshot_free(&snapshot);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(adapter_resources);

/* Non-blocking diagnostic snapshot: pressure must not stall the collector on
 * a private allocation/reclaim mutex. Fields of a busy pool remain unknown.
 */
static int adapter_consumer_service_show(struct seq_file *file, void *unused)
{
	struct adapter_fh_snapshot snapshot;
	size_t i;
	int ret = adapter_fh_snapshot_init(&snapshot);

	if (ret)
		return ret;
	seq_puts(file, "fd_id,pid,streaming,history_available,policy_capacity,allocated_slots,safety_slots,allocated_page_bytes,pi_target,control_ticks,ghost_depth,offwindow,admitted,skipped_full,shared_hits,history_hits,holder_hits,misses,neutral_page_bytes,hardware_slots,hardware_sizeimage,copy_ops,copy_bytes,copy_snapshot_ns,bounded_history,held_obligations,total_obligations,peak_obligations,preservation_failures,preservation_errno,preservation_seq\n");
	for (i = 0; i < snapshot.count; i++) {
		struct uvc_adapter_fh *a = snapshot.entries[i];
		struct adapter_resource_snapshot r;
		struct shared_v4l2_semantic_stats stats;
		s64 bytes = -1, target = -1, ticks = -1;
		s64 copy_ops = -1, copy_bytes = -1, copy_snapshot_ns = -1;
		bool available = false;

		if (READ_ONCE(a->role) == OPENER_HW)
			goto next;
		memset(&r, 0, sizeof(r));
		if (mutex_trylock(&a->history.lock)) {
			adapter_resources_collect_locked(&a->history.pool, &r);
			bytes = r.allocated_page_bytes;
			target = a->history.last_demand;
			ticks = a->history.control_ticks;
			/* All private payload copies use the history-store counters.
			 * This fd's timestamp and counters form one locked snapshot;
			 * a busy history remains unknown, never a synthetic zero.
			 */
			copy_ops = a->history.copy_ops;
			copy_bytes = a->history.copy_bytes;
			copy_snapshot_ns = ktime_get_ns();
			available = true;
			mutex_unlock(&a->history.lock);
		}
		shared_v4l2_semantics_snapshot(&a->semantics, &stats);
		seq_printf(file, "%d,%d,%d,%d,%d,%d,%d,%lld,%lld,%lld,%u,%u,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%d,%u,%lld,%lld,%lld,%u,%u,%u,%u,%llu,%d,%u\n",
			a->opener_n, a->owner_pid, READ_ONCE(a->streaming), available,
			available ? r.policy_capacity : -1,
			available ? (int)r.allocated_slots : -1,
			available ? (int)r.safety_slots : -1,
			bytes, target, ticks, stats.ghost_depth, stats.offwindow_count,
			stats.admitted, stats.skipped_full,
			stats.zero_hits, stats.history_hits, stats.holder_hits,
			stats.misses, (u64)atomic_long_read(&a->mappings.neutral_pages) * PAGE_SIZE,
			shared_v4l2_window_count(), READ_ONCE(adapter_fmt_valid) ?
			READ_ONCE(adapter_first_fmt.fmt.pix.sizeimage) : 0,
			copy_ops, copy_bytes, copy_snapshot_ns, stats.bounded_history,
			stats.held_obligations, stats.total_obligations,
			stats.peak_obligations, stats.preservation_failures,
			stats.preservation_errno, stats.preservation_seq);
next:
		kref_put(&a->refcount, adapter_fh_release_ref);
	}
	adapter_fh_snapshot_free(&snapshot);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(adapter_consumer_service);

static int adapter_capture_buffers_show(struct seq_file *file, void *unused)
{
	u32 lengths[SHARED_V4L2_WINDOW_MAX_ENTRIES];
	int count, i;

	count = shared_v4l2_window_allocation_snapshot(lengths,
						   ARRAY_SIZE(lengths));
	if (count < 0)
		return count;
	seq_puts(file, "video_nr,index,length,page_bytes\n");
	for (i = 0; i < count; i++)
		seq_printf(file, "%d,%d,%u,%llu\n",
			READ_ONCE(adapter_attached_video_nr), i, lengths[i],
			(u64)PAGE_ALIGN((unsigned long)lengths[i]));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(adapter_capture_buffers);

/* ── Per-fd Ghost FIFO and private backing pool ─────────────────────────── */

static void adapter_user_buffers_reset(struct uvc_adapter_fh *a)
{
	unsigned long flags;
	if (!a)
		return;

	spin_lock_irqsave(&a->user_queue.lock, flags);
	shared_v4l2_user_queue_reset_locked(&a->user_queue);
	shared_v4l2_holder_reset(&a->holder);
	spin_unlock_irqrestore(&a->user_queue.lock, flags);
}

static void adapter_user_buffers_release_all(struct uvc_adapter_fh *a)
{
	int hw_slots[ADAPTER_MAX_BUFS];
	/*
	 * Buffers the application still held when it closed.  Collected under
	 * the lock and emitted after it, like hw_slots, so tracing does not
	 * lengthen the critical section. Closing a file legitimately releases
	 * any backing that the application has not returned with QBUF.
	 */
	struct {
		int user_idx;
		int backing_idx;
		u8 backing;
	} reclaimed[ADAPTER_MAX_BUFS];
	int reclaim_count = 0;
	unsigned long flags;
	int hw_count = 0;
	int i;

	if (!a)
		return;

	spin_lock_irqsave(&a->user_queue.lock, flags);
	for (i = 0; i < ADAPTER_MAX_BUFS; i++) {
		if (!a->user_queue.buffers[i].queued &&
		    a->user_queue.buffers[i].backing_kind == SHARED_V4L2_USER_BACKING_HW &&
		    a->user_queue.buffers[i].backing_idx >= 0)
			hw_slots[hw_count++] = a->user_queue.buffers[i].backing_idx;
		if (!a->user_queue.buffers[i].queued &&
		    a->user_queue.buffers[i].backing_kind !=
			    SHARED_V4L2_USER_BACKING_NONE) {
			reclaimed[reclaim_count].user_idx = i;
			reclaimed[reclaim_count].backing_idx =
				a->user_queue.buffers[i].backing_idx;
			reclaimed[reclaim_count].backing =
				adapter_user_backing_to_trace(
					a->user_queue.buffers[i].backing_kind);
			reclaim_count++;
		}
	}
	shared_v4l2_user_queue_reset_locked(&a->user_queue);
	spin_unlock_irqrestore(&a->user_queue.lock, flags);
	if (reclaim_count) {
		u64 reclaim_ns = ktime_get_ns();

		for (i = 0; i < reclaim_count; i++)
			adapter_rec_user_return(V4L2_SHARED_EV_USER_RECLAIM,
						a->opener_n, a->owner_pid, 0,
						reclaimed[i].backing_idx,
						reclaimed[i].backing,
						reclaimed[i].user_idx,
						reclaim_ns);
	}
	for (i = 0; i < hw_count; i++)
		shared_v4l2_producer_holder_put(hw_slots[i]);
}

static u32 adapter_semantic_capacity(const struct uvc_adapter_fh *a);

static void adapter_semantic_reset(struct uvc_adapter_fh *a)
{
	int i;

	if (!a)
		return;
	shared_v4l2_semantics_reset(&a->semantics);
	mutex_lock(&a->history.lock);
	for (i = 0; i < ADAPTER_MAX_BUFS; i++)
		a->history.private_slot[i] = -1;
	mutex_unlock(&a->history.lock);
	if (adapter_trace_verbose && a->role != OPENER_HW)
		pr_info("[shared_v4l2_sem] event=reset fd_id=%d pid=%d comm=%s\n",
			a->opener_n, a->owner_pid, a->owner_comm);
}

static u32 adapter_semantic_capacity(const struct uvc_adapter_fh *a)
{
	u32 fallback;

	if (!a)
		return 0;
	fallback = a->reqbufs_n > 0 ? a->reqbufs_n : a->buf_count;
	if (!fallback)
		fallback = shared_v4l2_window_count();
	return shared_v4l2_semantics_capacity(&a->semantics, fallback);
}

static bool adapter_semantic_peek(struct uvc_adapter_fh *a, u32 *seq)
{
	return shared_v4l2_semantics_peek(&a->semantics,
		adapter_semantic_capacity(a), seq);
}

/* Holder control alone owns the lifetime samples used by its predictor. */
static bool adapter_holder_tracking_enabled(void)
{
	return READ_ONCE(adapter_holder_control_enable);
}

static u64 adapter_holder_frame_period_ns(void)
{
	const struct v4l2_fract *tpf;

	if (!READ_ONCE(adapter_parm_valid))
		return 0;
	tpf = &adapter_first_parm.parm.capture.timeperframe;
	if (!tpf->numerator || !tpf->denominator)
		return 0;
	return div64_u64((u64)NSEC_PER_SEC * tpf->numerator,
			 tpf->denominator);
}

static u32 adapter_holder_lease_horizon_clamped(void)
{
	int hw_buffers = max(shared_v4l2_window_count(), 1);
	int configured = READ_ONCE(adapter_holder_lease_horizon_buffers);

	if (configured <= 0)
		return (u32)hw_buffers;
	return (u32)clamp_t(int, configured, 1, hw_buffers);
}

static enum shared_v4l2_holder_control_action
adapter_holder_control_decide(struct uvc_adapter_fh *a, bool new_hw_pin,
			      struct shared_v4l2_holder_lease_decision *decision)
{
	struct shared_v4l2_holder_lease_config config;
	unsigned long flags;
	enum shared_v4l2_holder_control_action action;

	if (!decision)
		return SHARED_V4L2_HOLDER_CONTROL_NONE;
	memset(decision, 0, sizeof(*decision));
	if (!a)
		return SHARED_V4L2_HOLDER_CONTROL_NONE;
	config = (struct shared_v4l2_holder_lease_config) {
		.control_enabled = READ_ONCE(adapter_holder_control_enable),
		.new_hw_pin = new_hw_pin,
		.gate_enabled = READ_ONCE(adapter_holder_lease_gate_enable),
		.horizon_buffers = adapter_holder_lease_horizon_clamped(),
		.frame_period_ns = adapter_holder_frame_period_ns(),
		.pinned_slots = shared_v4l2_window_pinned_slots(),
		.max_pinned_slots = shared_v4l2_window_resident_target(),
	};
	spin_lock_irqsave(&a->user_queue.lock, flags);
	action = shared_v4l2_holder_decide_lease(&a->holder, &config,
						 decision);
	spin_unlock_irqrestore(&a->user_queue.lock, flags);
	return action;
}

static void adapter_holder_note_dq(struct uvc_adapter_fh *a,
				   const struct v4l2_buffer *meta)
{
	struct shared_v4l2_holder_delivery delivery;
	struct shared_v4l2_user_buffer_state *state;
	unsigned long flags;
	u32 producer_seq;
	u64 now_ns;

	if (!adapter_holder_tracking_enabled() || !a || !meta ||
	    meta->index >= ADAPTER_MAX_BUFS)
		return;
	now_ns = ktime_get_ns();
	producer_seq = meta->sequence;
	shared_v4l2_window_latest_sequence(&producer_seq);
	delivery = (struct shared_v4l2_holder_delivery) {
		.producer_seq = producer_seq,
		.dq_ns = now_ns,
	};
	spin_lock_irqsave(&a->user_queue.lock, flags);
	state = &a->user_queue.buffers[meta->index];
	shared_v4l2_holder_record_delivery(state, &delivery);
	spin_unlock_irqrestore(&a->user_queue.lock, flags);
}

static void adapter_holder_note_qbuf(struct uvc_adapter_fh *a, int idx)
{
	struct shared_v4l2_holder_snapshot snapshot;
	struct shared_v4l2_holder_risk_config risk_config;
	unsigned long flags;
	u64 hold_ns, now_ns;
	u32 hold_generations, producer_seq = 0;

	if (!adapter_holder_tracking_enabled() || !a || idx < 0 ||
	    idx >= ADAPTER_MAX_BUFS)
		return;
	now_ns = ktime_get_ns();
	shared_v4l2_window_latest_sequence(&producer_seq);
	spin_lock_irqsave(&a->user_queue.lock, flags);
	if (!shared_v4l2_holder_take_snapshot(&a->user_queue.buffers[idx], &snapshot)) {
		spin_unlock_irqrestore(&a->user_queue.lock, flags);
		return;
	}
	spin_unlock_irqrestore(&a->user_queue.lock, flags);

	hold_ns = now_ns > snapshot.dq_ns ? now_ns - snapshot.dq_ns : 0;
	hold_generations = producer_seq > snapshot.producer_seq ?
		producer_seq - snapshot.producer_seq : 0;
	risk_config = (struct shared_v4l2_holder_risk_config) {
		.tracking_enabled = adapter_holder_tracking_enabled(),
		.enter_generations = max_t(int,
			READ_ONCE(adapter_holder_risk_enter_generations), 1),
		.enter_samples = max_t(int,
			READ_ONCE(adapter_holder_risk_enter_samples), 1),
		.recover_samples = max_t(int,
			READ_ONCE(adapter_holder_risk_recover_samples), 1),
	};
	spin_lock_irqsave(&a->user_queue.lock, flags);
	shared_v4l2_holder_record_sample(&a->holder, snapshot.backing_kind,
					 hold_ns, hold_generations, &risk_config);
	spin_unlock_irqrestore(&a->user_queue.lock, flags);
}

static bool adapter_semantic_admit_impl(struct uvc_adapter_fh *a, u32 seq,
					bool emit_trace)
{
	enum shared_v4l2_ghost_admit_result result;
	u32 cap;
	u32 fifo_after = 0;
	const char *event = NULL;
	u8 rec_event = V4L2_SHARED_EV_ADMIT;

	if (!a || a->role == OPENER_HW || !a->streaming)
		return false;

	cap = adapter_semantic_capacity(a);

	result = shared_v4l2_semantics_admit(&a->semantics, cap, seq,
					    &fifo_after);
	switch (result) {
	case SHARED_V4L2_GHOST_ADMITTED:
		event = "admit";
		break;
	case SHARED_V4L2_GHOST_FULL:
		event = "admit_skip_full";
		rec_event = V4L2_SHARED_EV_ADMIT_SKIP_FULL;
		break;
	case SHARED_V4L2_GHOST_DUPLICATE:
		break;
	}
	/*
	 * Admission refused because G_i is full is not an expired skip: the
	 * protocol requires pre-admission and post-admission loss to stay
	 * separable, so they are distinct event kinds.
	 */
	/*
	 * Admission needs a real clock reading: a zero sorts ahead of every
	 * produce event and corrupts trace replay.  The _enabled() guard keeps
	 * the clock read off the path when the tracepoint is unused.
	 */
	if (emit_trace && event && trace_v4l2_shared_frame_enabled())
		trace_v4l2_shared_frame(rec_event, a->opener_n, a->owner_pid,
					seq, -1, V4L2_SHARED_BACKING_NONE,
					V4L2_SHARED_COPY_NONE, 0, -1,
					ktime_get_ns());
	if (adapter_trace_verbose && event)
		pr_info("[shared_v4l2_sem] event=%s fd_id=%d pid=%d comm=%s seq=%u fifo_after=%u capacity=%u\n",
			event, a->opener_n, a->owner_pid, a->owner_comm,
			seq, fifo_after, cap);
	return rec_event == V4L2_SHARED_EV_ADMIT && event;
}

static bool adapter_semantic_admit(struct uvc_adapter_fh *a, u32 seq)
{
	return adapter_semantic_admit_impl(a, seq, true);
}

static bool adapter_copy_admit(void *owner, u32 seq, bool emit_trace)
{
	return adapter_semantic_admit_impl(owner, seq, emit_trace);
}

static void adapter_copy_admit_skip_full(void *owner, u32 seq)
{
	struct uvc_adapter_fh *a = owner;
	u32 fifo_after;

	if (!a || a->role == OPENER_HW || !a->streaming)
		return;
	if (!shared_v4l2_semantics_note_full(&a->semantics, seq,
					     &fifo_after))
		return;
	trace_v4l2_shared_frame(V4L2_SHARED_EV_ADMIT_SKIP_FULL,
				a->opener_n, a->owner_pid, seq, -1,
				V4L2_SHARED_BACKING_NONE,
				V4L2_SHARED_COPY_NONE, 0, -1, ktime_get_ns());
	if (adapter_trace_verbose)
		pr_info("[shared_v4l2_sem] event=admit_skip_full fd_id=%d pid=%d comm=%s seq=%u fifo_after=%u capacity=%u reason=no_private_slot\n",
			a->opener_n, a->owner_pid, a->owner_comm, seq,
			fifo_after, adapter_semantic_capacity(a));
}

static void adapter_semantic_admit_all(u32 seq)
{
	struct uvc_adapter_fh *afh;
	unsigned long flags;

	spin_lock_irqsave(&afh_lock, flags);
	list_for_each_entry(afh, &afh_list, node)
		adapter_semantic_admit(afh, seq);
	spin_unlock_irqrestore(&afh_lock, flags);
}

static bool adapter_semantic_resync_to_hw_window(
					struct uvc_adapter_fh *a,
					u32 last_missed_seq,
					u32 *oldest_seq,
					u32 *newest_seq,
					u32 *admitted_count)
{
	u32 seqs[ADAPTER_MAX_BUFS];
	unsigned long afh_flags;
	u32 count = 0;
	u32 admitted = 0;

	if (!a || a->role == OPENER_HW || !a->streaming)
		return false;

	/*
	 * Keep the same lock order as adapter_semantic_admit_all(): this makes
	 * the empty-queue check and the replacement admission atomic with
	 * respect to a concurrently completed producer frame.
	 */
	spin_lock_irqsave(&afh_lock, afh_flags);

	/* Snapshot only consumer-visible resident generations. */
	count = shared_v4l2_window_snapshot_resident_sequences(
		seqs, ARRAY_SIZE(seqs));

	if (count == 0 || last_missed_seq >= seqs[0]) {
		spin_unlock_irqrestore(&afh_lock, afh_flags);
		return false;
	}

	if (!shared_v4l2_semantics_resync_if_empty(&a->semantics,
			adapter_semantic_capacity(a), seqs, count, &admitted)) {
		spin_unlock_irqrestore(&afh_lock, afh_flags);
		return false;
	}

	if (oldest_seq)
		*oldest_seq = seqs[0];
	if (newest_seq)
		*newest_seq = seqs[admitted - 1];
	if (admitted_count)
		*admitted_count = admitted;

	spin_unlock_irqrestore(&afh_lock, afh_flags);
	/*
	 * A resync admits resident frames only after G_i becomes empty.
	 * copy_bytes carries how many generations were re-admitted.
	 */
	trace_v4l2_shared_frame(V4L2_SHARED_EV_RESYNC, a->opener_n,
				a->owner_pid, seqs[0], -1,
				V4L2_SHARED_BACKING_NONE,
				V4L2_SHARED_COPY_NONE, admitted,
				(int)last_missed_seq, ktime_get_ns());
	return true;
}

static void adapter_semantic_note_eviction_all(u32 seq)
{
	struct uvc_adapter_fh *afh;
	unsigned long flags;

	/* Match the established afh_lock -> per-fd semantics lock ordering. */
	spin_lock_irqsave(&afh_lock, flags);
	list_for_each_entry(afh, &afh_list, node) {
		if (afh->role == OPENER_HW || !afh->streaming || afh->closing)
			continue;
		shared_v4l2_semantics_note_eviction(&afh->semantics,
			adapter_semantic_capacity(afh), seq);
	}
	spin_unlock_irqrestore(&afh_lock, flags);
}

static size_t adapter_frame_bytes_from_meta(const struct v4l2_buffer *meta,
					    size_t nbytes)
{
	size_t frame_size = adapter_fmt_valid ?
		(size_t)adapter_first_fmt.fmt.pix.sizeimage : nbytes;

	if (!frame_size && meta)
		frame_size = meta->length;
	if (!frame_size)
		frame_size = nbytes;
	return frame_size;
}

static int adapter_pid_history_limit(const struct uvc_adapter_fh *a)
{
	if (!a)
		return 0;
	return shared_v4l2_policy_capacity_limit(adapter_semantic_capacity(a));
}

static void adapter_private_history_pre_eviction(const struct v4l2_buffer *meta,
						 const void *src, size_t nbytes,
						 bool headroom_pressure);

static void adapter_copy_client(struct uvc_adapter_fh *a,
				struct shared_v4l2_copy_client *client)
{
	*client = (struct shared_v4l2_copy_client) {
		.history = &a->history,
		.semantics = &a->semantics,
		.semantic_capacity = adapter_semantic_capacity(a),
		.capacity_limit = adapter_pid_history_limit(a),
		.configured_frame_size = adapter_frame_bytes_from_meta(NULL, 0),
		.fd_id = a->opener_n,
		.pid = a->owner_pid,
		.comm = a->owner_comm,
		.owner = a,
		.admit = adapter_copy_admit,
		.admit_skip_full = adapter_copy_admit_skip_full,
		.pre_eviction = adapter_private_history_pre_eviction,
		.verbose = READ_ONCE(adapter_trace_verbose),
		.route_trace = READ_ONCE(adapter_route_trace_enable),
	};
}

static void adapter_private_history_invalidate_slot_locked(struct uvc_adapter_fh *a,
							   int idx)
{
	if (a)
		shared_v4l2_history_invalidate_slot_locked(&a->history, idx);
}

static void adapter_private_history_reclaim_nonlive(struct uvc_adapter_fh *a)
{
	struct shared_v4l2_copy_client client;

	if (!a)
		return;
	adapter_copy_client(a, &client);
	shared_v4l2_copy_reclaim_nonlive(&client);
}

static void adapter_private_history_pid_control_after_dq(
		struct uvc_adapter_fh *a, const struct v4l2_buffer *meta)
{
	struct shared_v4l2_policy_control_config policy_config;
	struct shared_v4l2_policy_control_input policy_input;
	struct shared_v4l2_policy_control_result result;
	struct v4l2_shared_control_record rec;
	u32 observed_peak, holder_reserve = 0;
	u64 now_ns, interval_ns;
	unsigned long flags;
	int limit, max_step, window;

	if (!a || READ_ONCE(adapter_pid_history_static_capacity) >= 0)
		return;
	window = clamp_t(int, adapter_semantic_capacity(a), 1, ADAPTER_MAX_BUFS);
	limit = adapter_pid_history_limit(a);
	max_step = min(clamp_t(int, READ_ONCE(adapter_pid_history_max_step),
			       1, ADAPTER_MAX_BUFS), limit);
	if (!shared_v4l2_policy_observe_dq(&a->history, window))
		return;

	adapter_private_history_reclaim_nonlive(a);
	observed_peak = shared_v4l2_semantics_take_peak(&a->semantics);
	if (READ_ONCE(adapter_holder_control_enable))
		holder_reserve = shared_v4l2_holder_reserve(true,
			READ_ONCE(a->holder.risk), adapter_pid_history_limit(a),
			a->stats.window_max_in_flight,
			shared_v4l2_window_resident_target());
	spin_lock_irqsave(&a->user_queue.lock, flags);
	a->stats.window_max_in_flight = a->stats.in_flight;
	spin_unlock_irqrestore(&a->user_queue.lock, flags);
	policy_config = (struct shared_v4l2_policy_control_config) {
		.actuator = {
			.kp_x1000 = READ_ONCE(adapter_pid_history_kp_x1000),
			.ki_x1000 = READ_ONCE(adapter_pid_history_ki_x1000),
			.integral_limit_x1000 =
				READ_ONCE(adapter_pid_history_integral_limit),
			.max_step = max_step,
			.capacity_limit = limit,
		},
	};
	policy_input = (struct shared_v4l2_policy_control_input) {
		.frame_size = adapter_frame_bytes_from_meta(meta, meta ? meta->length : 0),
		.history_slots = min_t(u32, observed_peak, INT_MAX),
		.holder_reserve = min_t(u32, holder_reserve, INT_MAX),
	};
	shared_v4l2_policy_control(&a->history, &policy_config, &policy_input, &result);
	if (trace_v4l2_shared_control_enabled()) {
		now_ns = ktime_get_ns();
		mutex_lock(&a->history.lock);
		interval_ns = a->history.control_last_ns ? now_ns - a->history.control_last_ns : 0;
		a->history.control_last_ns = now_ns;
		mutex_unlock(&a->history.lock);
		rec = (struct v4l2_shared_control_record) {
			.window = result.control_ticks,
			.ktime_ns = now_ns, .interval_ns = interval_ns,
			.fd_id = a->opener_n, .pid = a->owner_pid,
			.d_hist = result.history_slots, .d_hold = result.holder_reserve,
			.r_slot = result.history_target,
			.raw_demand = result.raw_demand, .pi_target = result.demand,
			.slot_full_misses = result.slot_full_misses,
			.history_hits = result.history_hits,
			.c_before = result.resize.capacity_before,
			.c_after = result.resize.capacity_after,
			.used = result.pool_used, .safety = result.safety_slots,
			.error_x1000 = result.actuator.error_x1000,
			.integral_x1000 = result.actuator.integral_x1000,
			.step = result.actuator.step,
			.control_clock = V4L2_SHARED_CONTROL_CLOCK_DQ,
		};
		trace_v4l2_shared_control(&rec);
	}
	if (adapter_trace_verbose)
		pr_info("[shared_v4l2_pid] event=pid_control fd_id=%d pid=%d comm=%s tick=%llu window=%d demand_mode=backlog A=%d S=%d history_slots=%d history_target=%d holder_slots=%d raw_demand=%d pi_target=%d slot_full_misses=%u cap_before=%d cap_after=%d step=%d alloc=%d release=%d error=%d integral=%d output_x1000=%lld\n",
			a->opener_n, a->owner_pid, a->owner_comm,
			result.control_ticks, window, result.history_hits, result.ordered_skips,
			result.history_slots, result.history_target, result.holder_reserve,
			result.raw_demand, result.demand, result.slot_full_misses,
			result.resize.capacity_before, result.resize.capacity_after,
			result.actuator.step, result.resize.allocated, result.resize.released,
			result.actuator.error_x1000, result.actuator.integral_x1000,
			(long long)result.actuator.output_x1000);
}

static void adapter_private_history_apply_static_capacity(
						struct uvc_adapter_fh *a)
{
	int requested = READ_ONCE(adapter_pid_history_static_capacity);
	int limit;
	size_t frame_size;
	struct shared_v4l2_policy_resize_result resize_result;

	if (!a || requested < 0)
		return;

	limit = adapter_pid_history_limit(a);
	frame_size = adapter_frame_bytes_from_meta(NULL, 0);
	shared_v4l2_policy_apply_static(&a->history, requested,
		adapter_semantic_capacity(a), frame_size, &resize_result);
	if (adapter_trace_verbose)
		pr_info("[shared_v4l2_pid] event=static_capacity fd_id=%d pid=%d comm=%s requested=%d applied=%d limit=%d frame_size=%zu\n",
			a->opener_n, a->owner_pid, a->owner_comm,
			requested, resize_result.capacity_after, limit,
			frame_size);
}

static int adapter_private_history_release_mapping_idx(struct uvc_adapter_fh *a,
								int idx)
{
	int slot_idx;
	int remap_ret;
	int released = 0;
	bool mapped = false;

	if (!a || idx < 0 || idx >= ADAPTER_MAX_BUFS)
		return false;

	mutex_lock(&a->history.lock);
	slot_idx = a->history.private_slot[idx];
	if (slot_idx >= 0 && slot_idx < ADAPTER_MAX_BUFS &&
	    a->history.pool.slots[slot_idx].mapped_idx == idx)
		mapped = true;
	mutex_unlock(&a->history.lock);

	if (!mapped)
		return false;

	if (idx < shared_v4l2_mapping_hardware_count(&a->mappings))
		remap_ret = adapter_vma_remap_to_hw(a, idx, idx);
	else
		remap_ret = shared_v4l2_mapping_unbind(&a->mappings, idx);
	/* A failed hardware restore must not retain a private PTE. */
	if (remap_ret)
		remap_ret = shared_v4l2_mapping_unbind(&a->mappings, idx);

	/* Do not free backing while userspace can still map its pages. */
	if (remap_ret)
		return remap_ret;

	mutex_lock(&a->history.lock);
	if (a->history.private_slot[idx] == slot_idx &&
	    a->history.pool.slots[slot_idx].mapped_idx == idx) {
		a->history.private_slot[idx] = -1;
		adapter_private_history_invalidate_slot_locked(a, slot_idx);
		if (a->history.pool.slots[slot_idx].safety_only)
			shared_v4l2_pool_release_locked(&a->history.pool,
						       slot_idx);
		/* The private mapping is gone; finish any pending safe retirement. */
		shared_v4l2_pool_trim_retired_locked(&a->history.pool);
		released = 1;
	}
	mutex_unlock(&a->history.lock);
	return released;
}

static void adapter_private_history_release_mappings(struct uvc_adapter_fh *a)
{
	int i;

	if (!a)
		return;
	for (i = 0; i < ADAPTER_MAX_BUFS; i++)
		adapter_private_history_release_mapping_idx(a, i);
}

static void adapter_synthetic_mappings_unbind(struct uvc_adapter_fh *a)
{
	int i;

	if (!a)
		return;
	for (i = 0; i < ADAPTER_MAX_BUFS; i++)
		if (shared_v4l2_mapping_is_synthetic(&a->mappings, i))
			shared_v4l2_mapping_unbind(&a->mappings, i);
}

static void adapter_fixed_private_publish(struct uvc_adapter_fh *a,
					  const struct v4l2_buffer *meta,
					  const void *src, size_t nbytes)
{
	struct shared_v4l2_copy_client client;

	if (!a || !meta || a->role == OPENER_HW || !a->streaming ||
	    a->closing || !src || !nbytes)
		return;
	adapter_copy_client(a, &client);
	if (shared_v4l2_copy_fixed_publish(&client, meta, src, nbytes) ||
	    shared_v4l2_semantics_error(&a->semantics))
		adapter_native_wake_fd(a);
}

/* Fault propagation must still work when allocating the fan-out snapshot
 * failed. RCU protects each fd; only per-fd spinlocks and wakeups are used.
 */
static void adapter_bounded_copy_failure_all(u32 seq, int error,
					   bool before_admission)
{
	struct uvc_adapter_fh *a;

	rcu_read_lock();
	list_for_each_entry_rcu(a, &afh_list, node) {
		bool required;

		if (READ_ONCE(a->role) == OPENER_HW || !READ_ONCE(a->streaming) ||
		    READ_ONCE(a->closing) ||
		    !shared_v4l2_semantics_bounded(&a->semantics))
			continue;
		if (!before_admission) {
			if (shared_v4l2_semantics_fail_pending(&a->semantics,
					adapter_semantic_capacity(a), seq, error))
				adapter_native_wake_fd(a);
			continue;
		}
		required = shared_v4l2_semantics_can_admit(&a->semantics,
				adapter_semantic_capacity(a), seq);
		if (required) {
			shared_v4l2_semantics_fail(&a->semantics, seq, error);
			adapter_native_wake_fd(a);
		}
	}
	rcu_read_unlock();
}

static void adapter_fixed_private_publish_all(const struct v4l2_buffer *meta,
					      const void *src, size_t nbytes)
{
	if (!READ_ONCE(adapter_fixed_private_copy_enable))
		return;
	if (!meta)
		return;
	if (!src || !nbytes) {
		adapter_bounded_copy_failure_all(meta->sequence, -EIO, true);
		return;
	}
	/* Disabled publication must also skip automatic stack initialization. */
	{
		struct adapter_fh_snapshot snapshot;
		size_t i;
		int ret;

		ret = adapter_fh_snapshot_init(&snapshot);
		if (ret) {
			adapter_bounded_copy_failure_all(meta->sequence, ret, true);
			return;
		}
		for (i = 0; i < snapshot.count; i++) {
			adapter_fixed_private_publish(snapshot.entries[i], meta, src,
						      nbytes);
			kref_put(&snapshot.entries[i]->refcount, adapter_fh_release_ref);
		}
		adapter_fh_snapshot_free(&snapshot);
	}
}

static void adapter_private_history_copy_on_eviction(struct uvc_adapter_fh *a,
						     const struct v4l2_buffer *meta,
						     const void *src,
						     size_t nbytes,
						     bool headroom_pressure)
{
	struct shared_v4l2_copy_eviction_config config;
	struct shared_v4l2_copy_client client;

	if (READ_ONCE(adapter_fixed_private_copy_enable) ||
	    !a || !meta || a->role == OPENER_HW ||
	    !a->streaming)
		return;
	adapter_copy_client(a, &client);
	config = (struct shared_v4l2_copy_eviction_config) {
		.headroom_pressure = headroom_pressure,
	};
	if (shared_v4l2_copy_on_eviction(&client, &config, meta, src,
						nbytes) ||
	    shared_v4l2_semantics_error(&a->semantics))
		adapter_native_wake_fd(a);
}

static void adapter_private_history_pre_eviction(const struct v4l2_buffer *meta,
						 const void *src, size_t nbytes,
						 bool headroom_pressure)
{
	if (!meta)
		return;

	/* The demand oracle must not depend on payload access or allocation. */
	adapter_semantic_note_eviction_all(meta->sequence);
	if (!src || !nbytes) {
		adapter_bounded_copy_failure_all(meta->sequence, -EIO, false);
		return;
	}

	/* Payload-free observation does not need to initialize snapshot storage. */
	{
		struct adapter_fh_snapshot snapshot;
		size_t i;
		int ret;

		ret = adapter_fh_snapshot_init(&snapshot);
		if (ret) {
			adapter_bounded_copy_failure_all(meta->sequence, ret, false);
			return;
		}
		for (i = 0; i < snapshot.count; i++) {
			struct uvc_adapter_fh *afh = snapshot.entries[i];

			if (afh->role != OPENER_HW && READ_ONCE(afh->streaming) &&
			    !READ_ONCE(afh->closing)) {
				adapter_private_history_copy_on_eviction(afh, meta, src,
								    nbytes, headroom_pressure);
			}
			kref_put(&afh->refcount, adapter_fh_release_ref);
		}
		adapter_fh_snapshot_free(&snapshot);
	}

}

/* Counts and serialization owned by the V4L2 adapter boundary. */
static atomic_t adapter_consumer_count = ATOMIC_INIT(0);
static atomic_t adapter_streaming_count = ATOMIC_INIT(0);
static DEFINE_MUTEX(adapter_hw_mutex);
static atomic_t adapter_consumer_stream_count = ATOMIC_INIT(0);
static DEFINE_MUTEX(adapter_hw_init_mutex);

static int adapter_recycle_inline_set(const char *value,
				      const struct kernel_param *param)
{
	bool enabled;
	int ret = kstrtobool(value, &enabled);

	if (ret)
		return ret;
	/* Only Shared producer sessions use this policy. Native/bypass capture
	 * never enters the source-work lease and does not gate this setting.
	 */
	mutex_lock(&adapter_hw_init_mutex);
	if (shared_v4l2_producer_started()) {
		ret = -EBUSY;
	} else {
		WRITE_ONCE(adapter_recycle_inline_enable, enabled);
		ret = 0;
	}
	mutex_unlock(&adapter_hw_init_mutex);
	return ret;
}

static int adapter_hw_startup(struct v4l2_format *hint_fmt)
{
	/* Reset the policy-side producer epoch before STREAMON can complete. */
	return shared_v4l2_producer_startup_locked(hint_fmt);
}

static void adapter_hw_shutdown_if_idle(bool queue_lock_held,
				       const struct uvc_adapter_fh *stopped);

static atomic_t adapter_open_count = ATOMIC_INIT(0);

/* ── Saved originals ───────────────────────────────────────────────────────── */

static struct v4l2_file_operations orig_fops;
static struct v4l2_ioctl_ops       orig_ioctl_ops;
static const struct v4l2_file_operations *orig_fops_ptr;
static const struct v4l2_ioctl_ops       *orig_ioctl_ops_ptr;
static struct v4l2_file_operations shared_adapter_fops;
static struct v4l2_ioctl_ops       shared_adapter_ioctl_ops;
static DEFINE_MUTEX(shared_adapter_attach_lock);

/* ── Helpers ───────────────────────────────────────────────────────────────── */

static const char *role_str(enum uvc_opener_role r)
{
	switch (r) {
	case OPENER_SECOND: return "SECOND";
	case OPENER_OTHER:  return "OTHER ";
	case OPENER_HW:     return "HW    ";
	default:            return "UNSET ";
	}
}

/* Keep index and fan-out membership together under afh_lock. */
static void afh_add_locked(struct uvc_adapter_fh *a)
{
	lockdep_assert_held(&afh_lock);
	hash_add(afh_by_file, &a->file_node, (unsigned long)a->file);
	list_add_rcu(&a->node, &afh_list);
}

static void afh_remove_locked(struct uvc_adapter_fh *a)
{
	lockdep_assert_held(&afh_lock);
	WRITE_ONCE(a->closing, true);
	hash_del(&a->file_node);
	list_del_rcu(&a->node);
}

static struct uvc_adapter_fh *afh_find(struct file *file)
{
	struct uvc_adapter_fh *a;

	lockdep_assert_held(&afh_lock);
	hash_for_each_possible(afh_by_file, a, file_node,
			       (unsigned long)file) {
		if (a->file == file)
			return a;
	}
	return NULL;
}

static struct uvc_adapter_fh *ioctl_afh(struct file *file)
{
	struct uvc_adapter_fh *a;
	unsigned long flags;

	spin_lock_irqsave(&afh_lock, flags);
	a = afh_find(file);
	spin_unlock_irqrestore(&afh_lock, flags);
	return a;
}

static int adapter_hw_startup_if_needed(void)
{
	int ret = 0;

	if (adapter_bypass)
		return 0;

	mutex_lock(&adapter_hw_init_mutex);
	if (!shared_v4l2_producer_started())
		ret = adapter_hw_startup(adapter_fmt_valid ? &adapter_first_fmt : NULL);
	if (!ret && (!shared_v4l2_producer_started() ||
		     shared_v4l2_window_count() <= 0))
		ret = -EIO;
	mutex_unlock(&adapter_hw_init_mutex);
	return ret;
}

/*
 * is_hw_driver() — should this opener’s ioctls passthrough to real vb2?
 *
 * Only the internal handle (OPENER_HW) drives hardware.
 * All external openers (UNSET / SECOND / OTHER) are consumers.
 */
static bool is_hw_driver(const struct uvc_adapter_fh *a)
{
	/* bypass=1: external opener owns hardware directly */
	if (adapter_bypass)
		return true;
	if (!a)
		return true;   /* unknown caller — safe default: passthrough */
	return a->role == OPENER_HW;
}

/* VMA/page-table details live in v4l2-shared-mapping.c. */
static int adapter_vma_remap_to_shadow(struct uvc_adapter_fh *a, int idx,
				       void *shadow, size_t size)
{
	if (!a)
		return -EINVAL;
	return shared_v4l2_mapping_remap_shadow(&a->mappings, idx, shadow, size);
}

static int adapter_vma_remap_to_hw(struct uvc_adapter_fh *a, int idx,
				   int hw_idx)
{
	struct v4l2_buffer meta;
	void *data;

	if (!a || hw_idx < 0 || hw_idx >= shared_v4l2_window_count())
		return -EINVAL;
	data = shared_v4l2_window_data(hw_idx);
	if (!data || !shared_v4l2_window_get_meta(hw_idx, &meta))
		return -ENOENT;
	return shared_v4l2_mapping_remap_hw(&a->mappings, idx,
						    data, hw_idx, meta.length);
}

static void adapter_vma_invalidate_hw_cache(struct uvc_adapter_fh *a)
{
	if (a)
		shared_v4l2_mapping_invalidate_hw(&a->mappings);
}
/* ═══════════════════════════════════════════════════════════════════════════
 *  v4l2_file_operations wrappers
 * ═══════════════════════════════════════════════════════════════════════════ */

static int adapter_open(struct file *file)
{
	struct uvc_adapter_fh *a;
	unsigned long flags;
	bool is_internal;
	int n, ret;

	/* Internal open may run under the driver's queue lock. Allocate first so
	 * ENOMEM cannot require a synchronous, recursively locking release.
	 */
	a = kzalloc(sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;
	ret = orig_fops.open(file);
	if (ret) {
		kfree(a);
		return ret;
	}
	kref_init(&a->refcount);
	a->closing = false;

	/* The producer marks the one filp_open that owns the physical queue. */
	is_internal = shared_v4l2_producer_consume_internal_open(video_devdata(file));
	shared_v4l2_history_init(&a->history);
	if (adapter_private_memcg_account && !is_internal) {
		ret = shared_v4l2_pool_account_current(&a->history.pool);
		if (ret) {
			orig_fops.release(file);
			kfree(a);
			return ret;
		}
	}

	n            = atomic_inc_return(&adapter_open_count);
	a->file      = file;
	a->opener_n  = n;
	a->owner_pid = current->pid;
	get_task_comm(a->owner_comm, current);
	a->streaming = false;
	init_waitqueue_head(&a->native_frame_wq);

	shared_v4l2_semantics_init(&a->semantics);
	shared_v4l2_user_queue_init(&a->user_queue);
	shared_v4l2_mapping_init(&a->mappings, a,
				 adapter_mapping_owner_get,
				 adapter_mapping_owner_put);
	adapter_user_buffers_reset(a);
	adapter_semantic_reset(a);

	if (is_internal) {
		a->role = OPENER_HW;
		pr_info("[uvc_adapter] open (internal hw driver)\n");
	} else {
		a->role = OPENER_UNSET; /* external consumer — role deferred */
		pr_info("[uvc_adapter] open    : pid=%-6d comm=%-16s opener_n=%d (consumer)\n",
			current->pid, current->comm, n);
	}

	spin_lock_irqsave(&afh_lock, flags);
	afh_add_locked(a);
	spin_unlock_irqrestore(&afh_lock, flags);

	return 0;
}

static int adapter_release(struct file *file)
{
	struct uvc_adapter_fh *a;
	unsigned long flags;
	int ret;
	bool shutdown_after_release = false;

	spin_lock_irqsave(&afh_lock, flags);
	a = afh_find(file);
	if (a)
		afh_remove_locked(a);
	spin_unlock_irqrestore(&afh_lock, flags);

	/*
	 * The outside-lock completion path can still hold an RCU read-side
	 * reference to a->native_frame_wq after list removal.  release() runs
	 * in process context, so wait here before any cleanup or final kref_put
	 * can reclaim the file-handle object.
	 */
	if (a)
		synchronize_rcu();

	if (a) {
		pr_info("[uvc_adapter] release : pid=%-6d comm=%-16s role=%s\n",
			current->pid, current->comm, role_str(a->role));

		if (adapter_bypass && a->streaming) {
			a->streaming = false;

		}

		if (a->role == OPENER_HW) {
			/* Internal hw handle — hardware is cleaned up by the
			 * shared-adapter detach/runtime-exit path.
			 * Nothing further to do here.
			 */
		} else {
			/* REQBUFS starts the producer before the first STREAMON.
			 * A probe that closes while still UNSET owns resources too,
			 * and its final close must release the internal producer.
			 */
			shutdown_after_release = true;
			if (a->streaming) {
				a->streaming = false;

				adapter_native_wake_fd(a);
				atomic_dec(&adapter_consumer_count);
				atomic_dec(&adapter_consumer_stream_count);

			}

			adapter_private_history_release_mappings(a);
			adapter_synthetic_mappings_unbind(a);
			adapter_user_buffers_release_all(a);
			shared_v4l2_history_reset(&a->history);
		}
		/* UNSET has no stream counters, but can have buffer mappings. */

		atomic_dec(&adapter_open_count);
		kref_put(&a->refcount, adapter_fh_release_ref);
	}

	ret = orig_fops.release(file);
	if (shutdown_after_release)
		adapter_hw_shutdown_if_idle(false, NULL);
	return ret;
}

static int adapter_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct uvc_adapter_fh *a;
	unsigned long flags;
	size_t frame_size;
	int buf_idx = -1;
	int ret;

	spin_lock_irqsave(&afh_lock, flags);
	a = afh_find(file);
	spin_unlock_irqrestore(&afh_lock, flags);

	pr_info("[uvc_adapter] mmap    : pid=%-6d comm=%-16s role=%s pgoff=0x%lx len=0x%lx\n",
		current->pid, current->comm,
		a ? role_str(a->role) : "UNSET ",
		vma->vm_pgoff, vma->vm_end - vma->vm_start);

	if (!a || is_hw_driver(a) || READ_ONCE(adapter_bypass))
		return orig_fops.mmap(file, vma);
	frame_size = shared_v4l2_mapping_frame_size(&a->mappings);
	if (!a->buf_count || !frame_size ||
	    vma->vm_end - vma->vm_start != PAGE_ALIGN(frame_size))
		return -EINVAL;

	/*
	 * Check first if this is a synthetic slot without vb2 hardware backing.
	 * These have a fake pgoff = (ADAPTER_SHADOW_PGOFF_BASE + idx).
	 */
	if (vma->vm_pgoff >= ADAPTER_SHADOW_PGOFF_BASE) {
		if (vma->vm_pgoff - ADAPTER_SHADOW_PGOFF_BASE >= a->buf_count)
			return -EINVAL;
		buf_idx = (int)(vma->vm_pgoff - ADAPTER_SHADOW_PGOFF_BASE);
		if (buf_idx < 0 || buf_idx >= a->buf_count ||
		    !shared_v4l2_mapping_is_synthetic(&a->mappings, buf_idx)) {
			pr_warn("[uvc_adapter] mmap: invalid shadow pgoff 0x%lx idx=%d\n",
				vma->vm_pgoff, buf_idx);
			return -EINVAL;
		}
		if (shared_v4l2_mapping_is_tracked(&a->mappings, buf_idx))
			return -EBUSY;
		/* Reserve the VMA without allocating an image-sized backing. */
		ret = shared_v4l2_mapping_map_neutral(&a->mappings, vma, buf_idx);
		if (ret) {
			pr_warn("[uvc_adapter] mmap: shadow remap idx=%d failed %d\n",
				buf_idx, ret);
			return ret;
		}
		pr_info("[uvc_adapter] mmap    : buf_idx=%d neutral\n", buf_idx);
		return 0;
	}

	/*
	 * hw-backed slot (index 0..hw_n-1): identify by matching pgoff
	 * against cached vb2 metadata.
	 */
	buf_idx = shared_v4l2_window_find_offset(vma->vm_pgoff);
	if (buf_idx < 0 || buf_idx >= a->buf_count ||
	    buf_idx >= shared_v4l2_mapping_hardware_count(&a->mappings)) {
		pr_warn("[uvc_adapter] mmap: unknown pgoff 0x%lx\n", vma->vm_pgoff);
		return -EINVAL;
	}
	if (shared_v4l2_mapping_is_tracked(&a->mappings, buf_idx))
		return -EBUSY;

	/* Must call orig mmap so vb2 sets up its internal reference counting */
	ret = orig_fops.mmap(file, vma);
	if (ret)
		return ret;

	/* Preserve vb2's callbacks and add fd/VMA lifetime tracking. */
	ret = shared_v4l2_mapping_wrap(&a->mappings, vma, buf_idx, buf_idx);
	if (ret) {
		/* mmap error unwinding does not call the driver's VMA close. */
		if (vma->vm_ops && vma->vm_ops->close)
			vma->vm_ops->close(vma);
		vma->vm_ops = NULL;
		vma->vm_private_data = NULL;
		return ret;
	}

	pr_info("[uvc_adapter] mmap    : buf_idx=%d hardware\n", buf_idx);
	return 0;
}

static __poll_t adapter_poll(struct file *file, poll_table *wait)
{
	struct uvc_adapter_fh *a;
	unsigned long flags;
	__poll_t mask = 0;

	if (adapter_bypass)
		return orig_fops.poll(file, wait);

	spin_lock_irqsave(&afh_lock, flags);
	a = afh_find(file);
	spin_unlock_irqrestore(&afh_lock, flags);

	if (a && !is_hw_driver(a)) {
		u32 head_seq;

		poll_wait(file, &a->native_frame_wq, wait);
		if (shared_v4l2_user_queue_available(&a->user_queue,
						     a->buf_count) &&
		    adapter_semantic_peek(a, &head_seq))
			mask |= EPOLLIN | EPOLLRDNORM;
		if (!a->streaming || atomic_read(&adapter_streaming_count) == 0 ||
		    shared_v4l2_semantics_error(&a->semantics))
			mask |= EPOLLERR;
		return mask;
	}

	return orig_fops.poll(file, wait);
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  v4l2_ioctl_ops wrappers
 * ═══════════════════════════════════════════════════════════════════════════ */

static int adapter_reqbufs(struct file *file, void *fh,
			   struct v4l2_requestbuffers *rb)
{
	struct uvc_adapter_fh *a = ioctl_afh(file);
	enum uvc_opener_role   role = a ? a->role : OPENER_OTHER;
	int ret;

	pr_info("[uvc_adapter] REQBUFS : pid=%-6d comm=%-16s role=%s count=%u\n",
		current->pid, current->comm, role_str(role), rb->count);

	if (!is_hw_driver(a)) {
		/* Configure user indices independently of the shared vb2 slot count. */
		struct v4l2_buffer meta;
		size_t frame_bytes = 0;
		u32 req_n;
		int hw_n;
		int accepted_n;  /* count actually exposed by Shared V4L2 */

		/* Reject unsupported probes before count=0 can release MMAP state. */
		if (rb->memory != V4L2_MEMORY_MMAP)
			return -EINVAL;

		if (rb->count == 0) {
			if (a && (a->streaming ||
				  shared_v4l2_mapping_has_any(&a->mappings)))
				return -EBUSY;
			if (a) {
				ret = shared_v4l2_mapping_configure(&a->mappings, 0, 0, 0);
				if (ret)
					return ret;
				adapter_private_history_release_mappings(a);
				adapter_user_buffers_release_all(a);
				shared_v4l2_history_reset(&a->history);
				adapter_semantic_reset(a);
				shared_v4l2_semantics_set_bounded(&a->semantics, false);
				a->reqbufs_n = 0;
				a->buf_count = 0;
			}
			rb->count = 0;
			rb->capabilities = V4L2_BUF_CAP_SUPPORTS_MMAP;
			return 0;
		}
		if (a && a->buf_count > 0) {
			if (a->streaming ||
			    shared_v4l2_mapping_has_any(&a->mappings))
				return -EBUSY;
		}

		ret = adapter_hw_startup_if_needed();
		if (ret)
			return ret;

		/* Expose every hardware slot and any requested synthetic slots. */
		req_n     = rb->count;
		hw_n = shared_v4l2_window_count();
		accepted_n = max_t(u32, hw_n,
				   min_t(u32, req_n, ADAPTER_MAX_BUFS));
		if (req_n > ADAPTER_MAX_BUFS)
			pr_info("[uvc_adapter] REQBUFS consumer: clamp requested count %u to %d\n",
				req_n, accepted_n);
		if (shared_v4l2_window_get_meta(0, &meta))
			frame_bytes = meta.length;
		if (!frame_bytes && adapter_fmt_valid)
			frame_bytes = adapter_first_fmt.fmt.pix.sizeimage;

		if (a) {
			ret = shared_v4l2_mapping_configure(&a->mappings, accepted_n,
							  hw_n, frame_bytes);
			if (ret)
				return ret;
			adapter_private_history_release_mappings(a);
			adapter_user_buffers_release_all(a);
			shared_v4l2_history_reset(&a->history);
			a->reqbufs_n  = accepted_n;
			a->buf_count  = accepted_n;
			/* Retire the old session before changing ring geometry. */
			adapter_semantic_reset(a);
			shared_v4l2_semantics_set_capacity(&a->semantics,
						   accepted_n);
			adapter_user_buffers_reset(a);
			shared_v4l2_semantics_set_bounded(&a->semantics,
				READ_ONCE(adapter_bounded_history_enable));
			shared_v4l2_cadence_reset(&a->stats);
			pr_info("[uvc_adapter] REQBUFS consumer: req_n=%u accepted_n=%d hw_n=%d frame=%zu\n",
				req_n, accepted_n, hw_n, frame_bytes);
		}

		rb->count = accepted_n;
		rb->capabilities = V4L2_BUF_CAP_SUPPORTS_MMAP;
		pr_info("[uvc_adapter] REQBUFS consumer: answered count=%u\n",
			rb->count);
		return 0;
	}

	/* Internal producer: let vb2 allocate. */
	ret = orig_ioctl_ops.vidioc_reqbufs(file, fh, rb);
	if (ret == 0) {
		shared_v4l2_window_reset(rb->count);
		pr_info("[uvc_adapter] REQBUFS producer: vb2 count=%u\n", rb->count);
	}
	return ret;
}

static int adapter_create_bufs(struct file *file, void *fh,
			       struct v4l2_create_buffers *cb)
{
	struct uvc_adapter_fh *a = ioctl_afh(file);

	if (is_hw_driver(a)) {
		if (!orig_ioctl_ops.vidioc_create_bufs)
			return -ENOTTY;
		return orig_ioctl_ops.vidioc_create_bufs(file, fh, cb);
	}

	/*
	 * Frameworks such as GStreamer issue CREATE_BUFS(count=0) to probe
	 * supported I/O memory types before the real REQBUFS call.  Passing
	 * that probe to UVC can acquire the single hardware queue and allocate
	 * a driver-minimum buffer even though the caller requested zero.  The
	 * internal hardware handle would then fail S_FMT with -EBUSY.
	 *
	 * Shared V4L2 exposes only the MMAP subset.  Answer its zero-count
	 * capability probe without touching the global vb2 queue; actual user
	 * indices continue to be created exclusively by REQBUFS.  Other memory
	 * models and non-zero CREATE_BUFS are outside the declared interface.
	 */
	if (cb->count == 0 && cb->memory == V4L2_MEMORY_MMAP) {
		cb->index = 0;
		cb->capabilities = V4L2_BUF_CAP_SUPPORTS_MMAP;
		pr_info("[uvc_adapter] CREATE_BUFS consumer: MMAP probe accepted without hardware allocation\n");
		return 0;
	}

	return -EOPNOTSUPP;
}

static int adapter_expbuf(struct file *file, void *fh,
			  struct v4l2_exportbuffer *eb)
{
	struct uvc_adapter_fh *a = ioctl_afh(file);

	/*
	 * Consumer MMAP slots may change backing between shared and private
	 * pages.  They have no stable DMA-BUF export contract.  ENOTTY also
	 * lets callers distinguish an unsupported export from a busy queue.
	 */
	if (!is_hw_driver(a))
		return -ENOTTY;
	if (!orig_ioctl_ops.vidioc_expbuf)
		return -ENOTTY;
	return orig_ioctl_ops.vidioc_expbuf(file, fh, eb);
}

static int adapter_querybuf(struct file *file, void *fh,
			    struct v4l2_buffer *b)
{
	struct uvc_adapter_fh *a = ioctl_afh(file);
	enum uvc_opener_role   role = a ? a->role : OPENER_OTHER;

	pr_info("[uvc_adapter] QUERYBUF: pid=%-6d comm=%-16s role=%s index=%u\n",
		current->pid, current->comm, role_str(role), b->index);

	if (!is_hw_driver(a)) {
		int idx = (int)b->index;
		struct v4l2_buffer meta;
		size_t frame_size = shared_v4l2_mapping_frame_size(&a->mappings);

		if (idx < 0 || idx >= a->buf_count || !frame_size)
			return -EINVAL;

		if (idx < shared_v4l2_mapping_hardware_count(&a->mappings) &&
		    shared_v4l2_window_get_meta(idx, &meta)) {
			/*
			 * hw-backed slot: return cached vb2 meta.
			 * Hardware-window consumers use the vb2 page
			 * directly for frames that are still in the K_hw window.
			 */
			*b = meta;
			b->length = frame_size;
			pr_info("[uvc_adapter] QUERYBUF consumer: idx=%u offset=0x%x len=%u\n",
				b->index, b->m.offset, b->length);
			return 0;
		}

		/* The offset identifies a configured neutral VMA, not allocated pages. */
		if (shared_v4l2_mapping_is_synthetic(&a->mappings, idx)) {
			memset(b, 0, sizeof(*b));
			b->index    = idx;
			b->type     = V4L2_BUF_TYPE_VIDEO_CAPTURE;
			b->memory   = V4L2_MEMORY_MMAP;
			b->length   = frame_size;
			b->m.offset = (ADAPTER_SHADOW_PGOFF_BASE + idx) << PAGE_SHIFT;
			pr_info("[uvc_adapter] QUERYBUF shadow: idx=%u fake_offset=0x%x len=%zu\n",
				b->index, b->m.offset, frame_size);
			return 0;
		}
		return -EINVAL;
	}

	{
		int ret = orig_ioctl_ops.vidioc_querybuf(file, fh, b);

		/* Cache for consumers even before streaming starts */
		if (ret == 0 && is_hw_driver(a) &&
		    (int)b->index < shared_v4l2_window_count())
			shared_v4l2_window_cache_meta(b->index, b);
		return ret;
	}
}

static void adapter_delivery_release_history_mapping(void *owner,
						     int user_idx)
{
	adapter_private_history_release_mapping_idx(owner, user_idx);
}

static int adapter_delivery_release_history_mapping_checked(void *owner,
							 int user_idx)
{
	return adapter_private_history_release_mapping_idx(owner, user_idx);
}

static int adapter_delivery_unbind(void *owner, int user_idx)
{
	struct uvc_adapter_fh *a = owner;

	return shared_v4l2_mapping_unbind(&a->mappings, user_idx);
}

static int adapter_delivery_remap_to_hw(void *owner, int user_idx, int hw_idx)
{
	return adapter_vma_remap_to_hw(owner, user_idx, hw_idx);
}

static int adapter_delivery_remap_to_private(void *owner, int user_idx,
					     void *data, size_t size)
{
	return adapter_vma_remap_to_shadow(owner, user_idx, data, size);
}

static void adapter_delivery_holder_put(void *owner, int hw_idx)
{
	shared_v4l2_producer_holder_put(hw_idx);
}

static void adapter_delivery_holder_note_qbuf(void *owner, int user_idx)
{
	adapter_holder_note_qbuf(owner, user_idx);
}

static void adapter_delivery_evict_to_target(void *owner)
{
	shared_v4l2_producer_evict_to_target();
}

static enum shared_v4l2_holder_control_action
adapter_delivery_holder_control_decide(
				void *owner, bool new_hw_pin,
				struct shared_v4l2_holder_lease_decision *decision)
{
	return adapter_holder_control_decide(owner, new_hw_pin, decision);
}

static void adapter_delivery_history_observe_success(void *owner,
						    u32 history_used, u32 skipped)
{
	struct uvc_adapter_fh *a = owner;

	shared_v4l2_history_observe_success(&a->history, history_used, skipped);
}

static void adapter_delivery_history_control_after_dq(
				void *owner, const struct v4l2_buffer *meta)
{
	adapter_private_history_pid_control_after_dq(owner, meta);
}

static void adapter_delivery_holder_note_dq(
				void *owner, const struct v4l2_buffer *meta)
{
	adapter_holder_note_dq(owner, meta);
}

static bool adapter_delivery_resync_to_hw_window(
				void *owner, u32 after_seq, u32 *oldest_seq,
				u32 *newest_seq, u32 *admitted)
{
	return adapter_semantic_resync_to_hw_window(owner, after_seq,
		oldest_seq, newest_seq, admitted);
}

static struct mutex *adapter_delivery_queue_lock(void *owner)
{
	struct uvc_adapter_fh *a = owner;
	struct video_device *vdev = video_devdata(a->file);
	struct vb2_queue *queue = vdev->queue;

	/* Use this file's device even if it is detached while a DQBUF waits. */
	return queue ? queue->lock : NULL;
}

static void adapter_delivery_wait_prepare(void *owner)
{
	struct mutex *lock = adapter_delivery_queue_lock(owner);

	if (lock) {
		lockdep_assert_held(lock);
		mutex_unlock(lock);
	}
}

static void adapter_delivery_wait_finish(void *owner)
{
	struct mutex *lock = adapter_delivery_queue_lock(owner);

	if (lock)
		mutex_lock(lock);
}

static const struct shared_v4l2_delivery_ops adapter_delivery_ops = {
	.wait_prepare = adapter_delivery_wait_prepare,
	.wait_finish = adapter_delivery_wait_finish,
	.release_history_mapping = adapter_delivery_release_history_mapping,
	.release_history_mapping_checked = adapter_delivery_release_history_mapping_checked,
	.unbind = adapter_delivery_unbind,
	.remap_to_hw = adapter_delivery_remap_to_hw,
	.remap_to_private = adapter_delivery_remap_to_private,
	.holder_put = adapter_delivery_holder_put,
	.holder_note_qbuf = adapter_delivery_holder_note_qbuf,
	.evict_to_target = adapter_delivery_evict_to_target,
	.holder_control_decide = adapter_delivery_holder_control_decide,
	.history_observe_success = adapter_delivery_history_observe_success,
	.history_control_after_dq = adapter_delivery_history_control_after_dq,
	.holder_note_dq = adapter_delivery_holder_note_dq,
	.resync_to_hw_window = adapter_delivery_resync_to_hw_window,
};

static void adapter_delivery_client_init(
				struct uvc_adapter_fh *a,
				struct shared_v4l2_delivery_client *client)
{
	*client = (struct shared_v4l2_delivery_client) {
		.owner = a,
		.file = a->file,
		.waitq = &a->native_frame_wq,
		.streaming = &a->streaming,
		.streaming_count = &adapter_streaming_count,
		.buf_count = a->buf_count,
		.hardware_count = shared_v4l2_mapping_hardware_count(&a->mappings),
		.semantic_capacity = adapter_semantic_capacity(a),
		.shadow_pgoff_base = ADAPTER_SHADOW_PGOFF_BASE,
		.fd_id = a->opener_n,
		.pid = a->owner_pid,
		.comm = a->owner_comm,
		.stats = &a->stats,
		.semantics = &a->semantics,
		.user_queue = &a->user_queue,
		.history = &a->history,
		.ops = &adapter_delivery_ops,
		.fixed_private_copy =
			READ_ONCE(adapter_fixed_private_copy_enable),
		.verbose = READ_ONCE(adapter_trace_verbose),
		.route_trace = READ_ONCE(adapter_route_trace_enable),
	};
	adapter_copy_client(a, &client->copy);
}

static int adapter_native_fifo_qbuf(struct uvc_adapter_fh *a,
				    struct v4l2_buffer *b)
{
	struct shared_v4l2_delivery_client client;

	if (!a)
		return -EINVAL;
	adapter_delivery_client_init(a, &client);
	return shared_v4l2_delivery_qbuf(&client, b);
}

static int adapter_native_fifo_dqbuf(struct uvc_adapter_fh *a,
				     struct v4l2_buffer *b)
{
	struct shared_v4l2_delivery_client client;

	if (!a)
		return -EINVAL;
	adapter_delivery_client_init(a, &client);
	return shared_v4l2_delivery_dqbuf(&client, b);
}

/*
 * External consumers always use the sequence-FIFO delivery path.  The
 * internal producer file and explicit bypass users retain the original
 * driver operations.
 */
static int adapter_qbuf(struct file *file, void *fh, struct v4l2_buffer *b)
{
	struct uvc_adapter_fh *a = ioctl_afh(file);

	if (!a || READ_ONCE(adapter_bypass))
		return orig_ioctl_ops.vidioc_qbuf(file, fh, b);
	if (is_hw_driver(a))
		return orig_ioctl_ops.vidioc_qbuf(file, fh, b);

	return adapter_native_fifo_qbuf(a, b);
}

static int adapter_dqbuf(struct file *file, void *fh, struct v4l2_buffer *b)
{
	struct uvc_adapter_fh *a = ioctl_afh(file);

	if (!a || READ_ONCE(adapter_bypass))
		return orig_ioctl_ops.vidioc_dqbuf(file, fh, b);
	if (is_hw_driver(a))
		return orig_ioctl_ops.vidioc_dqbuf(file, fh, b);

	return adapter_native_fifo_dqbuf(a, b);
}

/*
 * REQBUFS can leave a non-streaming opener with mappings into the live pool.
 * Only the STREAMOFF caller may be excluded: it has already released its
 * delivery obligations and invalidated its hardware cache.  A release caller
 * has already left afh_list, so passes NULL.  Include even unconfigured opens
 * to keep a concurrent opener's REQBUFS/startup transaction intact.
 */
static bool adapter_has_other_external_openers(
					const struct uvc_adapter_fh *stopped)
{
	struct uvc_adapter_fh *a;
	unsigned long flags;
	bool found = false;

	spin_lock_irqsave(&afh_lock, flags);
	list_for_each_entry(a, &afh_list, node) {
		if (a != stopped && READ_ONCE(a->role) != OPENER_HW) {
			found = true;
			break;
		}
	}
	spin_unlock_irqrestore(&afh_lock, flags);
	return found;
}

static void adapter_hw_shutdown_if_idle(bool queue_lock_held,
				       const struct uvc_adapter_fh *stopped)
{
	struct mutex *queue_lock = shared_v4l2_producer_queue_lock();

	if (adapter_bypass || !shared_v4l2_producer_started() ||
	    atomic_read(&adapter_consumer_count) > 0)
		return;

	/* release has no driver lock; ioctl STREAMOFF already owns it. */
	if (queue_lock && !queue_lock_held)
		mutex_lock(queue_lock);
	mutex_lock(&adapter_hw_init_mutex);
	/* Startup and this final list check share hw_init_mutex.  An opener
	 * added after the check cannot obtain a new pool until shutdown ends.
	 * Internal HW release must never enter here recursively through fput.
	 */
	if (shared_v4l2_producer_started() &&
	    atomic_read(&adapter_consumer_count) == 0 &&
	    !adapter_has_other_external_openers(stopped)) {
		shared_v4l2_producer_shutdown_locked();
	}
	mutex_unlock(&adapter_hw_init_mutex);
	if (queue_lock && !queue_lock_held)
		mutex_unlock(queue_lock);
}

static int adapter_s_input(struct file *file, void *fh, unsigned int input)
{
	struct uvc_adapter_fh *a = ioctl_afh(file);
	unsigned int current_input;
	int ret;

	if (!orig_ioctl_ops.vidioc_s_input)
		return -ENOTTY;
	/* The internal source may already hold hw_init_mutex.  Native owners,
	 * bypass users and devices without a query operation retain their
	 * original input-selection behavior, without taking that lock again.
	 */
	if (is_hw_driver(a) || !orig_ioctl_ops.vidioc_g_input)
		return orig_ioctl_ops.vidioc_s_input(file, fh, input);

	/* Native applications commonly select the sole input before streaming.
	 * UVC S_INPUT acquires exclusive hardware privileges even for that
	 * no-op.  A consumer instead accepts the actual current input without
	 * acquiring the internal producer's privileges.  Serialize the query
	 * and any real selection with source startup/shutdown; never invent a
	 * current value or report a different input as successfully selected.
	 */
	mutex_lock(&adapter_hw_init_mutex);
	ret = orig_ioctl_ops.vidioc_g_input(file, fh, &current_input);
	if (!ret && input != current_input)
		ret = orig_ioctl_ops.vidioc_s_input(file, fh, input);
	mutex_unlock(&adapter_hw_init_mutex);
	return ret;
}

static int adapter_g_fmt(struct file *file, void *fh,
			  struct v4l2_format *f)
{
	struct uvc_adapter_fh *a = ioctl_afh(file);
	int ret;

	if (!is_hw_driver(a) && adapter_fmt_valid) {
		*f = adapter_first_fmt;
		pr_info("[uvc_adapter] G_FMT consumer: returned cached fmt %ux%u\n",
			f->fmt.pix.width, f->fmt.pix.height);
		return 0;
	}
	ret = orig_ioctl_ops.vidioc_g_fmt_vid_cap(file, fh, f);
	if (!ret && is_hw_driver(a)) {
		adapter_first_fmt = *f;
		adapter_fmt_valid = true;
	}
	return ret;
}

static int adapter_s_fmt(struct file *file, void *fh,
			  struct v4l2_format *f)
{
	struct uvc_adapter_fh *a = ioctl_afh(file);
	int ret;

	if (!is_hw_driver(a)) {
		/*
		 * Defer internal hardware startup until REQBUFS so the first
		 * consumer's S_FMT can become the physical-session format.
		 * TRY_FMT fills driver-derived fields such as sizeimage without
		 * allocating or starting the external opener's vb2 queue.
		 */
		mutex_lock(&adapter_hw_init_mutex);
		if (!adapter_fmt_valid) {
			ret = orig_ioctl_ops.vidioc_try_fmt_vid_cap(file, fh, f);
			if (ret < 0) {
				mutex_unlock(&adapter_hw_init_mutex);
				return ret;
			}
			adapter_first_fmt = *f;
			adapter_fmt_valid  = true;
			pr_info("[uvc_adapter] S_FMT consumer: cached %ux%u pixfmt=0x%x sizeimage=%u\n",
				f->fmt.pix.width, f->fmt.pix.height,
				f->fmt.pix.pixelformat, f->fmt.pix.sizeimage);
		} else {
			*f = adapter_first_fmt;
			pr_info("[uvc_adapter] S_FMT consumer: returned hw fmt %ux%u\n",
				f->fmt.pix.width, f->fmt.pix.height);
		}
		mutex_unlock(&adapter_hw_init_mutex);
		return 0;
	}

	ret = orig_ioctl_ops.vidioc_s_fmt_vid_cap(file, fh, f);
	if (ret == 0) {
		adapter_first_fmt = *f;
		adapter_fmt_valid = true;
		pr_info("[uvc_adapter] S_FMT producer: cached %ux%u pixfmt=0x%x\n",
			f->fmt.pix.width, f->fmt.pix.height, f->fmt.pix.pixelformat);
	}
	return ret;
}

static int adapter_try_fmt(struct file *file, void *fh,
			    struct v4l2_format *f)
{
	struct uvc_adapter_fh *a = ioctl_afh(file);

	if (!is_hw_driver(a) && adapter_fmt_valid) {
		*f = adapter_first_fmt;
		return 0;
	}
	return orig_ioctl_ops.vidioc_try_fmt_vid_cap(file, fh, f);
}

static int adapter_g_parm(struct file *file, void *fh,
			   struct v4l2_streamparm *p)
{
	struct uvc_adapter_fh *a = ioctl_afh(file);
	int ret;

	if (!is_hw_driver(a) && adapter_parm_valid) {
		*p = adapter_first_parm;
		return 0;
	}
	if (!orig_ioctl_ops.vidioc_g_parm)
		return -ENOTTY;
	ret = orig_ioctl_ops.vidioc_g_parm(file, fh, p);
	if (ret == 0 && is_hw_driver(a)) {
		adapter_first_parm  = *p;
		adapter_parm_valid  = true;
	}
	return ret;
}

static int adapter_s_parm(struct file *file, void *fh,
			   struct v4l2_streamparm *p)
{
	struct uvc_adapter_fh *a = ioctl_afh(file);
	int ret;

	if (!is_hw_driver(a)) {
		/*
		 * Cache the first consumer's requested cadence before deferred
		 * hardware startup.  Later consumers negotiate to the same
		 * single-session cadence.
		 */
		mutex_lock(&adapter_hw_init_mutex);
		if (!adapter_parm_valid) {
			adapter_first_parm = *p;
			adapter_parm_valid = true;
			pr_info("[uvc_adapter] S_PARM consumer: cached %u/%u s\n",
				p->parm.capture.timeperframe.numerator,
				p->parm.capture.timeperframe.denominator);
		} else {
			*p = adapter_first_parm;
			pr_info("[uvc_adapter] S_PARM consumer: returned cached %u/%u s\n",
				p->parm.capture.timeperframe.numerator,
				p->parm.capture.timeperframe.denominator);
		}
		mutex_unlock(&adapter_hw_init_mutex);
		return 0;
	}
	if (!orig_ioctl_ops.vidioc_s_parm)
		return -ENOTTY;
	ret = orig_ioctl_ops.vidioc_s_parm(file, fh, p);
	if (ret == 0) {
		adapter_first_parm = *p;
		adapter_parm_valid = true;
	}
	return ret;
}

static int adapter_streamon(struct file *file, void *fh,
				    enum v4l2_buf_type type)
{
	struct uvc_adapter_fh *a = ioctl_afh(file);
	unsigned long flags;
	int ret;

	if (adapter_bypass) {

		ret = orig_ioctl_ops.vidioc_streamon(file, fh, type);
		if (ret == 0 && a && !a->streaming) {
			a->streaming = true;

		}
		return ret;
	}

	ret = adapter_hw_startup_if_needed();
	if (ret)
		return ret;
	if (a && a->streaming)
		return 0;

	mutex_lock(&adapter_hw_mutex);
	if (a) {
		int count = atomic_inc_return(&adapter_consumer_stream_count);

		adapter_semantic_reset(a);
		shared_v4l2_history_reset(&a->history);
		adapter_private_history_apply_static_capacity(a);
		/* Publish membership only after the new session state is ready.
		 * Otherwise admission can race reset and discard accepted frames.
		 */
		spin_lock_irqsave(&afh_lock, flags);
		a->role = count == 1 ? OPENER_SECOND : OPENER_OTHER;
		WRITE_ONCE(a->streaming, true);
		spin_unlock_irqrestore(&afh_lock, flags);
		atomic_inc(&adapter_consumer_count);
	}
	mutex_unlock(&adapter_hw_mutex);

	return 0;
}

static int adapter_streamoff(struct file *file, void *fh,
			     enum v4l2_buf_type type)
{
	struct uvc_adapter_fh *a = ioctl_afh(file);
	bool shutdown = false;

	if (adapter_bypass) {
		int ret = orig_ioctl_ops.vidioc_streamoff(file, fh, type);

		if (ret == 0 && a && a->streaming) {
			a->streaming = false;

		}
		return ret;
	}

	if (a && a->streaming) {
		a->streaming = false;

		if (atomic_dec_return(&adapter_consumer_count) == 0)
			shutdown = true;
		atomic_dec(&adapter_consumer_stream_count);

		adapter_private_history_release_mappings(a);
		adapter_synthetic_mappings_unbind(a);
		adapter_user_buffers_release_all(a);
		shared_v4l2_history_reset(&a->history);
		adapter_vma_invalidate_hw_cache(a);
	}
	adapter_native_wake_fd(a);
	if (shutdown) {

		adapter_hw_shutdown_if_idle(true, a);

	}
	return 0;
}

static void adapter_producer_admit_all(void *owner, u32 seq)
{
	adapter_semantic_admit_all(seq);
}

static void adapter_producer_wake_consumers(void *owner,
					    bool frame_completion, u32 seq)
{
	adapter_native_wake_all_consumers_common();
}

static void adapter_producer_pre_eviction(void *owner,
					  const struct v4l2_buffer *meta,
					  const void *data, size_t size,
					  bool headroom_pressure)
{
	adapter_private_history_pre_eviction(meta, data, size, headroom_pressure);
}

static void adapter_producer_fixed_publish_all(
					void *owner,
					const struct v4l2_buffer *meta,
					const void *data, size_t size)
{
	adapter_fixed_private_publish_all(meta, data, size);
}

static void shared_adapter_runtime_init(struct video_device *vdev)
{
	struct shared_v4l2_producer_config producer_config = {
		.vdev = vdev,
		.ioctl_ops = &orig_ioctl_ops,
		.stream_mutex = &adapter_hw_mutex,
		.streaming_count = &adapter_streaming_count,
		.consumer_stream_count = &adapter_consumer_stream_count,
		.buffer_count = &adapter_num_bufs,
		.bypass = &adapter_bypass,
		.stamp_enabled = &adapter_stamp_enable,
		.stamp_mode = &adapter_stamp_mode,
		.fixed_private_copy = &adapter_fixed_private_copy_enable,
		.verbose = &adapter_trace_verbose,
		.route_trace = &adapter_route_trace_enable,
		.format = &adapter_first_fmt,
		.format_valid = &adapter_fmt_valid,
		.parm = &adapter_first_parm,
		.parm_valid = &adapter_parm_valid,
	};
	struct shared_v4l2_producer_ops producer_ops = {
		.admit_all = adapter_producer_admit_all,
		.wake_consumers = adapter_producer_wake_consumers,
		.pre_eviction = adapter_producer_pre_eviction,
		.fixed_publish_all = adapter_producer_fixed_publish_all,
	};

	BUILD_BUG_ON(ADAPTER_MAX_BUFS != SHARED_V4L2_MAPPING_MAX_ENTRIES);
	BUILD_BUG_ON(ADAPTER_MAX_BUFS != SHARED_V4L2_WINDOW_MAX_ENTRIES);
	shared_v4l2_invariants_reset();

	/* Safety and allocation counters are available in every configuration. */
	adapter_debugfs_dir = debugfs_create_dir("shared_v4l2", NULL);
	if (!IS_ERR_OR_NULL(adapter_debugfs_dir)) {
		shared_v4l2_invariants_create_debugfs(
			adapter_debugfs_dir);
		debugfs_create_file("consumer_service", 0400, adapter_debugfs_dir,
				    NULL, &adapter_consumer_service_fops);
		debugfs_create_file("resources", 0400, adapter_debugfs_dir, NULL,
				    &adapter_resources_fops);
		debugfs_create_file("capture_buffers", 0400, adapter_debugfs_dir,
				    NULL, &adapter_capture_buffers_fops);
	} else {
		adapter_debugfs_dir = NULL;
	}

	shared_v4l2_window_init();
	adapter_fmt_valid  = false;
	adapter_parm_valid = false;
	shared_v4l2_producer_init(&producer_config, &producer_ops);
}

static void shared_adapter_runtime_exit(void)
{
	struct mutex *queue_lock = shared_v4l2_producer_queue_lock();

	/*
	 * Emit the verdict once before the debugfs view disappears, so a run
	 * whose collector stopped early still leaves the safety result behind.
	 */
	shared_v4l2_invariants_log_summary();

	debugfs_remove_recursive(adapter_debugfs_dir);
	adapter_debugfs_dir = NULL;

	/* Registration/detach runs outside the V4L2 ioctl queue lock. */
	if (queue_lock)
		mutex_lock(queue_lock);
	mutex_lock(&adapter_hw_init_mutex);
	shared_v4l2_producer_exit();
	mutex_unlock(&adapter_hw_init_mutex);
	if (queue_lock)
		mutex_unlock(queue_lock);
	pr_info("[uvc_adapter] exited\n");
}

static bool shared_adapter_device_eligible(struct video_device *vdev)
{
	const struct v4l2_ioctl_ops *ops;
	const struct v4l2_file_operations *fops;

	if (!adapter_attach_enable || !vdev)
		return false;
	if (vdev->vfl_type != VFL_TYPE_VIDEO)
		return false;
	if (vdev->vfl_dir != VFL_DIR_RX)
		return false;
	if (vdev->device_caps &&
	    !(vdev->device_caps & V4L2_CAP_VIDEO_CAPTURE))
		return false;

	fops = vdev->fops;
	ops = vdev->ioctl_ops;
	if (!fops || !ops)
		return false;

	if (!fops->open || !fops->release || !fops->mmap || !fops->poll)
		return false;
	if (!ops->vidioc_g_fmt_vid_cap ||
	    !ops->vidioc_s_fmt_vid_cap ||
	    !ops->vidioc_try_fmt_vid_cap ||
	    !ops->vidioc_reqbufs ||
	    !ops->vidioc_querybuf ||
	    !ops->vidioc_qbuf ||
	    !ops->vidioc_dqbuf ||
	    !ops->vidioc_streamon ||
	    !ops->vidioc_streamoff)
		return false;

	return true;
}

int v4l2_shared_adapter_try_attach(struct video_device *vdev)
{
	if (!shared_adapter_device_eligible(vdev))
		return 0;

	mutex_lock(&shared_adapter_attach_lock);
	if (shared_adapter_vdev && shared_adapter_vdev != vdev) {
		mutex_unlock(&shared_adapter_attach_lock);
		return 0;
	}
	if (shared_adapter_vdev == vdev) {
		mutex_unlock(&shared_adapter_attach_lock);
		return 0;
	}

	orig_fops_ptr = vdev->fops;
	orig_ioctl_ops_ptr = vdev->ioctl_ops;
	orig_fops = *orig_fops_ptr;
	orig_ioctl_ops = *orig_ioctl_ops_ptr;

	shared_adapter_fops = *orig_fops_ptr;
	shared_adapter_fops.open = adapter_open;
	shared_adapter_fops.release = adapter_release;
	shared_adapter_fops.mmap = adapter_mmap;
	shared_adapter_fops.poll = adapter_poll;

	shared_adapter_ioctl_ops = *orig_ioctl_ops_ptr;
	if (orig_ioctl_ops.vidioc_s_input)
		shared_adapter_ioctl_ops.vidioc_s_input = adapter_s_input;
	shared_adapter_ioctl_ops.vidioc_g_fmt_vid_cap = adapter_g_fmt;
	shared_adapter_ioctl_ops.vidioc_s_fmt_vid_cap = adapter_s_fmt;
	shared_adapter_ioctl_ops.vidioc_try_fmt_vid_cap = adapter_try_fmt;
	shared_adapter_ioctl_ops.vidioc_g_parm = adapter_g_parm;
	shared_adapter_ioctl_ops.vidioc_s_parm = adapter_s_parm;
	shared_adapter_ioctl_ops.vidioc_reqbufs = adapter_reqbufs;
	if (orig_ioctl_ops.vidioc_create_bufs)
		shared_adapter_ioctl_ops.vidioc_create_bufs = adapter_create_bufs;
	if (orig_ioctl_ops.vidioc_expbuf)
		shared_adapter_ioctl_ops.vidioc_expbuf = adapter_expbuf;
	shared_adapter_ioctl_ops.vidioc_querybuf = adapter_querybuf;
	shared_adapter_ioctl_ops.vidioc_qbuf = adapter_qbuf;
	shared_adapter_ioctl_ops.vidioc_dqbuf = adapter_dqbuf;
	shared_adapter_ioctl_ops.vidioc_streamon = adapter_streamon;
	shared_adapter_ioctl_ops.vidioc_streamoff = adapter_streamoff;

	shared_adapter_runtime_init(vdev);
	v4l2_shared_adapter_register_vb2_cancel_hook(
		shared_v4l2_producer_vb2_cancel);
	/*
	 * Prestamp first: the stamp must already be in place by the time the
	 * done hook tries to read t0 back out of the frame.
	 */
	v4l2_shared_adapter_register_vb2_prestamp_hook(
		shared_v4l2_producer_vb2_prestamp);
	v4l2_shared_adapter_register_vb2_done_hook(
		shared_v4l2_producer_vb2_done);
	vdev->fops = &shared_adapter_fops;
	vdev->ioctl_ops = &shared_adapter_ioctl_ops;
	shared_adapter_vdev = vdev;
	WRITE_ONCE(adapter_attached_video_nr, vdev->num);
	WRITE_ONCE(adapter_source_queue_bound, !!vdev->queue);
	mutex_unlock(&shared_adapter_attach_lock);

	pr_info("[uvc_adapter] attached via V4L2 core to %s\n",
		video_device_node_name(vdev));
	return 0;
}

void v4l2_shared_adapter_bind_capture_queue(struct video_device *vdev,
					  struct vb2_queue *queue)
{
	mutex_lock(&shared_adapter_attach_lock);
	if (vdev == shared_adapter_vdev &&
	    !shared_v4l2_producer_bind_capture_queue(vdev, queue))
		WRITE_ONCE(adapter_source_queue_bound, true);
	mutex_unlock(&shared_adapter_attach_lock);
}
EXPORT_SYMBOL_GPL(v4l2_shared_adapter_bind_capture_queue);

bool v4l2_shared_adapter_source_work_begin(struct video_device *vdev,
					 struct vb2_queue *queue,
					 const struct v4l2_shared_source_ops *ops,
					 void *private)
{
	if (!READ_ONCE(adapter_recycle_inline_enable) || in_interrupt() ||
	    irqs_disabled() || !vdev || vdev != READ_ONCE(shared_adapter_vdev))
		return false;
	/* Detach and STREAMOFF may hold this mutex while waiting for UVC work.
	 * Never wait for it here.  A successful lease pins producer state until
	 * end, so shutdown cannot free the internal file or reset its window.
	 */
	if (!mutex_trylock(&adapter_hw_init_mutex))
		return false;
	if (!READ_ONCE(adapter_recycle_inline_enable) ||
	    vdev != READ_ONCE(shared_adapter_vdev) || READ_ONCE(adapter_bypass) ||
	    !shared_v4l2_producer_source_work_begin(vdev, queue, ops, private)) {
		mutex_unlock(&adapter_hw_init_mutex);
		return false;
	}
	return true;
}
EXPORT_SYMBOL_GPL(v4l2_shared_adapter_source_work_begin);

void v4l2_shared_adapter_source_work_end(struct video_device *vdev,
				       struct vb2_queue *queue)
{
	if (shared_v4l2_producer_source_work_end(vdev, queue))
		mutex_unlock(&adapter_hw_init_mutex);
}
EXPORT_SYMBOL_GPL(v4l2_shared_adapter_source_work_end);

void v4l2_shared_adapter_detach(struct video_device *vdev)
{
	mutex_lock(&shared_adapter_attach_lock);
	if (vdev != shared_adapter_vdev) {
		mutex_unlock(&shared_adapter_attach_lock);
		return;
	}

	WRITE_ONCE(adapter_attached_video_nr, -1);
	WRITE_ONCE(adapter_source_queue_bound, false);
	v4l2_shared_adapter_unregister_vb2_done_hook(
		shared_v4l2_producer_vb2_done);
	v4l2_shared_adapter_unregister_vb2_prestamp_hook(
		shared_v4l2_producer_vb2_prestamp);
	v4l2_shared_adapter_unregister_vb2_cancel_hook(
		shared_v4l2_producer_vb2_cancel);
	shared_adapter_runtime_exit();
	if (orig_fops_ptr)
		vdev->fops = orig_fops_ptr;
	if (orig_ioctl_ops_ptr)
		vdev->ioctl_ops = orig_ioctl_ops_ptr;
	shared_adapter_vdev = NULL;
	orig_fops_ptr = NULL;
	orig_ioctl_ops_ptr = NULL;
	mutex_unlock(&shared_adapter_attach_lock);
}
