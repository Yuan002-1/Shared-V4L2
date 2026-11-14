# SPDX-License-Identifier: GPL-2.0-only
"""Mock-only module safety tests. No command here loads modules or opens devices."""

import contextlib
import importlib.util
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch


SCRIPT = Path(__file__).resolve().parents[1] / "scripts" / "module_stack.py"
SPEC = importlib.util.spec_from_file_location("shared_v4l2_module_stack", SCRIPT)
stack = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = stack
SPEC.loader.exec_module(stack)


def module(name, family="project", dependencies=()):
    filename = stack.TARGETS.get(name, name.replace("_", "-") + ".ko")
    return stack.Module(name, Path("/" + family) / filename,
                        family + "-" + name, "test-kernel SMP", dependencies)


class FakeHost:
    kernel = "test-kernel"

    def __init__(self):
        self.project = {name: module(name) for name in stack.TARGETS}
        self.distribution = {name: module(name, "distribution") for name in stack.TARGETS}
        self.state = dict(self.distribution)
        self.holders = {"videobuf2_common": {"uvcvideo"}, "videodev": {"uvcvideo"}, "uvcvideo": set()}
        self.extra_refs = {}
        self.builtins = set()
        self.mutations = []
        self.occupied = False
        self.fail_command = None
        self.fail_recovery = False
        self.failed_once = False
        self.expansion = {}

    def loaded(self):
        return {name: {"holders": self.holders.get(name, set()).copy(), "state": "Live",
                       "refcount": len(self.holders.get(name, set())) + self.extra_refs.get(name, 0)}
                for name in self.state}

    def present(self, name):
        return name in self.state or name in self.builtins

    def identity(self, name):
        return self.state[name].srcversion if name in self.state else None

    def devices(self):
        return ["/dev/video-test"]

    def attachment(self):
        return {"attached_video_nr": 0, "adapter_bypass": "N",
                "adapter_stamp_enable": "Y", "adapter_stamp_mode": "1"}

    def check_occupancy(self):
        if self.occupied:
            raise stack.ModuleError("media devices are in use")

    def command(self, args, check=True):
        if args[:3] != ["modprobe", "--show-depends", "--ignore-install"]:
            raise AssertionError("unexpected command: " + str(args))
        return subprocess.CompletedProcess(args, 0, self.expansion.get(args[-1], ""), "")

    def info(self, field, path):
        if field != "name":
            raise AssertionError(field)
        return Path(path).name.split(".ko")[0].replace("-", "_")

    def mutate(self, command):
        self.mutations.append(command)
        if command == self.fail_command and not self.failed_once:
            self.failed_once = True
            raise stack.ModuleError("simulated insertion or removal failure")
        if command[0] == "rmmod":
            del self.state[command[1]]
            self.holders.pop(command[1], None)
            for holders in self.holders.values():
                holders.discard(command[1])
        elif command[:2] == ["modprobe", "--ignore-install"] and command[-1] == "uvcvideo":
            if self.fail_recovery:
                raise stack.ModuleError("simulated recovery failure")
            self.state.update(self.distribution)
        elif command[0] == "insmod":
            for name, expected in self.project.items():
                if str(expected.path) == command[1]:
                    self.state[name] = expected
                    break
            else:
                raise AssertionError(command)
        else:
            raise AssertionError(command)


