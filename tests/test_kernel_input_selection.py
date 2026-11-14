#!/usr/bin/env python3
"""Compile the production input-selection wrapper against a recording C shim.

Checks native error preservation and startup-lock recursion without opening a
camera. This is a mechanism regression, not live V4L2 compatibility evidence.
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
#include <stddef.h>
#include <errno.h>
#include <stdio.h>

enum { OPENER_UNSET, OPENER_SECOND, OPENER_OTHER, OPENER_HW };
struct uvc_adapter_fh { int role; };
struct file { struct uvc_adapter_fh *ctx; };
struct mutex { bool held; };
static struct mutex adapter_hw_init_mutex;
static bool adapter_bypass;
static unsigned locks, unlocks, g_calls, s_calls;
static unsigned current_input, selected_input;
static int g_result, s_result;
static bool expect_locked;
static struct file *expected_file;
static int fh_cookie;

static void mutex_lock(struct mutex *m)
{ assert(!m->held); m->held = true; locks++; }
static void mutex_unlock(struct mutex *m)
{ assert(m->held); m->held = false; unlocks++; }
static struct uvc_adapter_fh *ioctl_afh(struct file *file)
{ return file->ctx; }
static int native_g_input(struct file *file, void *fh, unsigned int *input)
{
    assert(file == expected_file && fh == &fh_cookie);
    assert(adapter_hw_init_mutex.held == expect_locked);
    g_calls++;
    if (!g_result) *input = current_input;
    return g_result;
}
static int native_s_input(struct file *file, void *fh, unsigned int input)
{
    assert(file == expected_file && fh == &fh_cookie);
    assert(adapter_hw_init_mutex.held == expect_locked);
    s_calls++;
    selected_input = input;
    if (!s_result) current_input = input;
    return s_result;
}
static struct {
    int (*vidioc_g_input)(struct file *, void *, unsigned int *);
    int (*vidioc_s_input)(struct file *, void *, unsigned int);
} orig_ioctl_ops;

static void reset(struct file *file)
{
    adapter_hw_init_mutex.held = adapter_bypass = false;
    locks = unlocks = g_calls = s_calls = 0;
    current_input = selected_input = 0;
    g_result = s_result = 0;
    expect_locked = true;
    expected_file = file;
    orig_ioctl_ops.vidioc_g_input = native_g_input;
    orig_ioctl_ops.vidioc_s_input = native_s_input;
}
"""


