#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Record build inputs before compilation and publish verified module receipts."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parent.parent
MODULES = (('videodev.ko', 'videodev'),
           ('videobuf2-common.ko', 'videobuf2_common'),
           ('uvcvideo.ko', 'uvcvideo'))


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def inputs():
    paths = sorted(p for p in (ROOT / 'kernel').rglob('*')
                   if p.is_file() and p.suffix in ('.c', '.h', '.patch', '.json'))
    paths += [ROOT / 'scripts' / name for name in
              ('build.sh', 'prepare_uvc.py', 'build_manifest.py')]
    return [{'path': str(p.relative_to(ROOT)), 'sha256': sha256(p)} for p in paths]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('action', choices=('begin', 'finish'))
    parser.add_argument('--build-dir', required=True, type=Path)
    parser.add_argument('--kernel-release', required=True)
    args = parser.parse_args()
    build = args.build_dir.resolve()
    if not build.is_relative_to(ROOT / 'build'):
        parser.error('build directory must be inside this repository/build')
    start = build / 'source-inputs.json'
    if args.action == 'begin':
        start.write_text(json.dumps(inputs(), indent=2) + '\n')
        return
    recorded = json.loads(start.read_text())
    if inputs() != recorded:
        raise SystemExit('Build inputs changed during compilation; rebuild before loading')
    modules = []
    for name, expected in MODULES:
        path = build / name
        entry = {'path': name, 'sha256': sha256(path)}
        for field in ('name', 'srcversion', 'vermagic'):
            entry[field] = subprocess.check_output(
                ['modinfo', '-F', field, str(path)], text=True).strip()
            if not entry[field]:
                raise SystemExit(f'{name}: missing {field}')
        if entry['name'] != expected or entry['vermagic'].split()[0] != args.kernel_release:
            raise SystemExit(f'{name}: module identity does not match requested build')
        modules.append(entry)
    record = {'schema_version': 1, 'kernel_release': args.kernel_release,
              'sources': recorded, 'modules': modules,
              'hardware_validation': 'not-performed-by-builder'}
    pending = build / 'build-manifest.json.tmp'
    pending.write_text(json.dumps(record, indent=2) + '\n')
    pending.replace(build / 'build-manifest.json')
    print('Built and recorded: ' + ', '.join(x['path'] for x in modules))


if __name__ == '__main__':
    main()
