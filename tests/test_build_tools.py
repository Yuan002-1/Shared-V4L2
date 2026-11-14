# SPDX-License-Identifier: GPL-2.0-only
"""Check staging rejection before writes; no patching, compilation or devices."""

import importlib.util
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch


SCRIPT = Path(__file__).resolve().parents[1] / "scripts/prepare_uvc.py"
SPEC = importlib.util.spec_from_file_location("shared_v4l2_prepare_uvc", SCRIPT)
prepare_uvc = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(prepare_uvc)


class UvcStagingBoundaries(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="shared-v4l2-staging-test-")
        self.addCleanup(temporary.cleanup)
        self.base = Path(temporary.name).resolve()
        self.repo = self.base / "repo"
        self.source = self.repo / "kernel/ports/ubuntu-hwe-6.8"
        uvc = self.source / prepare_uvc.RELATIVE_SOURCE
        uvc.mkdir(parents=True)
        for name in [*(name + ".c" for name in prepare_uvc.OBJECTS), "uvcvideo.h"]:
            (uvc / name).write_text("source fixture: " + name + "\n")
        self.core = self.repo / "kernel/sharedv4l2/core"
        self.core.mkdir(parents=True)
        (self.core / "Kbuild").write_text("preserve existing source\n")
        self.outside = self.base / "outside"
        self.outside.mkdir()
        (self.outside / "uvc_driver.c").write_text("preserve outside file\n")
        repository = patch.object(prepare_uvc, "REPO", self.repo)
        repository.start()
        self.addCleanup(repository.stop)
        observer = patch.object(prepare_uvc, "apply_observer",
                                side_effect=AssertionError("rejected path reached patching"))
        self.observer = observer.start()
        self.addCleanup(observer.stop)

    def snapshot(self):
        result = {}
        for path in sorted(self.base.rglob("*")):
            name = str(path.relative_to(self.base))
            if path.is_symlink():
                result[name] = ("symlink", os.readlink(path))
            elif path.is_dir():
                result[name] = ("directory",)
            else:
                result[name] = ("file", path.read_bytes())
        return result

    def assert_rejected_without_writes(self, output):
        before = self.snapshot()
        with self.assertRaises(ValueError):
            prepare_uvc.prepare(self.source, output)
        self.assertEqual(self.snapshot(), before,
                         "rejected staging must not create or change any fixture path")
        self.observer.assert_not_called()

    def test_invalid_output_leaves_sources_and_external_paths_untouched(self):
        for output in (self.core, self.source / prepare_uvc.RELATIVE_SOURCE,
                       self.repo / "build", self.repo / "docs/new-output",
                       self.outside, self.outside / "new-output",
                       self.repo / "build/../../outside/new-output"):
            with self.subTest(output=output.relative_to(self.base)):
                self.assert_rejected_without_writes(output)

    def test_symlinked_build_root_is_rejected_before_external_writes(self):
        (self.repo / "build").symlink_to(self.outside, target_is_directory=True)
        self.assert_rejected_without_writes(self.repo / "build/new-output")

    def test_existing_staging_symlinks_are_rejected(self):
        for name, target in (("uvc_driver.c", self.outside / "uvc_driver.c"),
                             ("include", self.outside),
                             ("missing.h", self.outside / "missing.h")):
            with self.subTest(entry=name):
                output = self.repo / "build" / ("case-" + name.replace(".", "-"))
                output.mkdir(parents=True)
                (output / name).symlink_to(target, target_is_directory=target.is_dir())
                self.assert_rejected_without_writes(output)

    def test_output_alias_and_symlink_ancestor_are_rejected_inside_build(self):
        target = self.repo / "build/real"
        target.mkdir(parents=True)
        alias = self.repo / "build/alias"
        alias.symlink_to(target, target_is_directory=True)
        for output in (alias, alias / "new-output"):
            with self.subTest(output=output.relative_to(self.repo)):
                self.assert_rejected_without_writes(output)


if __name__ == "__main__":
    unittest.main()