class SafetyTests(unittest.TestCase):
    def setUp(self):
        self.host = FakeHost()
        self.patchers = [
            patch.object(stack, "read_project", return_value=self.host.project),
            patch.object(stack, "read_distribution", return_value=self.host.distribution),
            patch.object(stack.os, "geteuid", return_value=0),
        ]
        for patcher in self.patchers:
            patcher.start()
            self.addCleanup(patcher.stop)

    def run_replace(self, action="load", dry_run=False):
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            stack.replace(self.host, action, Path("/project"), dry_run)

    def test_occupied_device_refuses_before_mutation(self):
        self.host.occupied = True
        with self.assertRaisesRegex(stack.ModuleError, "in use"):
            self.run_replace()
        self.assertEqual(self.host.mutations, [])

    def test_unknown_holder_refuses_before_any_unload(self):
        self.host.state["v4l2loopback"] = module("v4l2loopback")
        self.host.holders["videodev"].add("v4l2loopback")
        with self.assertRaisesRegex(stack.ModuleError, "other media module v4l2loopback"):
            self.run_replace()
        self.assertEqual(self.host.mutations, [])

    def test_non_module_reference_refuses_before_mutation(self):
        self.host.extra_refs["uvcvideo"] = 1
        with self.assertRaisesRegex(stack.ModuleError, "non-module references"):
            self.run_replace()
        self.assertEqual(self.host.mutations, [])

    def test_builtin_core_refuses_before_mutation(self):
        del self.host.state["videodev"]
        self.host.builtins.add("videodev")
        with self.assertRaisesRegex(stack.ModuleError, "built in"):
            self.run_replace()
        self.assertEqual(self.host.mutations, [])

    def test_dry_run_never_mutates(self):
        self.run_replace(dry_run=True)
        self.assertEqual(self.host.mutations, [])

    def test_stock_restore_dry_run_never_mutates(self):
        self.run_replace(action="restore", dry_run=True)
        self.assertEqual(self.host.mutations, [])

    def test_real_replacement_requires_root(self):
        with patch.object(stack.os, "geteuid", return_value=1000):
            with self.assertRaisesRegex(stack.ModuleError, "requires root"):
                self.run_replace()
        self.assertEqual(self.host.mutations, [])

    def test_success_removes_holders_first_and_keeps_default_parameters(self):
        self.run_replace()
        removed = [command[1] for command in self.host.mutations if command[0] == "rmmod"]
        self.assertEqual(removed[0], "uvcvideo")
        insertions = [command for command in self.host.mutations if command[0] == "insmod"]
        self.assertEqual(len(insertions), 3)
        self.assertTrue(all(len(command) == 2 for command in insertions))
        stack.verify(self.host, self.host.project)

    def test_insertion_failure_restores_and_verifies_all_three_stock_modules(self):
        self.host.fail_command = ["insmod", str(self.host.project["videodev"].path)]
        with self.assertRaisesRegex(stack.ModuleError, "all three distribution module identities were restored"):
            self.run_replace()
        stack.verify(self.host, self.host.distribution)

    def test_partial_unload_failure_attempts_recovery(self):
        self.host.fail_command = ["rmmod", "videobuf2_common"]
        with self.assertRaisesRegex(stack.ModuleError, "identities were restored"):
            self.run_replace()
        stack.verify(self.host, self.host.distribution)

    def test_failed_recovery_is_explicit(self):
        self.host.fail_command = ["insmod", str(self.host.project["videodev"].path)]
        self.host.fail_recovery = True
        with self.assertRaisesRegex(stack.ModuleError, "RECOVERY FAILED"):
            self.run_replace()

    def test_all_three_identities_are_required(self):
        self.host.state = dict(self.host.project)
        self.host.state["videobuf2_common"] = self.host.distribution["videobuf2_common"]
        with self.assertRaisesRegex(stack.ModuleError, "videobuf2_common"):
            stack.verify(self.host, self.host.project)

    def test_unknown_identity_is_never_reported_as_distribution(self):
        self.host.state["videodev"] = module("videodev", "unknown")
        result = stack.describe(self.host, self.host.project, self.host.distribution)
        self.assertEqual(result["modules"]["videodev"]["identity_matches"], [])

    def test_dependency_cannot_load_stock_core_early(self):
        self.host.project["videobuf2_common"] = module("videobuf2_common", dependencies=("surprise",))
        self.host.expansion["surprise"] = "insmod /distribution/videodev.ko\n"
        with self.assertRaisesRegex(stack.ModuleError, "would load stock videodev"):
            self.run_replace()
        self.assertEqual(self.host.mutations, [])

    def test_install_hook_refuses_before_mutation(self):
        self.host.expansion["uvcvideo"] = "install /some/local-hook\n"
        with self.assertRaisesRegex(stack.ModuleError, "unhandled dependency action"):
            self.run_replace()
        self.assertEqual(self.host.mutations, [])

    def test_builtin_dependency_is_read_only(self):
        self.host.expansion["uvcvideo"] = "builtin some_builtin\n"
        self.run_replace(dry_run=True)
        self.assertEqual(self.host.mutations, [])


class ManifestTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.build = self.root / "build"
        self.build.mkdir()
        (self.root / "source.c").write_text("original source")
        self.host = FakeHost()
        self.manifest = {"schema_version": 1, "kernel_release": self.host.kernel,
                         "sources": [{"path": "source.c", "sha256": stack.sha256(self.root / "source.c")}],
                         "modules": []}
        self.modules = {}
        for name, filename in stack.TARGETS.items():
            path = self.build / filename
            path.write_bytes(("binary-" + name).encode())
            self.modules[name] = stack.Module(name, path, "identity-" + name, self.host.kernel + " SMP", ())
            self.manifest["modules"].append({"path": filename, "name": name,
                                              "sha256": stack.sha256(path),
                                              "srcversion": "identity-" + name,
                                              "vermagic": self.host.kernel + " SMP"})
        self.host.inspect = lambda path, name: self.modules[name]

    def read(self):
        (self.build / "build-manifest.json").write_text(json.dumps(self.manifest))
        return stack.read_project(self.host, self.build, self.root)

    def test_valid_manifest_checks_all_three(self):
        self.assertEqual(set(self.read()), set(stack.TARGETS))

    def test_tampered_module_hash_is_rejected(self):
        (self.build / "uvcvideo.ko").write_bytes(b"changed")
        with self.assertRaisesRegex(stack.ModuleError, "SHA-256 mismatch"):
            self.read()

    def test_changed_source_is_rejected(self):
        (self.root / "source.c").write_text("changed source")
        with self.assertRaisesRegex(stack.ModuleError, "source changed"):
            self.read()

    def test_missing_third_module_is_rejected(self):
        self.manifest["modules"].pop()
        with self.assertRaisesRegex(stack.ModuleError, "all three"):
            self.read()

    def test_wrong_kernel_is_rejected(self):
        self.manifest["kernel_release"] = "other-kernel"
        with self.assertRaisesRegex(stack.ModuleError, "kernel release mismatch"):
            self.read()

    def test_manifest_module_identity_mismatch_is_rejected(self):
        self.manifest["modules"][0]["srcversion"] = "wrong"
        with self.assertRaisesRegex(stack.ModuleError, "srcversion differs"):
            self.read()

    def test_manifest_cannot_escape_source_root(self):
        self.manifest["sources"][0]["path"] = "../outside.c"
        with self.assertRaisesRegex(stack.ModuleError, "unsafe manifest path"):
            self.read()

    def test_manifest_symlink_cannot_escape_source_root(self):
        (self.root / "link.c").symlink_to("/etc/passwd")
        self.manifest["sources"][0]["path"] = "link.c"
        with self.assertRaisesRegex(stack.ModuleError, "leaves its root"):
            self.read()


