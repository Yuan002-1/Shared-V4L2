#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Temporary V4L2 stack replacement, with fail-closed preflight and recovery."""

import argparse
import dataclasses
import hashlib
import json
import os
from pathlib import Path
import platform
import shlex
import signal
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[1]
TARGETS = {"videobuf2_common": "videobuf2-common.ko",
           "videodev": "videodev.ko", "uvcvideo": "uvcvideo.ko"}
SAFE_UNLOAD = set(TARGETS) | {"videobuf2_v4l2", "videobuf2_vmalloc", "videobuf2_memops"}
DEVICE_GLOBS = ("video*", "media*", "v4l-subdev*", "vbi*", "radio*", "swradio*")


class ModuleError(RuntimeError):
    pass


def sha256(path):
    digest = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def within(root, relative):
    """Manifest paths are relative and cannot escape their declared root."""
    path = Path(relative)
    if path.is_absolute() or ".." in path.parts:
        raise ModuleError(f"unsafe manifest path: {relative}")
    resolved = (root / path).resolve()
    if not resolved.is_relative_to(root.resolve()):
        raise ModuleError(f"manifest path leaves its root: {relative}")
    return resolved


@dataclasses.dataclass(frozen=True)
class Module:
    name: str
    path: Path
    srcversion: str
    vermagic: str
    dependencies: tuple


class Host:
    """All operating-system effects live here so tests never touch a camera."""

    def __init__(self):
        self.kernel = platform.release()

    def command(self, args, check=True):
        try:
            result = subprocess.run([str(arg) for arg in args], check=False,
                                    text=True, capture_output=True)
        except OSError as exc:
            raise ModuleError(f"cannot execute {args[0]}: {exc}") from exc
        if check and result.returncode:
            detail = (result.stderr or result.stdout).strip()
            raise ModuleError(f"{shlex.join(map(str, args))} failed ({result.returncode}): {detail}")
        return result

    def info(self, field, path):
        return self.command(["modinfo", "-F", field, str(path)]).stdout.strip()

    def inspect(self, path, expected_name):
        name = self.info("name", path).replace("-", "_")
        magic = self.info("vermagic", path)
        version = self.info("srcversion", path)
        if name != expected_name:
            raise ModuleError(f"{path}: module name {name!r}, expected {expected_name!r}")
        if not magic or magic.split()[0] != self.kernel:
            raise ModuleError(f"{path}: vermagic {magic!r} does not match running kernel {self.kernel}")
        if not version:
            raise ModuleError(f"{path}: missing srcversion; cannot verify loaded module identity")
        dependencies = tuple(part.strip().replace("-", "_")
                             for part in self.info("depends", path).split(",") if part.strip())
        return Module(name, Path(path), version, magic, dependencies)

    def loaded(self):
        result = {}
        for line in Path("/proc/modules").read_text().splitlines():
            name, _, refs, holders, state, *_ = line.split()
            result[name] = {"refcount": int(refs), "state": state,
                            "holders": set(holders.rstrip(",").split(",")) - {"", "-"}}
        return result

    def present(self, name):
        return (Path("/sys/module") / name).exists()

    def identity(self, name):
        try:
            return (Path("/sys/module") / name / "srcversion").read_text().strip()
        except (OSError, PermissionError):
            return None

    def attachment(self):
        result = {}
        parameter_root = Path("/sys/module/videodev/parameters")
        for name in ("adapter_attached_video_nr", "adapter_bypass", "adapter_stamp_enable", "adapter_stamp_mode"):
            try:
                value = (parameter_root / name).read_text().strip()
                result[name] = int(value) if name == "adapter_attached_video_nr" else value
            except (OSError, ValueError):
                result[name] = None
        result["attached_video_nr"] = result.pop("adapter_attached_video_nr")
        return result

    def devices(self):
        return sorted({str(path) for pattern in DEVICE_GLOBS for path in Path("/dev").glob(pattern)})

    def check_occupancy(self):
        devices = self.devices()
        if not devices:
            return
        # Some psmisc fuser versions reject `--`. Absolute /dev children cannot
        # be parsed as options, so enforce that boundary and pass no flags.
        if any(not Path(path).is_absolute() or Path(path).parent != Path("/dev")
               for path in devices):
            raise ModuleError("unsafe media device path in occupancy check")
        result = self.command(["fuser", *devices], check=False)
        if result.returncode == 0:
            raise ModuleError(f"media devices are in use (PIDs: {result.stdout.strip()}); close consumers and retry")
        if result.returncode != 1 or result.stderr.strip():
            raise ModuleError(f"cannot establish device occupancy: {result.stderr.strip() or 'fuser failed'}")

    def mutate(self, command):
        print("+ " + shlex.join(map(str, command)), flush=True)
        self.command(command)


