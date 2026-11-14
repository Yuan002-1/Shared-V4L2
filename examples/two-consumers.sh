#!/usr/bin/env bash
set -euo pipefail

usage() {
    cat <<'EOF'
Usage: examples/two-consumers.sh [options]

Run two concurrent v4l2-ctl MMAP consumers on the same capture node.
Frames go to /dev/null.

Options:
  --device PATH    Capture node (default: /dev/video0)
  --width N        Requested width (default: 640)
  --height N       Requested height (default: 480)
  --fps N          Requested frames/second, decimal allowed (default: 30)
  --format FOURCC  Requested four-character pixel format (default: YUYV)
  --count N        Frames per consumer (default: 120)
  --buffers N      MMAP buffers requested per consumer (default: 4)
  --timeout N      Maximum seconds per consumer (default: 30)
  --dry-run        Print commands without checking or opening the device
  -h, --help       Show this help

Choose the attached node reported by scripts/status.sh and a camera-supported
mode. Build and load the modules separately before running this example.
EOF
}

die() { printf 'Error: %s\n' "$*" >&2; exit 2; }
need_value() { [[ $# -ge 2 && -n $2 ]] || die "$1 requires a value"; }

device=/dev/video0
width=640
height=480
fps=30
format=YUYV
count=120
buffers=4
deadline=30
dry_run=0

while (($#)); do
    case "$1" in
        --device) need_value "$@"; device=$2; shift 2 ;;
        --width) need_value "$@"; width=$2; shift 2 ;;
        --height) need_value "$@"; height=$2; shift 2 ;;
        --fps) need_value "$@"; fps=$2; shift 2 ;;
        --format) need_value "$@"; format=$2; shift 2 ;;
        --count) need_value "$@"; count=$2; shift 2 ;;
        --buffers) need_value "$@"; buffers=$2; shift 2 ;;
        --timeout) need_value "$@"; deadline=$2; shift 2 ;;
        --dry-run) dry_run=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) die "unknown option: $1 (use --help)" ;;
    esac
done

for name in width height count buffers deadline; do
    [[ ${!name} =~ ^[1-9][0-9]*$ ]] || die "$name must be a positive integer"
done
[[ $fps =~ ^[0-9]+([.][0-9]+)?$ && $fps =~ [1-9] ]] || die 'fps must be positive'
[[ $format =~ ^[A-Za-z0-9]{4}$ ]] || die 'format must be a four-character pixel format, e.g. YUYV or MJPG'

command=(timeout --signal=TERM --kill-after=3s "${deadline}s"
    v4l2-ctl "--device=$device"
    "--set-fmt-video=width=$width,height=$height,pixelformat=$format"
    "--set-parm=$fps" "--stream-mmap=$buffers" --stream-poll
    "--stream-count=$count" --stream-to=/dev/null)

if ((dry_run)); then
    for consumer in 1 2; do
        printf 'Consumer %s:' "$consumer"
        printf ' %q' "${command[@]}"
        printf '\n'
    done
    exit 0
fi

command -v v4l2-ctl >/dev/null || die 'v4l2-ctl is required (install v4l-utils)'
command -v timeout >/dev/null || die 'GNU timeout is required'
[[ -c $device ]] || die "capture node is not a character device: $device"
[[ -r $device && -w $device ]] || die "read/write access is required: $device"

parameter_dir=/sys/module/videodev/parameters
[[ -r $parameter_dir/adapter_attached_video_nr ]] || die 'Shared V4L2 is not loaded; see scripts/status.sh'
IFS= read -r attached_nr < "$parameter_dir/adapter_attached_video_nr"
[[ $attached_nr =~ ^[0-9]+$ ]] || die 'the adapter has no attached capture node'
[[ $device -ef /dev/video$attached_nr ]] || die "the attached capture node is /dev/video$attached_nr"
IFS= read -r bypass < "$parameter_dir/adapter_bypass"
[[ $bypass == N || $bypass == 0 ]] || die 'adapter bypass is enabled'

pids=()
cleanup() {
    local pid
    for pid in "${pids[@]}"; do
        kill -TERM "$pid" 2>/dev/null || true
    done
    for pid in "${pids[@]}"; do
        wait "$pid" 2>/dev/null || true
    done
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

printf 'Starting two consumers on %s; each requests %s frames. Payloads are discarded.\n' "$device" "$count"
"${command[@]}" &
pids+=("$!")
"${command[@]}" &
pids+=("$!")

result=0
for index in 0 1; do
    status=0
    wait "${pids[$index]}" || status=$?
    unset 'pids[index]'
    printf 'Consumer %s exit status: %s\n' "$((index + 1))" "$status"
    if ((status != 0)); then result=1; fi
done
pids=()
if ((result)); then
    printf 'Capture did not complete for both consumers (timeout status is 124).\n' >&2
else
    printf 'Both consumers completed.\n'
fi
exit "$result"
