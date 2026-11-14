#!/usr/bin/env python3
"""Stage bundled UVC sources and the preserved Shared-V4L2 integration patches."""
from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
PATCH = REPO / 'kernel/sharedv4l2/integration/uvc_memory.patch'
QUEUE_PATCH = REPO / 'kernel/sharedv4l2/integration/uvc_capture_queue.patch'
RECYCLE_PATCH = REPO / 'kernel/sharedv4l2/integration/uvc_recycle_cooperate.patch'
ADAPTER_HEADER = REPO / 'kernel/sharedv4l2/include/media/v4l2-shared-adapter.h'
RELATIVE_SOURCE = Path('drivers/media/usb/uvc')
OBJECTS = ('uvc_driver', 'uvc_queue', 'uvc_v4l2', 'uvc_video', 'uvc_ctrl',
           'uvc_status', 'uvc_isight', 'uvc_debugfs', 'uvc_metadata', 'uvc_entity')


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def apply_observer(root, patch=PATCH):
    """Only accept exact hunks; detect an already applied observer without edits."""
    command = ['patch', '--batch', '--fuzz=0', '-p1', '-i', str(patch.resolve())]
    check = subprocess.run(command + ['--dry-run', '--forward'], cwd=root,
                           capture_output=True, text=True)
    if check.returncode:
        reverse = subprocess.run(command + ['--dry-run', '--reverse'], cwd=root,
                                 capture_output=True, text=True)
        if reverse.returncode:
            raise RuntimeError('UVC observation patch does not match this kernel source; '
                               'no source fallback is permitted:\n' + check.stdout + check.stderr)
        return 'already-applied'
    result = subprocess.run(command + ['--forward'], cwd=root, capture_output=True, text=True)
    if result.returncode:
        raise RuntimeError('UVC observation patch failed: ' + result.stdout + result.stderr)
    return 'applied'


def prepare(source_root, output_dir):
    raw_output = Path(output_dir).absolute()
    if any(path.is_symlink() for path in (raw_output, *raw_output.parents)
           if path.is_relative_to(REPO)):
        raise ValueError('symlinked UVC output path is not supported')
    source_root, output_dir = Path(source_root).resolve(), raw_output.resolve()
    # Validate before mkdir/copy: this helper must never stage into kernel
    # sources, another project, or a symlink destination left in a build tree.
    if source_root != (REPO / 'kernel/ports/ubuntu-hwe-6.8').resolve():
        raise ValueError('source-root must be the bundled ubuntu-hwe-6.8 port')
    if (REPO / 'build').is_symlink():
        raise ValueError('symlinked build root is not supported')
    if output_dir == REPO / 'build' or not output_dir.is_relative_to(REPO / 'build'):
        raise ValueError('output-dir must be a subdirectory of this repository/build')
    if output_dir.exists() and any(path.is_symlink() for path in output_dir.rglob('*')):
        raise ValueError('UVC staging directory contains symlinks; use a clean build')
    source = source_root / RELATIVE_SOURCE
    required = [source / (name + '.c') for name in OBJECTS] + [source / 'uvcvideo.h']
    missing = [str(path) for path in required if not path.is_file()]
    if missing:
        raise RuntimeError('matching UVC sources missing; provide the running kernel source '
                           '(do not substitute another kernel version): ' + ', '.join(missing))
    if output_dir == source or source.is_relative_to(output_dir) or output_dir.is_relative_to(source):
        raise ValueError('UVC build output must be separate from native sources')
    files = sorted(path for path in source.iterdir() if path.suffix in ('.c', '.h'))
    output_dir.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='shared-v4l2-uvc-') as temporary:
        stage = Path(temporary)
        staged_source = stage / RELATIVE_SOURCE
        staged_source.mkdir(parents=True)
        for path in files:
            shutil.copyfile(path, staged_source / path.name)
        patch_state = apply_observer(stage)
        queue_patch_state = apply_observer(stage, QUEUE_PATCH)
        recycle_patch_state = apply_observer(stage, RECYCLE_PATCH)
        for path in files:
            # Existing objects are retained, but changed source timestamps cause
            # Kbuild to recompile. The original native source tree is untouched.
            shutil.copyfile(staged_source / path.name, output_dir / path.name)
    (output_dir / 'Kbuild').write_text(
        '# Allocation observer, exact capture-queue binding and opt-in recycling.\n'
        'ccflags-y += -I$(src)/include\n'
        'obj-m += uvcvideo.o\n'
        'uvcvideo-objs := ' + ' '.join(name + '.o' for name in OBJECTS if name != 'uvc_entity') + '\n'
        'ifeq ($(CONFIG_MEDIA_CONTROLLER),y)\nuvcvideo-objs += uvc_entity.o\nendif\n')
    (output_dir / 'include/media').mkdir(parents=True, exist_ok=True)
    shutil.copyfile(ADAPTER_HEADER, output_dir / 'include/media/v4l2-shared-adapter.h')
    receipt = {'schema': 'sharedv4l2.uvc-integration/1', 'source_root': str(source_root.relative_to(REPO)),
               'source_sha256': {path.name: digest(path) for path in files},
               'patch': str(PATCH.relative_to(REPO)), 'patch_sha256': digest(PATCH), 'patch_state': patch_state,
               'source_queue_binding': 'driver-vdev-vb2-queue-v1',
               'queue_patch_sha256': digest(QUEUE_PATCH), 'queue_patch_state': queue_patch_state,
               'recycle_cooperation': 'leased-source-work-default-off-v1',
               'recycle_patch_sha256': digest(RECYCLE_PATCH),
               'recycle_patch_state': recycle_patch_state,
               'adapter_header_sha256': digest(ADAPTER_HEADER),
               'staged_sha256': {path.name: digest(output_dir / path.name) for path in files},
               'kbuild_sha256': digest(output_dir / 'Kbuild'),
               'output_dir': str(output_dir.relative_to(REPO)),
               'endpoint': '/sys/kernel/debug/usb/uvcvideo/<bus>-<device>-<interface>/memory',
               'accounting': 'successful DMA transfer backing requested bytes and page-rounded extents; '
                             'not allocator metadata or total physical memory'}
    (output_dir / 'integration-provenance.json').write_text(json.dumps(receipt, indent=2) + '\n')
    return receipt


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest='command', required=True)
    stage = sub.add_parser('prepare')
    stage.add_argument('--source-root', required=True, type=Path)
    stage.add_argument('--output-dir', required=True, type=Path)
    args = parser.parse_args()
    try:
        print(json.dumps(prepare(args.source_root, args.output_dir), indent=2))
    except (OSError, ValueError, RuntimeError) as exc:
        parser.exit(2, str(exc) + '\n')


if __name__ == '__main__':
    main()