def read_project(host, build_dir, root=ROOT):
    manifest_path = build_dir / "build-manifest.json"
    try:
        manifest = json.loads(manifest_path.read_text())
    except (OSError, ValueError) as exc:
        raise ModuleError(f"cannot read {manifest_path}: {exc}; run scripts/build.sh first") from exc
    if not isinstance(manifest, dict) or manifest.get("schema_version") != 1 or manifest.get("kernel_release") != host.kernel:
        raise ModuleError("build manifest schema or kernel release mismatch; rebuild for this kernel")
    sources = manifest.get("sources")
    artifacts = manifest.get("modules")
    if not isinstance(sources, list) or not sources or not isinstance(artifacts, list):
        raise ModuleError("build manifest must contain source and module SHA-256 records")
    seen_sources = set()
    for record in sources:
        if not isinstance(record, dict) or not isinstance(record.get("path"), str):
            raise ModuleError("invalid source record in build manifest")
        path = within(root, record["path"])
        if path in seen_sources:
            raise ModuleError("duplicate source record in build manifest")
        seen_sources.add(path)
        if sha256(path) != record.get("sha256"):
            raise ModuleError(f"source changed since build: {record['path']}; rebuild first")
    records = {}
    for record in artifacts:
        if not isinstance(record, dict) or record.get("path") not in TARGETS.values():
            raise ModuleError("unexpected module record in build manifest")
        if record["path"] in records:
            raise ModuleError("duplicate module record in build manifest")
        records[record["path"]] = record
    if set(records) != set(TARGETS.values()):
        raise ModuleError("build manifest must identify all three project modules")
    modules = {}
    for name, filename in TARGETS.items():
        path = within(build_dir, filename)
        record = records[filename]
        if sha256(path) != record.get("sha256"):
            raise ModuleError(f"module SHA-256 mismatch: {filename}; rebuild first")
        module = host.inspect(path, name)
        for key in ("name", "srcversion", "vermagic"):
            if record.get(key) != getattr(module, key):
                raise ModuleError(f"{filename}: {key} differs from build manifest")
        modules[name] = module
    return modules


def read_distribution(host):
    modules = {}
    stock_root = Path("/lib/modules") / host.kernel / "kernel"
    for name in TARGETS:
        path = Path(host.info("filename", name))
        if not path.is_absolute() or not path.resolve().is_relative_to(stock_root.resolve()):
            raise ModuleError(f"{name}: modprobe resolves outside the stock kernel module tree: {path}")
        modules[name] = host.inspect(path, name)
    return modules


def unload_plan(host):
    loaded = host.loaded()
    for name in TARGETS:
        if host.present(name) and name not in loaded:
            raise ModuleError(f"{name} is built in or module state is unreadable; cannot replace it")
    order, visited, visiting = [], set(), set()

    def visit(name):
        if name not in loaded or name in visited:
            return
        if name not in SAFE_UNLOAD:
            raise ModuleError(f"other media module {name} holds the V4L2 stack; unload it explicitly first")
        if name in visiting:
            raise ModuleError(f"cyclic module dependency at {name}")
        visiting.add(name)
        entry = loaded[name]
        if entry["state"] != "Live":
            raise ModuleError(f"{name}: module is {entry['state']}, not Live")
        if entry["refcount"] < 0 or entry["refcount"] > len(entry["holders"]):
            raise ModuleError(f"{name}: non-module references are active (refcount {entry['refcount']}); close consumers first")
        for holder in sorted(entry["holders"]):
            if holder not in loaded:
                raise ModuleError(f"module state changed while inspecting {name}; retry preflight")
            visit(holder)
        visiting.remove(name)
        visited.add(name)
        order.append(name)

    for name in TARGETS:
        visit(name)
    return order


