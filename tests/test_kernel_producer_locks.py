#!/usr/bin/env python3
"""Execute production producer/lifecycle C with a serial driver-lock shim.

The shim rejects recursive locks and driver calls without the required lock,
and models retry/cancel interleavings. It is not a kernel concurrency or device
test; those remain necessary when loading the built modules.
"""

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

CORE = Path(__file__).resolve().parents[1] / "kernel/sharedv4l2/core"


def function(source, name):
    match = re.search(rf"^(?:static )?[A-Za-z_][^;\n]*\b{re.escape(name)}\([^;]*?\)\n\{{.*?^\}}",
                      source, re.MULTILINE | re.DOTALL)
    if not match:
        raise AssertionError(f"Production function not found: {name}")
    return match.group()


HARNESS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <linux/videodev2.h>
typedef uint32_t u32;
typedef uint64_t u64;
typedef int spinlock_t;
typedef int wait_queue_head_t;
typedef struct { int value; } atomic_t;
typedef long long atomic64_t;
#define ATOMIC64_INIT(value) (value)
#define atomic64_inc(value) (++*(value))
#define atomic64_add(number, value) (*(value) += (number))
#define noinline __attribute__((noinline))
struct mutex { bool held; unsigned acquired; int owner; };
static int actor = 1;
struct work_struct { void (*fn)(struct work_struct *); };
struct delayed_work { struct work_struct work; bool pending; unsigned long delay; };
struct vb2_queue { unsigned type; struct mutex *lock; };
struct vb2_buffer { struct vb2_queue *vb2_queue; };
struct video_device { struct vb2_queue *queue; unsigned num; struct { unsigned devt; } dev; };
struct inode { unsigned i_mode, i_rdev; };
struct file { void *private_data; int f_flags; struct inode inode; struct video_device *vdev; };
enum uvc_opener_role { OPENER_UNSET, OPENER_SECOND, OPENER_OTHER, OPENER_HW };
struct uvc_adapter_fh {
    struct uvc_adapter_fh *next;
    struct file *file;
    enum uvc_opener_role role;
    bool streaming;
    int buf_count, reqbufs_n, mappings, history, semantics, stats;
};
struct shared_v4l2_delivery_ops {
    void (*wait_prepare)(void *);
    void (*wait_finish)(void *);
};
struct shared_v4l2_delivery_client {
    void *owner;
    struct file *file;
    wait_queue_head_t *waitq;
    bool *streaming;
    atomic_t *streaming_count;
    void *user_queue;
    void *semantics;
    int buf_count;
    const struct shared_v4l2_delivery_ops *ops;
};
struct v4l2_ioctl_ops {
    int (*vidioc_g_fmt_vid_cap)(struct file *, void *, struct v4l2_format *);
    int (*vidioc_s_fmt_vid_cap)(struct file *, void *, struct v4l2_format *);
    int (*vidioc_s_parm)(struct file *, void *, struct v4l2_streamparm *);
    int (*vidioc_reqbufs)(struct file *, void *, struct v4l2_requestbuffers *);
    int (*vidioc_querybuf)(struct file *, void *, struct v4l2_buffer *);
    int (*vidioc_qbuf)(struct file *, void *, struct v4l2_buffer *);
    int (*vidioc_dqbuf)(struct file *, void *, struct v4l2_buffer *);
    int (*vidioc_streamon)(struct file *, void *, enum v4l2_buf_type);
    int (*vidioc_streamoff)(struct file *, void *, enum v4l2_buf_type);
};
struct shared_v4l2_window_frame { struct v4l2_buffer meta; void *data; int index; bool headroom_pressure; };
/* PRODUCTION_TYPES */
/* RETRY_CONSTANTS */
static struct shared_v4l2_producer_state producer;
static struct mutex driver_lock, adapter_hw_init_mutex, stream_mutex;
static atomic_t adapter_consumer_count, streaming_count, consumer_stream_count;
static bool adapter_bypass, adapter_fmt_valid, adapter_parm_valid;
static int shared_v4l2_semantics_error(void *s) { return 0; }
#define shared_v4l2_semantics_set_bounded(...) ((void)0)
static struct v4l2_format adapter_first_fmt;
static struct v4l2_format driver_format;
static struct v4l2_streamparm adapter_first_parm;
static void *adapter_debugfs_dir;
static struct vb2_queue capture_queue;
static struct video_device video;
static struct file capture_file;
static struct uvc_adapter_fh consumer;
static struct { struct uvc_adapter_fh *first; } afh_list;
static spinlock_t afh_lock;
#define list_for_each_entry(a, head, node) \
    for ((a) = (head)->first; (a); (a) = (a)->next)
static struct v4l2_ioctl_ops orig_ioctl_ops;
static atomic_t adapter_consumer_stream_count;
static struct mutex adapter_hw_mutex;
static bool flag, pending_slot;
static int buffers = 2, window_count, available, qcalls, dcalls, stops, file_puts, cancels;
static bool fail_streamon;
static int fail_stage, startup_result, format_calls, get_format_calls, mapping_configs;
static char opened_path[64];
static struct task_struct { int pid; const char *comm; } task={1,"test"};
#define current (&task)
static bool interrupt_context, interrupts_disabled;
static bool in_interrupt(void) { return interrupt_context; }
static bool irqs_disabled(void) { return interrupts_disabled; }
static bool wait_ready, wait_streaming;
static int wait_result, wait_calls;
static struct video_device *video_devdata(struct file *file) { return file->vdev; }
#define file_inode(file) (&(file)->inode)

