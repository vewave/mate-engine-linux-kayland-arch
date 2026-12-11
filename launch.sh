#!/usr/bin/env bash
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
binary="${MATEENGINE_BINARY:-$script_dir/MateEngineX.$(uname -m)}"
backend="${MATEENGINE_BACKEND:-wayland}"

if [[ ! -x "$binary" ]]; then
    printf 'MateEngine executable not found or not executable: %s\n' "$binary" >&2
    printf 'Set MATEENGINE_BINARY to the Unity Linux player executable.\n' >&2
    exit 1
fi

if [[ "$backend" != wayland ]]; then
    printf 'Mate Engine is native-Wayland-only; MATEENGINE_BACKEND must be wayland.\n' >&2
    exit 2
fi
if [[ "${XDG_SESSION_TYPE:-}" != wayland || -z "${WAYLAND_DISPLAY:-}" ]]; then
    printf 'Native Wayland requires an active Wayland session (XDG_SESSION_TYPE=wayland and WAYLAND_DISPLAY set).\n' >&2
    exit 1
fi

export MATEENGINE_BACKEND=wayland SDL_VIDEODRIVER=wayland GDK_BACKEND=wayland
# SDL otherwise declares the whole Wayland surface opaque even when Unity
# presents an alpha-capable buffer.
export SDL_VIDEO_EGL_ALLOW_TRANSPARENCY=1
# Hybrid-GPU boxes (NVIDIA dGPU + AMD iGPU): pin the Unity player to the NVIDIA
# dGPU so the RT it renders — and the dma-buf it exports — comes from the same
# GPU the presenter targets. Guarded so an externally-set value wins; a harmless
# no-op on non-NVIDIA systems.
export __NV_PRIME_RENDER_OFFLOAD="${__NV_PRIME_RENDER_OFFLOAD:-1}"
printf 'MateEngine backend request: native Wayland\n'

presenter="${MATEENGINE_PRESENTER_BINARY:-$(dirname -- "$binary")/matee-wayland-presenter}"
if [[ ! -x "$presenter" ]]; then
    presenter="$(command -v matee-wayland-presenter || true)"
fi
if [[ -z "$presenter" || ! -x "$presenter" ]]; then
    printf 'Native Wayland presenter not found beside the player or on PATH.\n' >&2
    printf 'Rebuild with ./build.sh, or set MATEENGINE_PRESENTER_BINARY.\n' >&2
    exit 1
fi

runtime_parent="${XDG_RUNTIME_DIR:-}"
if [[ -z "$runtime_parent" || ! -d "$runtime_parent" ]]; then
    printf 'XDG_RUNTIME_DIR is required for private presenter transport.\n' >&2
    exit 1
fi
transport_dir="$(mktemp -d "$runtime_parent/matee-presenter.XXXXXX")"
# dma-buf is the only display path, so the fd hand-off socket is always set up —
# no runtime flag. The socket lives inside transport_dir, so
# the existing cleanup trap removes it with everything else. MATEENGINE_DMABUF_SOCKET
# is exported for the Unity plugin so it knows where to connect.
dmabuf_socket="$transport_dir/dmabuf.sock"
dmabuf_args=(--socket "$dmabuf_socket")
export MATEENGINE_DMABUF_SOCKET="$dmabuf_socket"
printf 'MateEngine dma-buf socket transport: %s\n' "$dmabuf_socket"
presenter_pid=""
player_pid=""
cleanup() {
    trap - EXIT INT TERM
    if [[ -n "$presenter_pid" ]]; then kill "$presenter_pid" 2>/dev/null || true; fi
    if [[ -n "$player_pid" ]]; then kill "$player_pid" 2>/dev/null || true; fi
    rm -rf -- "$transport_dir"
}
trap cleanup EXIT INT TERM

env -u DISPLAY QT_QPA_PLATFORM=wayland "$presenter" \
    "${dmabuf_args[@]}" &
presenter_pid=$!
export MATEENGINE_PRESENTER_PID="$presenter_pid"
# Transparency relies on SDL's EGL alpha path, so request OpenGL Core unless
# the caller chose a graphics API; Unity would otherwise default to Vulkan and
# present an opaque window.
graphics_args=(-force-glcore)
for arg in "$@"; do
    case "$arg" in
        -force-glcore*|-force-vulkan|-force-gles*|-force-opengl) graphics_args=() ;;
    esac
done
"$binary" -force-wayland "${graphics_args[@]}" "$@" &
player_pid=$!
if wait "$player_pid"; then status=0; else status=$?; fi
player_pid=""
exit "$status"