def expanded_dependencies(host, name):
    result = host.command(["modprobe", "--show-depends", "--ignore-install", name])
    paths = []
    for line in result.stdout.splitlines():
        fields = shlex.split(line)
        if not fields:
            continue
        if fields[0] == "builtin" and len(fields) == 2:
            continue
        if fields[0] != "insmod" or len(fields) < 2:
            raise ModuleError(f"unhandled dependency action for {name}: {line}")
        paths.append(Path(fields[1]))
    return paths


def check_distribution_plan(host, distribution):
    for path in expanded_dependencies(host, "uvcvideo"):
        name = host.info("name", path).replace("-", "_")
        if name in TARGETS and path.resolve() != distribution[name].path.resolve():
            raise ModuleError(f"distribution dependency resolves to unexpected {name}: {path}")


def dependency_commands(host, modules):
    """Plan dependencies without letting modprobe insert a stock target early."""
    commands, inserted, prepared = [], set(), set()
    for name, module in modules.items():
        for dep in module.dependencies:
            if dep in inserted or dep in prepared:
                continue
            if dep in TARGETS:
                raise ModuleError(f"unexpected project module dependency order: {name} requires {dep}")
            # Read-only expansion also rejects install hooks and early core loads.
            for path in expanded_dependencies(host, dep):
                dependency_name = host.info("name", path).replace("-", "_")
                if dependency_name in TARGETS and dependency_name not in inserted:
                    raise ModuleError(f"dependency {dep} would load stock {dependency_name} before project insertion")
            commands.append(["modprobe", "--ignore-install", dep])
            prepared.add(dep)
        commands.append(["insmod", str(module.path)])
        inserted.add(name)
    return commands


def verify(host, modules):
    errors = []
    for name, module in modules.items():
        current = host.identity(name)
        if not host.present(name) or current != module.srcversion:
            errors.append(f"{name}: loaded srcversion {current!r}, expected {module.srcversion!r}")
    if errors:
        raise ModuleError("module identity verification failed: " + "; ".join(errors))


def describe(host, project=None, distribution=None):
    result = {"kernel_release": host.kernel, "devices": host.devices(),
              "attachment": host.attachment(), "modules": {}}
    for name in TARGETS:
        present = host.present(name)
        identity = host.identity(name) if present else None
        matches = []
        for label, expected in (("project", project), ("distribution", distribution)):
            if expected and present and identity and identity == expected[name].srcversion:
                matches.append(label)
        result["modules"][name] = {"present": present, "srcversion": identity,
                                    "identity_matches": matches}
    return result


def print_status(status):
    print(f"Running kernel: {status['kernel_release']}")
    for name, value in status["modules"].items():
        state = "/".join(value["identity_matches"]) or ("unverified" if value["present"] else "absent")
        print(f"{name}: {state}; srcversion={value['srcversion'] or 'unavailable'}")
    print("Media device nodes: " + (", ".join(status["devices"]) or "none"))
    attachment = status["attachment"]
    number = attachment["attached_video_nr"]
    print("Shared capture node: " + (f"/dev/video{number}" if number is not None and number >= 0 else "not attached or unavailable"))
    print("Adapter parameters: " + ", ".join(f"{name}={attachment[name] or 'unavailable'}"
          for name in ("adapter_bypass", "adapter_stamp_enable", "adapter_stamp_mode")))


def restore_distribution(host, distribution):
    host.check_occupancy()
    for name in unload_plan(host):
        host.mutate(["rmmod", name])
    host.mutate(["modprobe", "--ignore-install", "uvcvideo"])
    verify(host, distribution)


