#!/usr/bin/env python3
"""Exercise the production buffer wrappers without opening a camera.

Compile extracted functions with recording dependencies and real Linux UAPI
structs. This checks dispatch/capability semantics, not live application support.
"""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest


SOURCE = (Path(__file__).resolve().parents[1] /
          "kernel/sharedv4l2/core/v4l2-shared-adapter.c")


def function_body(text, name):
    match = re.search(r"static (?:bool|int) " + name + r"\([^;]*?\)\n\{", text)
    if not match:
        raise AssertionError(f"missing production function: {name}")
    end = text.index("{", match.start()) + 1
    depth = 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[match.start():end]


SHIM = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <linux/videodev2.h>
typedef uint32_t u32;
#define ADAPTER_MAX_BUFS 32
#define READ_ONCE(v) (v)
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define max_t(t, a, b) ((t)(a) > (t)(b) ? (t)(a) : (t)(b))
enum uvc_opener_role { OPENER_UNSET, OPENER_SECOND, OPENER_OTHER, OPENER_HW };
struct mapping { bool active; unsigned count, hardware; size_t bytes; };
struct uvc_adapter_fh {
    enum uvc_opener_role role;
    bool streaming;
    struct mapping mappings;
    unsigned history, semantics, stats, reqbufs_n, buf_count;
    unsigned private_releases, user_releases, user_resets, semantic_resets;
};
struct file { struct uvc_adapter_fh *ctx; };
static struct { int pid; const char *comm; } current_task = { 1, "regression" };
#define current (&current_task)
static void shim_log(const char *format, ...) { (void)format; }
#define pr_info(...) shim_log(__VA_ARGS__)
static const char *role_str(enum uvc_opener_role role)
{ (void)role; return "test"; }
static bool adapter_bypass, adapter_fmt_valid;
static bool adapter_bounded_history_enable, bounded_latched;
static void shared_v4l2_semantics_set_bounded(unsigned *s, bool enabled)
{ (void)s; bounded_latched = enabled; }
static struct v4l2_format adapter_first_fmt;
static unsigned startup_calls, configure_calls, window_resets, last_window_count;
static unsigned req_calls, create_calls, export_calls;
static int startup_result, configure_result, native_result;
static struct file *expected_file;
static int fh_cookie;
static struct uvc_adapter_fh *ioctl_afh(struct file *file) { return file->ctx; }
static bool shared_v4l2_mapping_has_any(struct mapping *m) { return m->active; }
static int shared_v4l2_mapping_configure(struct mapping *m, unsigned n,
                                       unsigned hardware, size_t bytes)
{
    configure_calls++;
    if (configure_result) return configure_result;
    m->count = n; m->hardware = hardware; m->bytes = bytes;
    return 0;
}
static void adapter_private_history_release_mappings(struct uvc_adapter_fh *a)
{ a->private_releases++; }
static void adapter_user_buffers_release_all(struct uvc_adapter_fh *a)
{ a->user_releases++; }
static void shared_v4l2_history_reset(unsigned *history) { *history = 0; }
static void adapter_semantic_reset(struct uvc_adapter_fh *a) { a->semantic_resets++; }
static void adapter_user_buffers_reset(struct uvc_adapter_fh *a) { a->user_resets++; }
static void shared_v4l2_semantics_set_capacity(unsigned *capacity, unsigned n)
{ *capacity = n; }
static void shared_v4l2_cadence_reset(unsigned *stats) { *stats = 0; }
static int adapter_hw_startup_if_needed(void) { startup_calls++; return startup_result; }
static int shared_v4l2_window_count(void) { return 4; }
static bool shared_v4l2_window_get_meta(unsigned index, struct v4l2_buffer *meta)
{ assert(index == 0); meta->length = 2073600; return true; }
static void shared_v4l2_window_reset(unsigned count)
{ window_resets++; last_window_count = count; }
static int native_reqbufs(struct file *file, void *fh, struct v4l2_requestbuffers *rb)
{
    assert(file == expected_file && fh == &fh_cookie); req_calls++;
    if (!native_result) { rb->count = 7; rb->capabilities = V4L2_BUF_CAP_SUPPORTS_DMABUF; }
    return native_result;
}
static int native_create(struct file *file, void *fh, struct v4l2_create_buffers *cb)
{
    assert(file == expected_file && fh == &fh_cookie); create_calls++;
    if (!native_result) { cb->index = 7; cb->capabilities = V4L2_BUF_CAP_SUPPORTS_USERPTR; }
    return native_result;
}
static int native_export(struct file *file, void *fh, struct v4l2_exportbuffer *eb)
{
    assert(file == expected_file && fh == &fh_cookie); export_calls++;
    if (!native_result) eb->fd = 71;
    return native_result;
}
static struct {
    int (*vidioc_reqbufs)(struct file *, void *, struct v4l2_requestbuffers *);
    int (*vidioc_create_bufs)(struct file *, void *, struct v4l2_create_buffers *);
    int (*vidioc_expbuf)(struct file *, void *, struct v4l2_exportbuffer *);
} orig_ioctl_ops;
static void reset(struct file *file, struct uvc_adapter_fh *a)
{
    memset(a, 0, sizeof(*a)); file->ctx = a; expected_file = file;
    adapter_bypass = adapter_fmt_valid = false;
    adapter_bounded_history_enable = bounded_latched = false;
    startup_calls = configure_calls = window_resets = last_window_count = 0;
    req_calls = create_calls = export_calls = 0;
    startup_result = configure_result = native_result = 0;
    orig_ioctl_ops.vidioc_reqbufs = native_reqbufs;
    orig_ioctl_ops.vidioc_create_bufs = native_create;
    orig_ioctl_ops.vidioc_expbuf = native_export;
}
static struct v4l2_requestbuffers request(unsigned count, unsigned memory)
{
    struct v4l2_requestbuffers rb = {0};
    rb.count = count; rb.memory = memory; rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    rb.capabilities = 0xdeadbeef;
    return rb;
}
"""


CASES = r"""
int main(void)
{
    struct uvc_adapter_fh a, before;
    struct file file;
    struct v4l2_requestbuffers rb, rb_before;
    struct v4l2_create_buffers cb, cb_before;
    struct v4l2_exportbuffer eb, eb_before;
    unsigned unsupported[] = { 0, V4L2_MEMORY_USERPTR, V4L2_MEMORY_DMABUF };

    /* Unsupported count=0 probes must not release existing MMAP state,
     * including when busy. Real unsupported requests must not start hardware. */
    for (int role = OPENER_UNSET; role <= OPENER_OTHER; role++) {
        for (unsigned m = 0; m < sizeof(unsupported)/sizeof(unsupported[0]); m++) {
            for (unsigned count = 0; count <= 4; count += 4) {
                for (unsigned busy = 0; busy <= 1; busy++) {
                    reset(&file, &a); a.role = role;
                    a.buf_count = a.reqbufs_n = a.mappings.count = 8;
                    a.mappings.active = a.streaming = busy;
                    before = a; rb = request(count, unsupported[m]); rb_before = rb;
                    assert(adapter_reqbufs(&file, &fh_cookie, &rb) == -EINVAL);
                    assert(!memcmp(&rb, &rb_before, sizeof(rb)));
                    assert(!memcmp(&a, &before, sizeof(a)));
                    assert(!startup_calls && !configure_calls && !req_calls);
                }
            }
        }
    }

    /* Successful MMAP probe/release has truthful capabilities and no producer
     * allocation. Busy or failed releases leave the caller's arguments intact. */
    reset(&file, &a); a.buf_count = a.reqbufs_n = 8;
    rb = request(0, V4L2_MEMORY_MMAP);
    assert(adapter_reqbufs(&file, &fh_cookie, &rb) == 0);
    assert(rb.count == 0 && rb.capabilities == V4L2_BUF_CAP_SUPPORTS_MMAP);
    assert(a.buf_count == 0 && a.reqbufs_n == 0 && a.private_releases == 1);
    assert(a.user_releases == 1 && configure_calls == 1 && !startup_calls && !req_calls);
    for (int error = 0; error < 2; error++) {
        reset(&file, &a); rb = request(0, V4L2_MEMORY_MMAP); rb_before = rb;
        a.mappings.active = !error; configure_result = error ? -ENOMEM : 0;
        before = a;
        assert(adapter_reqbufs(&file, &fh_cookie, &rb) == (error ? -ENOMEM : -EBUSY));
        assert(!memcmp(&rb, &rb_before, sizeof(rb)));
        assert(!memcmp(&a, &before, sizeof(a)) && !startup_calls && !req_calls);
    }

    /* Real MMAP allocation keeps existing slot sizing and advertises only
     * implemented memory support; no native consumer REQBUFS is issued. */
    for (unsigned count = 2; count <= 8; count *= 2) {
        reset(&file, &a); rb = request(count, V4L2_MEMORY_MMAP);
        assert(adapter_reqbufs(&file, &fh_cookie, &rb) == 0);
        assert(rb.count == (count < 4 ? 4 : count));
        assert(rb.capabilities == V4L2_BUF_CAP_SUPPORTS_MMAP);
        assert(a.buf_count == rb.count && a.mappings.count == rb.count);
        assert(a.mappings.hardware == 4 && a.mappings.bytes == 2073600);
        assert(startup_calls == 1 && configure_calls == 1 && !req_calls);
    }
    reset(&file, &a); startup_result = -ENODEV;
    rb = request(4, V4L2_MEMORY_MMAP); rb_before = rb;
    assert(adapter_reqbufs(&file, &fh_cookie, &rb) == -ENODEV);
    assert(!memcmp(&rb, &rb_before, sizeof(rb)) && !configure_calls && !req_calls);

    /* Retention contract latches only on successful REQBUFS; a failed
     * reconfiguration or later parameter write must not change that fd. */
    reset(&file, &a); adapter_bounded_history_enable = true;
    rb = request(8, V4L2_MEMORY_MMAP);
    assert(adapter_reqbufs(&file, &fh_cookie, &rb) == 0 && bounded_latched);
    adapter_bounded_history_enable = false;
    assert(bounded_latched);
    configure_result = -ENOMEM;
    assert(adapter_reqbufs(&file, &fh_cookie, &rb) == -ENOMEM && bounded_latched);
    configure_result = 0; rb = request(0, V4L2_MEMORY_MMAP);
    assert(adapter_reqbufs(&file, &fh_cookie, &rb) == 0 && !bounded_latched);

    /* CREATE_BUFS count=0 is capability-only; other existing unsupported cases
     * still fail, with no argument or adapter-state mutation. */
    reset(&file, &a); memset(&cb, 0, sizeof(cb)); cb.memory = V4L2_MEMORY_MMAP;
    cb.index = 99; cb.capabilities = 0xdeadbeef; before = a;
    assert(adapter_create_bufs(&file, &fh_cookie, &cb) == 0);
    assert(cb.index == 0 && cb.count == 0 && cb.capabilities == V4L2_BUF_CAP_SUPPORTS_MMAP);
    assert(!memcmp(&a, &before, sizeof(a)) && !startup_calls && !configure_calls && !create_calls);
    for (unsigned memory = 0; memory <= V4L2_MEMORY_DMABUF; memory++) {
        for (unsigned count = 0; count <= 4; count += 4) {
            if (!count && memory == V4L2_MEMORY_MMAP) continue;
            memset(&cb, 0, sizeof(cb)); cb.memory = memory; cb.count = count;
            cb.capabilities = 0xdeadbeef; cb_before = cb;
            assert(adapter_create_bufs(&file, &fh_cookie, &cb) == -EOPNOTSUPP);
            assert(!memcmp(&cb, &cb_before, sizeof(cb)) && !create_calls && !configure_calls);
        }
    }

    /* Both GStreamer's sentinel probe and a real allocated-slot export must
     * reject shared external DMA export. Never leak a native fd or EBUSY. */
    for (int role = OPENER_UNSET; role <= OPENER_OTHER; role++) {
        for (int allocated = 0; allocated <= 1; allocated++) {
            reset(&file, &a); a.role = role; a.buf_count = allocated ? 4 : 0;
            memset(&eb, 0, sizeof(eb)); eb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            eb.index = allocated ? 0 : (unsigned)-1; eb.plane = allocated ? 0 : (unsigned)-1;
            eb.fd = -1; eb.flags = 0x80002; eb_before = eb; before = a;
            native_result = allocated ? 0 : -EBUSY;
            assert(adapter_expbuf(&file, &fh_cookie, &eb) == -ENOTTY);
            assert(!memcmp(&eb, &eb_before, sizeof(eb)) && !export_calls);
            assert(!memcmp(&a, &before, sizeof(a)) && !startup_calls);
            orig_ioctl_ops.vidioc_expbuf = NULL;
            assert(adapter_expbuf(&file, &fh_cookie, &eb) == -ENOTTY);
            assert(!memcmp(&eb, &eb_before, sizeof(eb)));
        }
    }

    /* HW, bypass and unknown handles retain native memory models, callbacks,
     * capabilities, success mutations and exact errors. Missing optional
     * callbacks remain unsupported, rather than fabricated success. */
    for (int route = 0; route < 3; route++) {
        for (int error = 0; error < 2; error++) {
            reset(&file, &a);
            if (route == 0) a.role = OPENER_HW;
            if (route == 1) adapter_bypass = true;
            if (route == 2) file.ctx = NULL;
            native_result = error ? -EIO : 0;
            rb = request(4, V4L2_MEMORY_DMABUF); rb_before = rb;
            assert(adapter_reqbufs(&file, &fh_cookie, &rb) == native_result);
            assert(req_calls == 1 && !configure_calls && !startup_calls);
            if (error) assert(!memcmp(&rb, &rb_before, sizeof(rb)) && !window_resets);
            else assert(rb.count == 7 && rb.capabilities == V4L2_BUF_CAP_SUPPORTS_DMABUF &&
                        window_resets == 1 && last_window_count == 7);
            memset(&cb, 0, sizeof(cb)); cb.memory = V4L2_MEMORY_USERPTR; cb.count = 4;
            cb_before = cb;
            assert(adapter_create_bufs(&file, &fh_cookie, &cb) == native_result);
            assert(create_calls == 1);
            if (error) assert(!memcmp(&cb, &cb_before, sizeof(cb)));
            else assert(cb.index == 7 && cb.capabilities == V4L2_BUF_CAP_SUPPORTS_USERPTR);
            memset(&eb, 0, sizeof(eb)); eb.fd = -1; eb_before = eb;
            assert(adapter_expbuf(&file, &fh_cookie, &eb) == native_result);
            assert(export_calls == 1);
            if (error) assert(!memcmp(&eb, &eb_before, sizeof(eb)));
            else assert(eb.fd == 71);
            orig_ioctl_ops.vidioc_expbuf = NULL; eb_before = eb;
            assert(adapter_expbuf(&file, &fh_cookie, &eb) == -ENOTTY);
            assert(!memcmp(&eb, &eb_before, sizeof(eb)) && export_calls == 1);
            orig_ioctl_ops.vidioc_create_bufs = NULL; cb_before = cb;
            assert(adapter_create_bufs(&file, &fh_cookie, &cb) == -ENOTTY);
            assert(!memcmp(&cb, &cb_before, sizeof(cb)) && create_calls == 1);
        }
    }
    puts("production buffer capabilities regression: PASS");
    return 0;
}
"""


class BufferCapabilitiesTests(unittest.TestCase):
    @unittest.skipUnless(shutil.which("cc"), "C compiler required")
    def test_static_capacity_setter_rejects_removed_zero_history_mode(self):
        production = function_body(SOURCE.read_text(), "adapter_static_capacity_set")
        harness = r"""
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
struct kernel_param { void *arg; };
#define WRITE_ONCE(target, value) ((target) = (value))
static int kstrtoint(const char *text, unsigned base, int *value)
{
    char *end;
    long parsed;
    errno = 0;
    parsed = strtol(text, &end, base);
    if (errno || parsed < INT_MIN || parsed > INT_MAX) return -ERANGE;
    if (end == text || (*end && !(*end == '\n' && !end[1]))) return -EINVAL;
    *value = parsed;
    return 0;
}
/* PRODUCTION */
int main(void)
{
    const char *valid[] = {"-1", "1", "4", "32", "0x8", "2147483647"};
    const int expected[] = {-1, 1, 4, 32, 8, INT_MAX};
    const char *invalid[] = {"0", "0x0", "-2", "-2147483648", "2147483648",
                             "-2147483649", "", "wrong", "4garbage"};
    int value = 7;
    struct kernel_param param = { .arg = &value };
    for (unsigned i = 0; i < sizeof(valid)/sizeof(valid[0]); i++) {
        assert(!adapter_static_capacity_set(valid[i], &param));
        assert(value == expected[i]);
    }
    for (unsigned i = 0; i < sizeof(invalid)/sizeof(invalid[0]); i++) {
        value = 7;
        assert(adapter_static_capacity_set(invalid[i], &param) == -EINVAL);
        assert(value == 7); /* Rejected writes must preserve the setting. */
    }
    /* Adaptive mode remains selectable; its runtime allocation may be zero. */
    assert(!adapter_static_capacity_set("-1", &param) && value == -1);
    return 0;
}
"""
        with tempfile.TemporaryDirectory(prefix="shared-static-capacity-") as temporary:
            source, binary = Path(temporary) / "setter.c", Path(temporary) / "setter"
            source.write_text(harness.replace("/* PRODUCTION */", production))
            compiled = subprocess.run(
                ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
                 str(source), "-o", str(binary)], text=True, capture_output=True)
            self.assertEqual(compiled.returncode, 0, compiled.stderr)
            result = subprocess.run([str(binary)], text=True, capture_output=True, timeout=5)
            self.assertEqual(result.returncode, 0, result.stderr)

    @unittest.skipUnless(shutil.which("cc"), "C compiler required")
    def test_production_buffer_capabilities(self):
        text = SOURCE.read_text()
        production = "\n".join(function_body(text, name) for name in
                               ("is_hw_driver", "adapter_reqbufs",
                                "adapter_create_bufs", "adapter_expbuf"))
        with tempfile.TemporaryDirectory(prefix="q3-buffer-capabilities-") as temporary:
            root = Path(temporary)
            source, binary = root / "probe.c", root / "probe"
            source.write_text(SHIM + production + CASES)
            compiled = subprocess.run(
                ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
                 str(source), "-o", str(binary)], text=True, capture_output=True)
            self.assertEqual(compiled.returncode, 0, compiled.stderr)
            result = subprocess.run([str(binary)], text=True, capture_output=True, timeout=5)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("production buffer capabilities regression: PASS", result.stdout)

    def test_readonly_identity_and_native_operation_registration(self):
        text = SOURCE.read_text()
        self.assertIn("static unsigned int adapter_buffer_capabilities_version = 1;", text)
        self.assertIn("module_param(adapter_buffer_capabilities_version, uint, 0444);", text)
        self.assertRegex(text, r"if \(orig_ioctl_ops\.vidioc_expbuf\)\s+"
                         r"shared_adapter_ioctl_ops\.vidioc_expbuf = adapter_expbuf;")


if __name__ == "__main__":
    unittest.main()
