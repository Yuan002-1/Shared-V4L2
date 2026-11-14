#!/usr/bin/env bash
# Compile and run userspace regressions without loading modules or using a camera.
set -euo pipefail

repo_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
for tool in python3 gcc cc; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        printf 'Required test dependency is missing: %s\n' "$tool" >&2
        exit 1
    fi
done

cd -- "$repo_root"
exec python3 -B -m unittest discover -s "$repo_root/tests" -p 'test_*.py' -v "$@"