def replace(host, action, build_dir, dry_run=False, root=ROOT):
    if not dry_run and os.geteuid() != 0:
        raise ModuleError(f"{action} requires root; use sudo scripts/{action}.sh, or --dry-run to inspect a plan")
    project = read_project(host, build_dir, root) if action == "load" else None
    # A usable restoration path is mandatory before touching a loaded module.
    distribution = read_distribution(host)
    check_distribution_plan(host, distribution)
    commands = dependency_commands(host, project) if project else [["modprobe", "--ignore-install", "uvcvideo"]]
    host.check_occupancy()
    removal = unload_plan(host)
    if dry_run:
        print("Dry run: preflight and proposed commands only; no module state changed.")
        if os.geteuid() != 0:
            print("Device occupancy visibility is limited without root; actual replacement repeats this check as root.")
        for command in [["rmmod", name] for name in removal] + commands:
            print("  " + shlex.join(command))
        return
    try:
        for name in removal:
            host.mutate(["rmmod", name])
        for command in commands:
            host.mutate(command)
        verify(host, project or distribution)
    except (ModuleError, OSError, KeyboardInterrupt, InterruptedError) as exc:
        print(f"Replacement failed: {exc or type(exc).__name__}. Attempting distribution recovery.", file=sys.stderr)
        # Do not interrupt recovery a second time with Ctrl-C or SIGTERM.
        previous = {sig: signal.signal(sig, signal.SIG_IGN) for sig in (signal.SIGINT, signal.SIGTERM)}
        try:
            restore_distribution(host, distribution)
        except (ModuleError, OSError) as recovery:
            print_status(describe(host, project, distribution))
            raise ModuleError(f"RECOVERY FAILED: {recovery}. Module state is incomplete; resolve holders and rerun restore.sh, or reboot.") from exc
        finally:
            for sig, handler in previous.items():
                signal.signal(sig, handler)
        raise ModuleError("replacement failed; all three distribution module identities were restored") from exc
    print("All three " + ("project" if project else "distribution") + " module identities verified.")


def main(argv=None):
    host = Host()
    parser = argparse.ArgumentParser(description="Inspect or temporarily replace the V4L2 kernel module stack.")
    commands = parser.add_subparsers(dest="action", required=True)
    default_build = ROOT / "build" / ("shared_v4l2-" + host.kernel)
    for action in ("load", "restore", "status"):
        sub = commands.add_parser(action, description={
            "load": "Load the three locally built modules. Checks hashes, occupancy, dependencies and module identities; restores stock modules on failure.",
            "restore": "Restore the stock modules for the running kernel.",
            "status": "Report module identity and device-node presence."
        }[action])
        if action != "restore":
            sub.add_argument("--build-dir", type=Path, default=default_build, help="build directory (default: %(default)s)")
        if action != "status":
            sub.add_argument("--dry-run", action="store_true", help="print the plan without changing module state")
        else:
            sub.add_argument("--json", action="store_true", help="emit machine-readable state")
    args = parser.parse_args(argv)
    try:
        if args.action == "status":
            warnings = []
            identities = {}
            for label, reader in (("project", lambda: read_project(host, args.build_dir.resolve())),
                                  ("distribution", lambda: read_distribution(host))):
                try:
                    identities[label] = reader()
                except (ModuleError, OSError, ValueError, TypeError) as exc:
                    identities[label] = None
                    warnings.append(f"{label} identity unavailable: {exc}")
            status = describe(host, **identities)
            status["warnings"] = warnings
            if args.json:
                print(json.dumps(status, indent=2))
            else:
                print_status(status)
                for warning in warnings:
                    print("Note: " + warning)
        else:
            def interrupted(signum, _frame):
                raise InterruptedError(f"interrupted by signal {signum}")
            signal.signal(signal.SIGTERM, interrupted)
            replace(host, args.action, getattr(args, "build_dir", default_build).resolve(), args.dry_run)
    except (ModuleError, OSError, ValueError, TypeError) as exc:
        print(f"Error: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