#define READ_ONCE(v) (v)
#define WRITE_ONCE(v,x) ((v) = (x))
#define U32_MAX UINT32_MAX
#define PRODUCER_DEFAULT_FPS 30
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define PTR_ERR(p) ((long)(intptr_t)(p))
#define ERR_PTR(error) ((struct file *)(intptr_t)(error))
#define spin_lock_init(p) (*(p) = 0)
#define spin_lock_irqsave(p,f) do { (f)=0; assert(!*(p)); *(p)=1; } while (0)
#define spin_unlock_irqrestore(p,f) do { (void)(f); assert(*(p)); *(p)=0; } while (0)
#define mutex_init(p) ((p)->held = false)
#define lockdep_assert_held(p) assert((p)->held && (p)->owner == actor)
#define init_waitqueue_head(p) (*(p) = 0)
#define wake_up_all(p) ((void)(p))
#define INIT_DELAYED_WORK(p,callback) do { (p)->work.fn=(callback); (p)->pending=false; } while (0)
static void mutex_lock(struct mutex *m)
{
    assert(!m->held);
    if (m == &adapter_hw_init_mutex && video.queue) assert(driver_lock.held && driver_lock.owner == actor);
    m->held = true; m->owner = actor; m->acquired++;
}
static bool mutex_trylock(struct mutex *m)
{ if (m->held) return false; mutex_lock(m); return true; }
static void mutex_unlock(struct mutex *m)
{ assert(m->held && m->owner == actor); m->held = false; }
static void atomic_set(atomic_t *a, int n) { a->value = n; }
static int atomic_read(const atomic_t *a) { return a->value; }
static void atomic_inc(atomic_t *a) { a->value++; }
static int atomic_inc_return(atomic_t *a) { return ++a->value; }
static void pr_info(const char *fmt, ...) { (void)fmt; }
#define pr_err pr_info
#define pr_warn pr_info
static bool producer_config_valid(void) { return producer.initialized; }
static bool schedule_delayed_work(struct delayed_work *work, unsigned long delay)
{
    assert(producer.done_lock && producer.started);
    if (work->pending) return false;
    work->pending = true; work->delay = delay; return true;
}
static void producer_queue_work(struct delayed_work *, unsigned long);
static void cancel_delayed_work_sync(struct delayed_work *work)
{
    assert(!producer.started && !producer.done_lock);
    work->pending = false;
    /* Model a last enqueue attempt and a pending callback during cancellation. */
    producer_queue_work(work, 0);
    assert(!work->pending);
    int before = qcalls + dcalls;
    int caller = actor; actor = 2; work->work.fn(&work->work); actor = caller;
    assert(qcalls + dcalls == before && !work->pending);
    cancels++;
}
static void driver_owned(void)
{
    if (video.queue) assert(driver_lock.held && driver_lock.owner == actor);
    assert(capture_file.private_data == &capture_file);
}
static int set_fmt(struct file *f, void *p, struct v4l2_format *fmt)
{
    driver_owned(); format_calls++; fmt->fmt.pix.sizeimage = 4096;
    if (fail_stage==3) return -EBUSY;
    driver_format=*fmt; return 0;
}
static int get_fmt(struct file *f, void *p, struct v4l2_format *fmt)
{
    driver_owned(); get_format_calls++; assert(fmt->type==V4L2_BUF_TYPE_VIDEO_CAPTURE);
    if (fail_stage==11) return -EIO;
    *fmt=driver_format; return 0;
}
static int set_parm(struct file *f, void *p, struct v4l2_streamparm *parm)
{ driver_owned(); return 0; }
static int reqbufs(struct file *f, void *p, struct v4l2_requestbuffers *rb)
{
    driver_owned();
    if (!rb->count) assert(!producer.recycle_work.pending && !producer.requeue_work.pending);
    if (rb->count && fail_stage==4) return -ENOMEM;
    if (rb->count && fail_stage==5) rb->count=0;
    return 0;
}
static int querybuf(struct file *f, void *p, struct v4l2_buffer *b)
{ driver_owned(); b->length = 4096; return fail_stage==6 ? -EINVAL : 0; }
static int qbuf(struct file *f, void *p, struct v4l2_buffer *b)
{
    driver_owned();
    assert(producer.io_mutex.held || adapter_hw_init_mutex.held);
    qcalls++; return fail_stage==7 ? -EPIPE : 0;
}
static int dqbuf(struct file *f, void *p, struct v4l2_buffer *b)
{
    driver_owned(); assert(producer.io_mutex.held); dcalls++;
    if (!available) return -EAGAIN;
    available--; b->index=0; b->sequence=1; return 0;
}
static int inline_dqbuf(void *private, struct v4l2_buffer *b)
{ assert(private == &capture_file); return dqbuf(&capture_file, private, b); }
static int inline_qbuf(void *private, struct v4l2_buffer *b)
{ assert(private == &capture_file); return qbuf(&capture_file, private, b); }
static int streamon(struct file *f, void *p, enum v4l2_buf_type t)
{ driver_owned(); available=1; return fail_streamon ? -EIO : 0; }
static int streamoff(struct file *f, void *p, enum v4l2_buf_type t)
{ driver_owned(); assert(!producer.started && cancels >= 2); stops++; return 0; }
static struct file *filp_open(const char *path, int flags, int mode)
{
    driver_owned(); snprintf(opened_path,sizeof(opened_path),"%s",path);
    if (fail_stage==1) return ERR_PTR(-ENOENT);
    return &capture_file;
}
/* fput schedules release; it does not recursively invoke the driver under its lock. */
static void fput(struct file *f) { assert(f == &capture_file); file_puts++; }
static void shared_v4l2_window_reset(int n) { window_count=n; pending_slot=false; }
static int shared_v4l2_window_count(void) { return window_count; }
static void shared_v4l2_window_cache_meta(int i, struct v4l2_buffer *b) {}
static void shared_v4l2_window_mark_queued(int i) {}
static void shared_v4l2_window_mark_resident(int i, struct v4l2_buffer *b)
{ assert(!driver_lock.held || driver_lock.owner != actor); pending_slot=true; }
static bool shared_v4l2_window_snapshot(int i, struct shared_v4l2_window_frame *f)
{ return false; }
static int shared_v4l2_window_claim_next_requeue(int first, struct v4l2_buffer *meta)
{
    if (video.queue) assert(driver_lock.held && driver_lock.owner == actor);
    if (first || !pending_slot) return -1;
    pending_slot=false; meta->index=0; return 0;
}
static void shared_v4l2_window_finish_requeue(int i, bool success)
{ if (video.queue) assert(driver_lock.held && driver_lock.owner == actor); if (!success) pending_slot=true; }
static bool shared_v4l2_window_begin_oldest_eviction(struct shared_v4l2_window_frame *f)
{ assert(!driver_lock.held || driver_lock.owner != actor); return false; }
static int shared_v4l2_window_finish_eviction(int i) { return 0; }
#define adapter_rec_producer(...) ((void)0)
#define ktime_get_ns() (0ULL)
static void admit(void *owner, u32 seq) {}
static void wake(void *owner, bool done, u32 seq) {}
static void fixed_publish(void *owner, const struct v4l2_buffer *b, const void *data, size_t n)
{ assert(!driver_lock.held || driver_lock.owner != actor); }
static void pre_eviction(void *owner, const struct v4l2_buffer *b, const void *data, size_t n, bool headroom_pressure)
{ fixed_publish(owner, b, data, n); }
static void shared_v4l2_invariants_log_summary(void) {}
static void debugfs_remove_recursive(void *dir) {}
static struct uvc_adapter_fh *ioctl_afh(struct file *file) { return &consumer; }
static const char *role_str(enum uvc_opener_role role) { return "test"; }
#define ADAPTER_MAX_BUFS 64
#define max_t(type, a, b) ((type)(a) > (type)(b) ? (type)(a) : (type)(b))
#define min_t(type, a, b) ((type)(a) < (type)(b) ? (type)(a) : (type)(b))
#define max(a, b) ((a) > (b) ? (a) : (b))
static bool shared_v4l2_mapping_has_any(void *set) { return false; }
static int shared_v4l2_mapping_configure(void *set, int count, int hardware, size_t size)
{ assert(!count || producer.started); mapping_configs++; return 0; }
static bool shared_v4l2_window_get_meta(int idx, struct v4l2_buffer *meta)
{ if (!window_count) return false; meta->length=4096; return true; }
#define adapter_private_history_release_mappings(...) ((void)0)
#define adapter_user_buffers_release_all(...) ((void)0)
#define shared_v4l2_history_reset(...) ((void)0)
static void adapter_semantic_reset(struct uvc_adapter_fh *a)
{ assert(!a->streaming); }
#define shared_v4l2_semantics_set_capacity(...) ((void)0)
#define adapter_user_buffers_reset(...) ((void)0)
#define shared_v4l2_cadence_reset(...) ((void)0)
#define adapter_private_history_apply_static_capacity(...) ((void)0)
static bool shared_v4l2_user_queue_available(void *queue, int count) { return wait_ready; }
static bool delivery_semantic_peek(struct shared_v4l2_delivery_client *client, u32 *seq)
{ if (wait_ready) *seq=42; return wait_ready; }
static void progress_while_waiting(void)
{
    /* The producer/STREAMOFF must be able to acquire the driver lock now. */
    if (video.queue) { mutex_lock(&driver_lock); mutex_unlock(&driver_lock); }
    wait_calls++;
    if (wait_result == -EIO) wait_streaming=false;
    else if (!wait_result) wait_ready=true;
}
#define wait_event_interruptible(queue, condition) \
    ({ (void)(queue); progress_while_waiting(); (condition) ? 0 : wait_result; })