class OccupancyTests(unittest.TestCase):
    def setUp(self):
        self.host = stack.Host()

    def test_fuser_works_without_option_separator_or_mutation_flags(self):
        devices = ["/dev/media0", "/dev/video0"]

        def fuser(args, check=True):
            # Model versions which reject `--`; no option can request a kill.
            self.assertEqual(args, ["fuser", *devices])
            self.assertFalse(check)
            return subprocess.CompletedProcess(args, 1, "", "")

        with patch.object(self.host, "devices", return_value=devices), \
                patch.object(self.host, "command", side_effect=fuser) as command:
            self.host.check_occupancy()
        command.assert_called_once()

    def test_in_use_devices_still_refuse_replacement(self):
        with patch.object(self.host, "devices", return_value=["/dev/video0"]), \
                patch.object(self.host, "command", return_value=subprocess.CompletedProcess([], 0, "1234", "/dev/video0:")):
            with self.assertRaisesRegex(stack.ModuleError, "in use.*1234"):
                self.host.check_occupancy()

    def test_failed_occupancy_scan_is_not_treated_as_free(self):
        for returncode, stderr in ((1, "Permission denied"), (2, "")):
            with self.subTest(returncode=returncode, stderr=stderr), \
                    patch.object(self.host, "devices", return_value=["/dev/video0"]), \
                    patch.object(self.host, "command", return_value=subprocess.CompletedProcess([], returncode, "", stderr)):
                with self.assertRaisesRegex(stack.ModuleError, "cannot establish device occupancy"):
                    self.host.check_occupancy()

    def test_unsafe_paths_are_rejected_without_executing_fuser(self):
        for path in ("-k", "video0", "/dev/../tmp/video0", "/tmp/video0"):
            with self.subTest(path=path), \
                    patch.object(self.host, "devices", return_value=[path]), \
                    patch.object(self.host, "command") as command:
                with self.assertRaisesRegex(stack.ModuleError, "unsafe media device path"):
                    self.host.check_occupancy()
                command.assert_not_called()

    def test_no_devices_skips_fuser(self):
        with patch.object(self.host, "devices", return_value=[]), \
                patch.object(self.host, "command") as command:
            self.host.check_occupancy()
        command.assert_not_called()


class InspectionTests(unittest.TestCase):
    def test_mismatched_vermagic_is_rejected(self):
        host = stack.Host()
        host.kernel = "expected-kernel"
        values = {"name": "videodev", "vermagic": "other-kernel SMP", "srcversion": "ABC"}
        with patch.object(host, "info", side_effect=lambda field, path: values[field]):
            with self.assertRaisesRegex(stack.ModuleError, "does not match"):
                host.inspect(Path("/test.ko"), "videodev")

    def test_missing_identity_is_rejected(self):
        host = stack.Host()
        values = {"name": "videodev", "vermagic": host.kernel + " SMP", "srcversion": ""}
        with patch.object(host, "info", side_effect=lambda field, path: values[field]):
            with self.assertRaisesRegex(stack.ModuleError, "missing srcversion"):
                host.inspect(Path("/test.ko"), "videodev")

    def test_help_is_available_without_root_or_host_inspection(self):
        for action in ("load", "restore", "status"):
            with self.subTest(action=action), patch.object(stack.Host, "command", side_effect=AssertionError("must not inspect")):
                with contextlib.redirect_stdout(io.StringIO()), self.assertRaises(SystemExit) as error:
                    stack.main([action, "--help"])
                self.assertEqual(error.exception.code, 0)

    def test_status_is_read_only_without_root(self):
        host = FakeHost()
        with patch.object(stack, "Host", return_value=host), \
                patch.object(stack, "read_project", return_value=host.project), \
                patch.object(stack, "read_distribution", return_value=host.distribution), \
                patch.object(stack.os, "geteuid", return_value=1000), \
                contextlib.redirect_stdout(io.StringIO()) as output:
            self.assertEqual(stack.main(["status", "--json"]), 0)
        self.assertEqual(host.mutations, [])
        self.assertEqual(json.loads(output.getvalue())["modules"]["videodev"]["identity_matches"], ["distribution"])
        self.assertEqual(json.loads(output.getvalue())["attachment"]["attached_video_nr"], 0)


if __name__ == "__main__":
    unittest.main()
