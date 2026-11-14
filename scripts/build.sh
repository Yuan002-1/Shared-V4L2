#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Rebuild the three media modules from the versioned local source.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KREL="$(uname -r)"
KBUILD="/lib/modules/${KREL}/build"
SRC_ROOT="${ROOT}/kernel/ports/ubuntu-hwe-6.8"
BUILD_DIR="${ROOT}/build/shared_v4l2-${KREL}"
CLEAN=0
CHECK=0
JOBS=2
usage() {
    cat <<'EOF'
Usage: scripts/build.sh [--check] [--clean] [-j JOBS]
  --check   Check dependencies and source paths without compiling or loading.
  --clean   Remove only this repository's build directory before compiling.
  -j JOBS   Number of compiler jobs (default: 2).
This build targets 6.8.0-138-generic on x86_64; other releases require a port.
The imported source package is 6.8.0-107.107~22.04.1.
EOF
}
while (($#)); do
    case "$1" in
        --help|-h) usage; exit 0 ;;
        --check) CHECK=1; shift ;;
        --clean) CLEAN=1; shift ;;
        -j|--jobs) (($# >= 2)) || { usage >&2; exit 2; }; JOBS="$2"; shift 2 ;;
        *) echo "Unknown argument: $1" >&2; usage >&2; exit 2 ;;
    esac
done
[[ "$JOBS" =~ ^[1-9][0-9]*$ ]] || { echo 'JOBS must be a positive integer' >&2; exit 2; }
[[ "$KREL" == 6.8.0-138-generic && "$(uname -m)" == x86_64 ]] || {
    echo "Unsupported target: $(uname -m)/${KREL}; see docs/porting.md" >&2; exit 2;
}
for tool in make python3 patch modinfo flock; do
    command -v "$tool" >/dev/null || { echo "Missing dependency: $tool" >&2; exit 1; }
done
KCC="$(sed -n 's/.*(\(x86_64-linux-gnu-gcc-[0-9]*\) .*/\1/p' /proc/version | head -1)"
KCC="${CC:-${KCC:-gcc}}"
command -v "$KCC" >/dev/null || { echo "Missing compiler: $KCC" >&2; exit 1; }
[[ -d "$KBUILD" && -f "$KBUILD/Module.symvers" ]] || {
    echo "Install matching kernel headers: $KBUILD (including Module.symvers)" >&2; exit 1;
}
# Distribution headers may have a base Makefile version distinct from the ABI
# suffix; use the generated release actually embedded in module vermagic.
HEADER_RELEASE="$(sed -n 's/^#define UTS_RELEASE "\([^"]*\)"/\1/p' "$KBUILD/include/generated/utsrelease.h")"
[[ "$HEADER_RELEASE" == "$KREL" ]] || { echo "Header release mismatch: $HEADER_RELEASE" >&2; exit 1; }
V4L2_SRC="${SRC_ROOT}/drivers/media/v4l2-core"
VB2_SRC="${SRC_ROOT}/drivers/media/common/videobuf2"
INC_SRC="${SRC_ROOT}/include"
SHARED_V4L2_ROOT="${ROOT}/kernel/sharedv4l2"
SHARED_V4L2_SRC="${SHARED_V4L2_ROOT}/core"
SHARED_V4L2_INC="${SHARED_V4L2_ROOT}/include"
for path in "$V4L2_SRC/v4l2-dev.c" "$VB2_SRC/videobuf2-core.c" \
            "$SRC_ROOT/drivers/media/usb/uvc/uvcvideo.h" \
            "$INC_SRC/trace/events/vb2.h" "$INC_SRC/trace/events/v4l2.h" \
            "$SHARED_V4L2_SRC/v4l2-shared-adapter.c"; do
    [[ -f "$path" ]] || { echo "Missing source: $path" >&2; exit 1; }
done
printf 'Target: %s\nCompiler: %s\nHeaders: %s\n' "$KREL" "$KCC" "$KBUILD"
if ((CHECK)); then
    echo 'Dependency/path checks passed; no modules compiled or loaded.'
    exit 0
fi
[[ ! -L "$ROOT/build" && ! -L "$BUILD_DIR" ]] || { echo 'Refusing symlinked build directory' >&2; exit 1; }
mkdir -p "$ROOT/build"
exec 9>"$ROOT/build/.shared-v4l2-build.lock"
flock -n 9 || { echo 'Another build is active' >&2; exit 1; }
if ((CLEAN)); then rm -rf -- "$BUILD_DIR"; fi
mkdir -p "$BUILD_DIR"
rm -f "$BUILD_DIR/build-manifest.json" "$BUILD_DIR/uvcvideo.ko"
python3 "$ROOT/scripts/build_manifest.py" begin --build-dir "$BUILD_DIR" --kernel-release "$KREL"
link() {
    local src="$1"
    [[ -f "$src" ]] || { echo "Missing source: $src" >&2; exit 1; }
    ln -sfn "$src" "$BUILD_DIR/$(basename "$src")"
}
for entry in "$BUILD_DIR"/v4l2-shared-*.[ch]; do
    [[ -L "$entry" ]] || continue
    [[ -e "$entry" ]] || rm -- "$entry"
done
V4L2_C="v4l2-dev.c v4l2-ioctl.c v4l2-device.c v4l2-fh.c v4l2-event.c
	v4l2-subdev.c v4l2-common.c v4l2-ctrls-core.c v4l2-ctrls-api.c
	v4l2-ctrls-request.c v4l2-ctrls-defs.c
	v4l2-compat-ioctl32.c v4l2-mc.c v4l2-spi.c v4l2-trace.c v4l2-i2c.c"
V4L2_H="v4l2-ctrls-priv.h v4l2-subdev-priv.h"
VB2_C="videobuf2-core.c frame_vector.c vb2-trace.c"

for f in ${V4L2_C} ${V4L2_H}; do link "${V4L2_SRC}/${f}"; done
for f in ${VB2_C};            do link "${VB2_SRC}/${f}";  done
link "${SHARED_V4L2_SRC}/v4l2-shared-adapter.c"
link "${SHARED_V4L2_SRC}/v4l2-shared-cadence.c"
link "${SHARED_V4L2_SRC}/v4l2-shared-cadence.h"
link "${SHARED_V4L2_SRC}/v4l2-shared-control.c"
link "${SHARED_V4L2_SRC}/v4l2-shared-control.h"
link "${SHARED_V4L2_SRC}/v4l2-shared-copy.c"
link "${SHARED_V4L2_SRC}/v4l2-shared-copy.h"
link "${SHARED_V4L2_SRC}/v4l2-shared-delivery.c"
link "${SHARED_V4L2_SRC}/v4l2-shared-delivery.h"
link "${SHARED_V4L2_SRC}/v4l2-shared-ghost.c"
link "${SHARED_V4L2_SRC}/v4l2-shared-ghost.h"
link "${SHARED_V4L2_SRC}/v4l2-shared-history.c"
link "${SHARED_V4L2_SRC}/v4l2-shared-history.h"
link "${SHARED_V4L2_SRC}/v4l2-shared-holder.c"
link "${SHARED_V4L2_SRC}/v4l2-shared-holder.h"
link "${SHARED_V4L2_SRC}/v4l2-shared-invariants.c"
link "${SHARED_V4L2_SRC}/v4l2-shared-invariants.h"
link "${SHARED_V4L2_SRC}/v4l2-shared-mapping.c"
link "${SHARED_V4L2_SRC}/v4l2-shared-mapping.h"
link "${SHARED_V4L2_SRC}/v4l2-shared-pool.c"
link "${SHARED_V4L2_SRC}/v4l2-shared-pool.h"
link "${SHARED_V4L2_SRC}/v4l2-shared-policy.c"
link "${SHARED_V4L2_SRC}/v4l2-shared-policy.h"
link "${SHARED_V4L2_SRC}/v4l2-shared-producer.c"
link "${SHARED_V4L2_SRC}/v4l2-shared-producer.h"
link "${SHARED_V4L2_SRC}/v4l2-shared-records.h"
link "${SHARED_V4L2_SRC}/v4l2-shared-semantics.c"
link "${SHARED_V4L2_SRC}/v4l2-shared-semantics.h"
link "${SHARED_V4L2_SRC}/v4l2-shared-stamp.c"
link "${SHARED_V4L2_SRC}/v4l2-shared-stamp.h"
link "${SHARED_V4L2_SRC}/v4l2-shared-user-buffer.c"
link "${SHARED_V4L2_SRC}/v4l2-shared-user-buffer.h"
link "${SHARED_V4L2_SRC}/v4l2-shared-window.c"
link "${SHARED_V4L2_SRC}/v4l2-shared-window.h"

# SharedV4L2 integration header that the distro linux-headers package does not
# ship.  Native V4L2/videobuf2 hook sites and the adapter use this same copy.
mkdir -p "${BUILD_DIR}/include/media"
ln -sfn "${SHARED_V4L2_INC}/media/v4l2-shared-adapter.h" \
	"${BUILD_DIR}/include/media/v4l2-shared-adapter.h"

# Tracepoint definitions live in the source tree, not in linux-headers.
if [ -d "${INC_SRC}/trace/events" ]; then
	mkdir -p "${BUILD_DIR}/include/trace/events"
	for f in "${INC_SRC}"/trace/events/*.h; do
		[ -e "${f}" ] && ln -sfn "${f}" \
			"${BUILD_DIR}/include/trace/events/$(basename "${f}")"
	done
fi
mkdir -p "${BUILD_DIR}/include/trace/events"
ln -sfn "${SHARED_V4L2_INC}/trace/events/v4l2_shared.h" \
	"${BUILD_DIR}/include/trace/events/v4l2_shared.h"

cat > "${BUILD_DIR}/Kbuild" <<'EOF'
# Rebuilt out-of-tree; object lists mirror the in-tree Makefiles.
ccflags-y += -I$(src)/include
ccflags-y += -I$(srctree)/drivers/media/dvb-frontends
ccflags-y += -I$(srctree)/drivers/media/tuners

obj-m += videodev.o
videodev-objs := v4l2-dev.o v4l2-ioctl.o v4l2-device.o v4l2-fh.o \
		 v4l2-event.o v4l2-subdev.o v4l2-common.o \
		 v4l2-ctrls-core.o v4l2-ctrls-api.o \
		 v4l2-ctrls-request.o v4l2-ctrls-defs.o \
		 v4l2-shared-adapter.o v4l2-shared-cadence.o \
		 v4l2-shared-control.o \
		 v4l2-shared-copy.o \
		 v4l2-shared-delivery.o \
		 v4l2-shared-ghost.o v4l2-shared-history.o \
		 v4l2-shared-holder.o \
		 v4l2-shared-invariants.o \
		 v4l2-shared-mapping.o \
		 v4l2-shared-pool.o \
		 v4l2-shared-policy.o \
		 v4l2-shared-producer.o \
		 v4l2-shared-semantics.o \
		 v4l2-shared-stamp.o \
		 v4l2-shared-user-buffer.o \
		 v4l2-shared-window.o \
		 v4l2-compat-ioctl32.o v4l2-mc.o v4l2-spi.o \
		 v4l2-trace.o v4l2-i2c.o

obj-m += videobuf2-common.o
videobuf2-common-objs := videobuf2-core.o frame_vector.o vb2-trace.o
EOF

make -C "$KBUILD" M="$BUILD_DIR" CC="$KCC" -j"$JOBS" modules
UVC_BUILD="$BUILD_DIR/uvc"
python3 "$ROOT/scripts/prepare_uvc.py" prepare \
    --source-root "$SRC_ROOT" --output-dir "$UVC_BUILD" > "$BUILD_DIR/uvc-staging.json"
make -C "$KBUILD" M="$UVC_BUILD" CC="$KCC" \
    KBUILD_EXTRA_SYMBOLS="$BUILD_DIR/Module.symvers" -j"$JOBS" modules
cp "$UVC_BUILD/uvcvideo.ko" "$BUILD_DIR/uvcvideo.ko"
python3 "$ROOT/scripts/build_manifest.py" finish --build-dir "$BUILD_DIR" --kernel-release "$KREL"
echo "Output: $BUILD_DIR"