/* PRODUCTION_FUNCTIONS */

static void setup(bool exposed)
{
    static const struct v4l2_ioctl_ops ioctl = {
        .vidioc_g_fmt_vid_cap=get_fmt, .vidioc_s_fmt_vid_cap=set_fmt, .vidioc_s_parm=set_parm,
        .vidioc_reqbufs=reqbufs, .vidioc_querybuf=querybuf,
        .vidioc_qbuf=qbuf, .vidioc_dqbuf=dqbuf,
        .vidioc_streamon=streamon, .vidioc_streamoff=streamoff,
    };
    memset(&driver_lock,0,sizeof(driver_lock));
    memset(&adapter_hw_init_mutex,0,sizeof(adapter_hw_init_mutex));
    memset(&stream_mutex,0,sizeof(stream_mutex));
    memset(&adapter_hw_mutex,0,sizeof(adapter_hw_mutex));
    capture_queue=(struct vb2_queue){V4L2_BUF_TYPE_VIDEO_CAPTURE,&driver_lock};
    video.queue=exposed ? &capture_queue : NULL;
    video.num=20; video.dev.devt=0x5114;
    memset(&capture_file,0,sizeof(capture_file));
    capture_file.private_data=&capture_file;
    capture_file.inode=(struct inode){S_IFCHR,video.dev.devt}; capture_file.vdev=&video;
    memset(&consumer,0,sizeof(consumer)); consumer.file=&capture_file;
    afh_list.first=NULL; spin_lock_init(&afh_lock);
    orig_ioctl_ops=ioctl;
    flag=adapter_bypass=adapter_fmt_valid=adapter_parm_valid=fail_streamon=false;
    interrupt_context=interrupts_disabled=false;
    pending_slot=false;
    qcalls=dcalls=stops=file_puts=cancels=available=0;
    fail_stage=startup_result=format_calls=get_format_calls=mapping_configs=0; opened_path[0]='\0';
    memset(&driver_format,0,sizeof(driver_format));
    driver_format.type=V4L2_BUF_TYPE_VIDEO_CAPTURE;
    driver_format.fmt.pix.width=640; driver_format.fmt.pix.height=480;
    driver_format.fmt.pix.pixelformat=V4L2_PIX_FMT_MJPEG;
    driver_format.fmt.pix.sizeimage=307200;
    window_count=0;
    atomic_set(&adapter_consumer_count,0);
    atomic_set(&adapter_consumer_stream_count,0);
    atomic_set(&streaming_count,0);
    atomic_set(&consumer_stream_count,0);
    struct shared_v4l2_producer_config config = {
        .vdev=&video, .ioctl_ops=&ioctl, .stream_mutex=&stream_mutex,
        .streaming_count=&streaming_count, .consumer_stream_count=&consumer_stream_count,
        .buffer_count=&buffers, .bypass=&adapter_bypass, .stamp_enabled=&flag,
        .fixed_private_copy=&flag, .verbose=&flag, .route_trace=&flag,
        .format=&adapter_first_fmt, .format_valid=&adapter_fmt_valid,
        .parm=&adapter_first_parm, .parm_valid=&adapter_parm_valid,
    };
    struct shared_v4l2_producer_ops ops = {
        .admit_all=admit, .wake_consumers=wake, .pre_eviction=pre_eviction,
        .fixed_publish_all=fixed_publish,
    };
    shared_v4l2_producer_init(&config,&ops);
}
static void start_session(void)
{
    if (video.queue) mutex_lock(&driver_lock);
    /* Same context as consumer REQBUFS/STREAMON: core holds the driver lock. */
    startup_result=adapter_hw_startup_if_needed();
    if (video.queue) mutex_unlock(&driver_lock);
}
static void run_work(struct delayed_work *work)
{ assert(work->pending); work->pending=false;
  int caller = actor; actor = 2; work->work.fn(&work->work); actor = caller; }
