# Source and license notices

The root `LICENSE` contains the GNU General Public License, version 2. Existing copyright notices and file-specific license declarations are preserved.

## Shared V4L2

`kernel/sharedv4l2/core/` and `kernel/sharedv4l2/include/` retain their original `GPL-2.0` SPDX declarations. The integration patches retain their original contents.

## Linux media sources

`kernel/ports/ubuntu-hwe-6.8/` contains a source subset from the Ubuntu Linux HWE tree, including the Shared V4L2 integration hooks. It is not a complete upstream kernel distribution.

- Upstream project: <https://git.launchpad.net/ubuntu/+source/linux-hwe-6.8>
- Source package: `6.8.0-107.107~22.04.1`
- Source commit: `845fdff44bda297ae0f6bfd6c668eec2b111a49a`
- Original Linux contributor copyright and `GPL-2.0` notices remain in the relevant files.

Reference license texts from the source tree are included in `LICENSES/`. A file's own license declaration still governs that file.

## Build tools and tests

The build and UVC staging scripts derive from this project's build helpers. The module-management tools implement preflight, load, status, and restore. New packaging scripts marked `GPL-2.0-only` use that license. The tests are distributed as part of this GPLv2 project.
