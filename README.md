# Shared V4L2

## Build

- Target kernel: Ubuntu `6.8.0-138-generic` on x86_64
- Imported native source: `linux-hwe-6.8 6.8.0-107.107~22.04.1` (commit `845fdff44bda297ae0f6bfd6c668eec2b111a49a`)

Run from the repository root on the target kernel. Required tools are Bash, Python 3, Make, the kernel's GCC version, `patch`, `flock`, `modinfo`, and matching kernel headers.

```sh
./scripts/build.sh --check
./scripts/build.sh -j 4
./scripts/test.sh
```