CASES = r"""
int main(void)
{
    struct uvc_adapter_fh a = { OPENER_UNSET };
    struct file file = { &a };

    /* Before and after source startup, all external roles may reselect the
     * real current input without invoking native S_INPUT or taking ownership.
     * With a running UVC source, that native call would return EBUSY. */
    for (int role = OPENER_UNSET; role <= OPENER_OTHER; role++) {
        for (int started = 0; started <= 1; started++) {
            reset(&file); a.role = role;
            s_result = started ? -EBUSY : 0;
            assert(adapter_s_input(&file, &fh_cookie, 0) == 0);
            assert(g_calls == 1 && s_calls == 0);
            assert(locks == 1 && unlocks == 1 && !adapter_hw_init_mutex.held);
        }
    }

    /* Equality is to the queried input, not an assumption that input is 0. */
    reset(&file); current_input = 2; s_result = -EBUSY;
    assert(adapter_s_input(&file, &fh_cookie, 2) == 0);
    assert(g_calls == 1 && s_calls == 0 && current_input == 2);

    /* Different and invalid inputs retain native validation and errors. */
    reset(&file); s_result = -EBUSY;
    assert(adapter_s_input(&file, &fh_cookie, 1) == -EBUSY);
    assert(g_calls == 1 && s_calls == 1 && selected_input == 1 && current_input == 0);
    reset(&file); s_result = -EINVAL;
    assert(adapter_s_input(&file, &fh_cookie, 99) == -EINVAL);
    assert(g_calls == 1 && s_calls == 1 && selected_input == 99);
    reset(&file);
    assert(adapter_s_input(&file, &fh_cookie, 1) == 0);
    assert(g_calls == 1 && s_calls == 1 && current_input == 1);
    assert(adapter_s_input(&file, &fh_cookie, 1) == 0);
    assert(g_calls == 2 && s_calls == 1);

    /* A failed query cannot fabricate a matching current input or success. */
    reset(&file); g_result = -EIO;
    assert(adapter_s_input(&file, &fh_cookie, 0) == -EIO);
    assert(g_calls == 1 && s_calls == 0 && locks == unlocks);

    /* Missing operations do not manufacture driver support. */
    reset(&file); orig_ioctl_ops.vidioc_s_input = NULL;
    assert(adapter_s_input(&file, &fh_cookie, 0) == -ENOTTY);
    assert(g_calls == 0 && s_calls == 0 && locks == 0);
    reset(&file); orig_ioctl_ops.vidioc_g_input = NULL;
    expect_locked = false; s_result = -ENODEV;
    assert(adapter_s_input(&file, &fh_cookie, 0) == -ENODEV);
    assert(g_calls == 0 && s_calls == 1 && locks == 0);

    /* Internal hardware startup may call while already holding init_mutex.
     * It must retain native semantics and never recurse into that mutex. */
    reset(&file); a.role = OPENER_HW;
    adapter_hw_init_mutex.held = true; s_result = -EBUSY;
    assert(adapter_s_input(&file, &fh_cookie, 0) == -EBUSY);
    assert(g_calls == 0 && s_calls == 1 && locks == 0 && unlocks == 0);
    assert(adapter_hw_init_mutex.held);

    /* Explicit bypass likewise always executes native S_INPUT. */
    reset(&file); a.role = OPENER_OTHER; adapter_bypass = true;
    adapter_hw_init_mutex.held = true;
    assert(adapter_s_input(&file, &fh_cookie, 1) == 0);
    assert(g_calls == 0 && s_calls == 1 && locks == 0 && current_input == 1);
    assert(adapter_hw_init_mutex.held);

    /* Unknown openers have the same passthrough policy as the other wrappers. */
    reset(&file); file.ctx = NULL; expect_locked = false; s_result = -EINVAL;
    assert(adapter_s_input(&file, &fh_cookie, 7) == -EINVAL);
    assert(g_calls == 0 && s_calls == 1 && locks == 0 && selected_input == 7);

    puts("production input selection regression: PASS");
    return 0;
}
"""


class InputSelectionTests(unittest.TestCase):
    @unittest.skipUnless(shutil.which("cc"), "C compiler required")
    def test_production_input_selection_semantics(self):
        text = SOURCE.read_text()
        production = "\n".join(function_body(text, name) for name in
                               ("is_hw_driver", "adapter_s_input"))
        with tempfile.TemporaryDirectory(prefix="q3-input-selection-") as temporary:
            root = Path(temporary)
            source, binary = root / "probe.c", root / "probe"
            source.write_text(SHIM + production + CASES)
            compiled = subprocess.run(
                ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
                 str(source), "-o", str(binary)], text=True, capture_output=True)
            self.assertEqual(compiled.returncode, 0, compiled.stderr)
            result = subprocess.run([str(binary)], text=True, capture_output=True, timeout=5)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("production input selection regression: PASS", result.stdout)

    def test_readonly_identity_and_optional_operation_registration(self):
        text = SOURCE.read_text()
        self.assertIn("module_param(adapter_input_selection_version, uint, 0444);", text)
        self.assertIn("static unsigned int adapter_input_selection_version = 1;", text)
        self.assertRegex(text, r"if \(orig_ioctl_ops\.vidioc_s_input\)\s+"
                         r"shared_adapter_ioctl_ops\.vidioc_s_input = adapter_s_input;")


if __name__ == "__main__":
    unittest.main()