static void inline_scope(void)
{
    static const struct v4l2_shared_source_ops ops = {
        .try_dqbuf=inline_dqbuf, .try_qbuf=inline_qbuf,
    };
    setup(false); start_session();
    assert(!startup_result);
    assert(shared_v4l2_producer_bind_capture_queue(&video, &capture_queue) == 0);
    producer.recycle_work.pending=false;
    interrupt_context=true;
    assert(!shared_v4l2_producer_source_work_begin(&video, &capture_queue, &ops, &capture_file));
    interrupt_context=false;
    interrupts_disabled=true;
    assert(!shared_v4l2_producer_source_work_begin(&video, &capture_queue, &ops, &capture_file));
    interrupts_disabled=false;
    flag=true; /* Fixed-copy remains on the regular work path. */
    assert(!shared_v4l2_producer_source_work_begin(&video, &capture_queue, &ops, &capture_file));
    flag=false;
    mutex_lock(&producer.recycle_mutex);
    assert(!shared_v4l2_producer_source_work_begin(&video, &capture_queue, &ops, &capture_file));
    mutex_unlock(&producer.recycle_mutex);
    assert(shared_v4l2_producer_source_work_begin(&video, &capture_queue, &ops, &capture_file));
    producer_request_recycle();
    assert(producer.inline_pending && !producer.recycle_work.pending);
    int before_q=qcalls, before_d=dcalls;
    assert(shared_v4l2_producer_source_work_end(&video, &capture_queue));
    assert(qcalls == before_q + 1 && dcalls == before_d + 2);
    assert(!available && !producer.inline_owner && !producer.inline_deferring);
    assert(!producer.recycle_mutex.held && !producer.recycle_work.pending);
    assert(!shared_v4l2_producer_source_work_end(&video, &capture_queue));
}
static void inline_budget(void)
{
    static const struct v4l2_shared_source_ops ops = {
        .try_dqbuf=inline_dqbuf, .try_qbuf=inline_qbuf,
    };
    setup(false); start_session();
    assert(!startup_result);
    assert(shared_v4l2_producer_bind_capture_queue(&video, &capture_queue) == 0);
    producer.recycle_work.pending=false;
    available=window_count + 1;
    int before_q=qcalls, before_d=dcalls;
    assert(shared_v4l2_producer_source_work_begin(&video, &capture_queue, &ops, &capture_file));
    producer_request_recycle();
    assert(shared_v4l2_producer_source_work_end(&video, &capture_queue));
    assert(qcalls == before_q + window_count && dcalls == before_d + window_count);
    assert(available == 1 && producer.recycle_work.pending && producer.recycle_work.delay == 1);
    assert(!producer.recycle_mutex.held);
    run_work(&producer.recycle_work);
    assert(!available && !producer.recycle_work.pending && !producer.recycle_mutex.held);
}
static void queues(void)
{
    setup(true);
    struct vb2_queue other={V4L2_BUF_TYPE_VIDEO_CAPTURE,&driver_lock};
    struct vb2_queue output={V4L2_BUF_TYPE_VIDEO_OUTPUT,&driver_lock};
    struct vb2_queue meta={V4L2_BUF_TYPE_META_CAPTURE,&driver_lock};
    struct vb2_buffer a={&capture_queue}, b={&other}, c={&output}, d={&meta};
    assert(producer_matches_capture_queue(&a));
    assert(!producer_matches_capture_queue(&b));
    assert(!producer_matches_capture_queue(&c));
    assert(!producer_matches_capture_queue(&d));
    assert(!producer_matches_capture_queue(NULL));
    video.queue=NULL;
    assert(!producer_matches_capture_queue(&a) && !producer_matches_capture_queue(&b));
    struct video_device wrong={0};
    assert(shared_v4l2_producer_bind_capture_queue(&wrong,&other)==-EINVAL);
    assert(shared_v4l2_producer_bind_capture_queue(&video,&output)==-EINVAL);
    assert(shared_v4l2_producer_bind_capture_queue(&video,&capture_queue)==0);
    assert(producer_matches_capture_queue(&a) && !producer_matches_capture_queue(&b));
    assert(shared_v4l2_producer_bind_capture_queue(&video,&other)==-EBUSY);
    assert(shared_v4l2_producer_bind_capture_queue(&video,&capture_queue)==0);
    assert(!producer_matches_capture_queue(&c) && !producer_matches_capture_queue(&d));
    shared_v4l2_producer_vb2_cancel(&capture_queue,true);
    shared_v4l2_producer_vb2_cancel(&capture_queue,true);
    assert(producer_queue_canceling(&capture_queue) && producer.cancel_depth==2);
    shared_v4l2_producer_exit();
    assert(!producer.initialized && !producer.private_capture_queue);
    assert(!producer.cancel_depth && !producer.cancel_queue);
    assert(!producer_queue_canceling(&capture_queue));
    assert(shared_v4l2_producer_bind_capture_queue(&video,&capture_queue)==-EINVAL);
    setup(false);
    assert(!producer.cancel_depth && !producer.cancel_queue);
    assert(!producer_matches_capture_queue(&a) && !producer_matches_capture_queue(&b));
    assert(shared_v4l2_producer_bind_capture_queue(&video,&other)==0);
    assert(!producer_matches_capture_queue(&a) && producer_matches_capture_queue(&b));
}
static void workers(void)
{
    setup(true); start_session(); assert(producer.started && qcalls==buffers);
    mutex_lock(&driver_lock);
    run_work(&producer.recycle_work);
    assert(!dcalls && producer.recycle_work.pending && producer.recycle_work.delay==1);
    pending_slot=true;
    producer_requeue_ready();
    assert(qcalls==buffers && pending_slot && producer.requeue_work.pending);
    mutex_unlock(&driver_lock);
    run_work(&producer.requeue_work);
    assert(qcalls==buffers+1 && !pending_slot);
    run_work(&producer.recycle_work);
    assert(dcalls==2 && qcalls==buffers+2 && !driver_lock.held);
}
static void ioctl_stop(void)
{
    setup(true); start_session();
    afh_list.first=&consumer;
    mutex_lock(&driver_lock);
    pending_slot=true; producer_requeue_ready();
    adapter_hw_shutdown_if_idle(true, &consumer);
    assert(driver_lock.held && !adapter_hw_init_mutex.held);
    assert(!producer.started && !producer.filp && stops==1 && file_puts==1 && cancels==2);
    assert(!producer.recycle_work.pending && !producer.requeue_work.pending);
    assert(qcalls==buffers && !dcalls);
    mutex_unlock(&driver_lock);
}
static void release_stop(void)
{
    setup(true); start_session();
    /* Original driver release has already returned before the adapter gets here. */
    assert(!driver_lock.held || driver_lock.owner != actor);
    atomic_set(&adapter_consumer_count,1);
    adapter_hw_shutdown_if_idle(false, NULL);
    assert(producer.started && !stops);
    atomic_set(&adapter_consumer_count,0);
    adapter_hw_shutdown_if_idle(false, NULL);
    assert(!driver_lock.held && !adapter_hw_init_mutex.held && stops==1 && file_puts==1);
}
static void prepared_peer(void)
{
    for (int exposed=0; exposed<=1; exposed++) {
        setup(exposed); start_session();
        struct uvc_adapter_fh peer={.role=OPENER_UNSET};
        consumer.role=OPENER_SECOND;
        consumer.next=&peer;
        afh_list.first=&consumer;
        if (exposed) mutex_lock(&driver_lock);
        adapter_hw_shutdown_if_idle(true, &consumer);
        assert(producer.started && producer.filp && !stops && !file_puts && !cancels);
        assert(producer.recycle_work.pending && !afh_lock && !adapter_hw_init_mutex.held);
        if (exposed) { assert(driver_lock.held); mutex_unlock(&driver_lock); }

        /* Release has no excluded caller: even one prepared peer holds the
         * session. It must not cancel work or touch the physical queue. */
        afh_list.first=&peer;
        adapter_hw_shutdown_if_idle(false, NULL);
        assert(producer.started && !stops && !cancels && !driver_lock.held);

        /* With only the STREAMOFF caller remaining, keep the established
         * caller-lock behavior and close the real producer session. */
        consumer.next=NULL; afh_list.first=&consumer;
        if (exposed) mutex_lock(&driver_lock);
        adapter_hw_shutdown_if_idle(true, &consumer);
        assert(!producer.started && !producer.filp && stops==1 && file_puts==1 && cancels==2);
        assert(!afh_lock && !adapter_hw_init_mutex.held);
        if (exposed) { assert(driver_lock.held); mutex_unlock(&driver_lock); }
    }
}
static void detach(void)
{
    setup(true); start_session(); shared_adapter_runtime_exit();
    assert(!producer.initialized && !producer.filp && stops==1 && file_puts==1);
    assert(!driver_lock.held && !adapter_hw_init_mutex.held && cancels==2);
}
static void startup_failure(void)
{
    setup(true); fail_streamon=true; start_session();
    assert(startup_result==-EIO);
    assert(!producer.started && !producer.filp && file_puts==1 && !window_count);
    assert(!producer.recycle_work.pending && !producer.requeue_work.pending);
    assert(!driver_lock.held && !adapter_hw_init_mutex.held);
}
static void device_switch(void)
{
    setup(false); video.num=0; start_session();
    assert(!startup_result && !strcmp(opened_path,"/dev/video0"));
    shared_adapter_runtime_exit();
    setup(true); window_count=8; start_session();
    assert(!startup_result && producer.started && window_count==buffers);
    assert(!strcmp(opened_path,"/dev/video20"));
    int calls=format_calls;
    start_session();
    assert(!startup_result && format_calls==calls);
}
static void startup_error_propagation(void)
{
    const int errors[]={-ENOENT,-ENODEV,-EBUSY,-ENOMEM,-ENOMEM,-EINVAL,-EPIPE,
                        -ENODEV,-ENODEV,-EIO,-EIO};
    for (unsigned stage=1; stage<=sizeof(errors)/sizeof(*errors); stage++) {
        for (int stream=0; stream<=1; stream++) {
            setup(true); fail_stage=stage; window_count=8;
            if (stage==2) capture_file.inode.i_rdev++;
            if (stage==8) capture_file.vdev=NULL;
            if (stage==9) capture_file.inode.i_mode=S_IFREG;
            if (stage==10) fail_streamon=true;
            struct v4l2_requestbuffers rb={.count=8,.type=V4L2_BUF_TYPE_VIDEO_CAPTURE,
                                         .memory=V4L2_MEMORY_MMAP};
            mutex_lock(&driver_lock);
            int ret=stream ? adapter_streamon(&capture_file,NULL,V4L2_BUF_TYPE_VIDEO_CAPTURE) :
                             adapter_reqbufs(&capture_file,NULL,&rb);
            assert(ret==errors[stage-1]);
            assert(driver_lock.held && !adapter_hw_init_mutex.held);
            mutex_unlock(&driver_lock);
            assert(!producer.started && !producer.filp);
            assert(!producer.internal_open_task && !producer.internal_open_vdev);
            assert(!window_count && !consumer.streaming && !consumer.buf_count);
            assert(!mapping_configs && !atomic_read(&adapter_consumer_count));
            assert(!atomic_read(&adapter_consumer_stream_count));
            assert(!producer.recycle_work.pending && !producer.requeue_work.pending);
            assert(file_puts==(stage==1 ? 0 : 1));
            if (stage==1 || stage==2 || stage==8 || stage==9 || stage==11)
                assert(!format_calls && !qcalls);
        }
    }
}
static void ready_after_native(void)
{
    setup(true); window_count=8;
    struct v4l2_requestbuffers rb={.count=8,.type=V4L2_BUF_TYPE_VIDEO_CAPTURE,
                                 .memory=V4L2_MEMORY_MMAP};
    mutex_lock(&driver_lock);
    assert(!adapter_reqbufs(&capture_file,NULL,&rb));
    assert(producer.started && window_count==buffers);
    assert(consumer.buf_count==8 && mapping_configs==1);
    assert(!adapter_streamon(&capture_file,NULL,V4L2_BUF_TYPE_VIDEO_CAPTURE));
    assert(consumer.streaming && atomic_read(&adapter_consumer_count)==1);
    assert(atomic_read(&adapter_consumer_stream_count)==1);
    mutex_unlock(&driver_lock);
}
static void inherited_format(void)
{
    /* Native left MJPG configured; Shared consumer accepts G_FMT, no S_FMT. */
    setup(false);
    struct v4l2_format observed={.type=V4L2_BUF_TYPE_VIDEO_CAPTURE};
    assert(!adapter_g_fmt(&capture_file,NULL,&observed));
    assert(observed.fmt.pix.pixelformat==V4L2_PIX_FMT_MJPEG && !adapter_fmt_valid);
    struct v4l2_requestbuffers rb={.count=8,.type=V4L2_BUF_TYPE_VIDEO_CAPTURE,
                                 .memory=V4L2_MEMORY_MMAP};
    assert(!adapter_reqbufs(&capture_file,NULL,&rb));
    assert(producer.started && get_format_calls==2 && format_calls==1);
    assert(driver_format.fmt.pix.pixelformat==observed.fmt.pix.pixelformat);
    assert(driver_format.fmt.pix.width==observed.fmt.pix.width);
    assert(driver_format.fmt.pix.height==observed.fmt.pix.height);
    assert(adapter_first_fmt.fmt.pix.pixelformat==V4L2_PIX_FMT_MJPEG);
}
static void explicit_format(void)
{
    /* An explicit negotiated hint takes precedence over the old device mode. */
    setup(false);
    driver_format.fmt.pix.pixelformat=V4L2_PIX_FMT_YUYV;
    adapter_first_fmt=driver_format;
    adapter_first_fmt.fmt.pix.pixelformat=V4L2_PIX_FMT_MJPEG;
    adapter_first_fmt.fmt.pix.width=1280; adapter_first_fmt.fmt.pix.height=720;
    adapter_fmt_valid=true;
    start_session();
    assert(!startup_result && producer.started && !get_format_calls && format_calls==1);
    assert(driver_format.fmt.pix.pixelformat==V4L2_PIX_FMT_MJPEG);
    assert(driver_format.fmt.pix.width==1280 && driver_format.fmt.pix.height==720);
}
static void private_queue(void)
{
    setup(false); start_session(); run_work(&producer.recycle_work);
    adapter_hw_shutdown_if_idle(false, NULL);
    assert(!driver_lock.acquired && qcalls==buffers+1 && dcalls==2 && stops==1);
}
static void blocking_wait(void)
{
    static const struct shared_v4l2_delivery_ops ops = {
        .wait_prepare=adapter_delivery_wait_prepare,
        .wait_finish=adapter_delivery_wait_finish,
    };
    for (int exposed=0; exposed<=1; exposed++) {
        setup(exposed);
        struct uvc_adapter_fh owner={.file=&capture_file};
        wait_queue_head_t waitq=0;
        struct shared_v4l2_delivery_client client = {
            .owner=&owner, .file=&capture_file, .waitq=&waitq,
            .streaming=&wait_streaming, .streaming_count=&streaming_count,
            .ops=&ops,
        };
        const int outcomes[] = {0,-EINTR,-EIO};
        for (unsigned i=0; i<sizeof(outcomes)/sizeof(*outcomes); i++) {
            u32 seq=0, retry_reason=0;
            capture_file.f_flags=0; wait_streaming=true; wait_ready=false;
            wait_calls=0; wait_result=outcomes[i]; atomic_set(&streaming_count,1);
            if (exposed) mutex_lock(&driver_lock);
            assert(delivery_wait_ready(&client,&seq,&retry_reason)==outcomes[i]);
            assert(wait_calls==1);
            if (!outcomes[i]) assert(seq==42);
            if (exposed) { assert(driver_lock.held); mutex_unlock(&driver_lock); }
        }
        capture_file.f_flags=O_NONBLOCK; wait_streaming=true; wait_ready=false;
        wait_calls=0; u32 seq=0, retry_reason=0;
        if (exposed) mutex_lock(&driver_lock);
        assert(delivery_wait_ready(&client,&seq,&retry_reason)==-EAGAIN && !wait_calls);
        if (exposed) { assert(driver_lock.held); mutex_unlock(&driver_lock); }
    }
}
int main(int argc,char **argv)
{
    assert(argc==2);
    if (!strcmp(argv[1],"queues")) queues();
    else if (!strcmp(argv[1],"workers")) workers();
    else if (!strcmp(argv[1],"ioctl")) ioctl_stop();
    else if (!strcmp(argv[1],"release")) release_stop();
    else if (!strcmp(argv[1],"prepared-peer")) prepared_peer();
    else if (!strcmp(argv[1],"detach")) detach();
    else if (!strcmp(argv[1],"failure")) startup_failure();
    else if (!strcmp(argv[1],"switch")) device_switch();
    else if (!strcmp(argv[1],"errors")) startup_error_propagation();
    else if (!strcmp(argv[1],"ready")) ready_after_native();
    else if (!strcmp(argv[1],"inherited-format")) inherited_format();
    else if (!strcmp(argv[1],"explicit-format")) explicit_format();
    else if (!strcmp(argv[1],"uvc")) private_queue();
    else if (!strcmp(argv[1],"wait")) blocking_wait();
    else if (!strcmp(argv[1],"inline-scope")) inline_scope();
    else if (!strcmp(argv[1],"inline-budget")) inline_budget();
    else abort();
    return 0;
}
"""


def render_harness(template=HARNESS, *, extra_producer=(), extra_adapter=(), extra_definitions=""):
    """Compile unchanged production bodies into the serial driver-lock fixture."""
    source = (CORE / "v4l2-shared-producer.c").read_text()
    header = (CORE / "v4l2-shared-producer.h").read_text()
    adapter = (CORE / "v4l2-shared-adapter.c").read_text()
    public_header = (CORE.parent / "include/media/v4l2-shared-adapter.h").read_text()
    delivery = (CORE / "v4l2-shared-delivery.c").read_text()
    declarations = []
    for text, name in ((public_header, "v4l2_shared_source_ops"),
                       (header, "shared_v4l2_producer_config"),
                       (header, "shared_v4l2_producer_ops"),
                       (source, "shared_v4l2_producer_state")):
        declarations.append(re.search(rf"^struct {name} \{{.*?^\}};", text,
                                      re.MULTILINE | re.DOTALL).group())
    names = ["shared_v4l2_producer_queue_lock", "producer_assert_queue_locked",
             "producer_queue_work", "producer_stop_work", "shared_v4l2_producer_init",
             "producer_request_recycle", "shared_v4l2_producer_source_work_begin",
             "shared_v4l2_producer_inline_drain", "shared_v4l2_producer_source_work_end",
             "shared_v4l2_producer_prepare_internal_open", "shared_v4l2_producer_consume_internal_open",
             "shared_v4l2_producer_cancel_internal_open",
             "shared_v4l2_producer_started", "shared_v4l2_producer_bind_capture_queue",
             "producer_matches_capture_queue", "shared_v4l2_producer_vb2_cancel",
             "producer_queue_canceling", "producer_requeue_ready_mode", "producer_requeue_ready",
             "producer_requeue_work", "producer_evict_to_target_mode", "shared_v4l2_producer_evict_to_target",
             "producer_recycle_drain", "producer_recycle_work",
             "shared_v4l2_producer_shutdown_locked", "shared_v4l2_producer_startup_locked",
             "shared_v4l2_producer_exit"]
    bodies = ["static void producer_recycle_work(struct work_struct *);",
              "static void producer_requeue_work(struct work_struct *);",
              "static int producer_recycle_drain(bool inline_mode);"]
    bodies += [function(source, name) for name in (*names, *extra_producer)]
    bodies += [function(adapter, name) for name in
               ("adapter_hw_startup", "adapter_hw_startup_if_needed", "is_hw_driver", "adapter_g_fmt",
                "adapter_has_other_external_openers", "adapter_hw_shutdown_if_idle",
                "shared_adapter_runtime_exit",
                "adapter_delivery_queue_lock", "adapter_delivery_wait_prepare",
                "adapter_delivery_wait_finish", "adapter_reqbufs", "adapter_streamon", *extra_adapter)]
    bodies.append(function(delivery, "delivery_wait_ready"))
    trace = (CORE.parent / "include/trace/events/v4l2_shared.h").read_text()
    retry_constants = "\n".join(re.findall(
        r"^#define V4L2_SHARED_DQ_RETRY_\w+\s+\d+$", trace, re.MULTILINE))
    used = "\n".join(bodies)
    counters = "\n".join(row for row in re.findall(
        r"^static atomic64_t recycle_inline_\w+ = .*?;", source, re.MULTILINE)
        if re.search(r"\b" + row.split()[2] + r"\b", used))
    return (template.replace("/* PRODUCTION_TYPES */", "\n".join(declarations))
            .replace("/* RETRY_CONSTANTS */", retry_constants)
            .replace("/* PRODUCTION_FUNCTIONS */", counters + "\n" + extra_definitions + "\n" + used))


class ProducerLockBehavior(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which("cc")
        if not compiler:
            raise unittest.SkipTest("C compiler unavailable")
        temporary = tempfile.TemporaryDirectory(prefix="sharedv4l2-producer-locks-")
        cls.addClassCleanup(temporary.cleanup)
        directory = Path(temporary.name)
        harness = directory / "locks.c"
        harness.write_text(render_harness())
        cls.binary = directory / "locks"
        result = subprocess.run([compiler, "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                                 "-Wno-unused-parameter", "-fsanitize=undefined", "-fno-sanitize-recover=all",
                                 str(harness), "-o", str(cls.binary)], capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def run_case(self, case):
        result = subprocess.run([str(self.binary), case], capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_only_attached_capture_queue_is_selected(self): self.run_case("queues")
    def test_workers_retry_without_blocking_or_holding_driver_lock_for_policy(self): self.run_case("workers")
    def test_ioctl_stop_cancels_work_while_already_holding_driver_lock(self): self.run_case("ioctl")
    def test_release_acquires_driver_lock_before_session_mutex(self): self.run_case("release")
    def test_prepared_peer_retains_session_under_both_driver_lock_models(self): self.run_case("prepared-peer")
    def test_detach_serializes_driver_teardown(self): self.run_case("detach")
    def test_startup_failure_frees_under_caller_lock(self): self.run_case("failure")
    def test_device_switch_opens_current_attached_number(self): self.run_case("switch")
    def test_reqbufs_and_streamon_propagate_errors_without_stale_native_metadata(self): self.run_case("errors")
    def test_successful_start_replaces_native_metadata_before_exposing_buffers(self): self.run_case("ready")
    def test_native_format_is_preserved_when_consumer_accepts_g_fmt_without_s_fmt(self): self.run_case("inherited-format")
    def test_explicit_format_hint_takes_precedence_over_previous_device_format(self): self.run_case("explicit-format")
    def test_uvc_private_queue_keeps_driver_owned_locking(self): self.run_case("uvc")
    def test_blocking_wait_relocks_on_frame_signal_and_streamoff(self): self.run_case("wait")
    def test_inline_scope_preserves_fallbacks_and_deferred_recycling(self): self.run_case("inline-scope")
    def test_inline_budget_defers_remaining_work_without_losing_frames(self): self.run_case("inline-budget")


if __name__ == "__main__":
    unittest.main()
