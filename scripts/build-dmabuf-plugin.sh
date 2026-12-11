#!/usr/bin/env bash
# Build the dma-buf export plugin for Linux x86_64 and install it into the Unity
# project so the player build bundles it. Mirrors the header discovery in
# scripts/build-file-browser.sh.
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
project_dir="$(cd -- "$script_dir/.." && pwd)"
source_dir="$project_dir/Plugins/MateeDmabuf"
destination="$project_dir/Assets/MATE ENGINE - Scripts/APIs/Plugins/Linux/x86_64/libmatee_dmabuf.so"

# Find the Unity Editor's PluginAPI header directory without hardcoding it.
plugin_api=""
if [ -n "${UNITY_PLUGIN_API_DIR:-}" ] && [ -d "${UNITY_PLUGIN_API_DIR}" ]; then
    plugin_api="$UNITY_PLUGIN_API_DIR"
else
    candidates=()
    if [ -n "${UNITY_EDITOR_PATH:-}" ]; then
        candidates+=("$(dirname -- "$(dirname -- "$UNITY_EDITOR_PATH")")/PluginAPI")
    fi
    candidates+=("$HOME/Unity/Hub/Editor/6000.2.6f2/Editor/Data/PluginAPI")
    for c in "${candidates[@]}"; do
        if [ -f "$c/IUnityGraphics.h" ]; then plugin_api="$c"; break; fi
    done
fi
if [ -z "$plugin_api" ]; then
    printf 'error: could not locate Unity PluginAPI headers (IUnityGraphics.h).\n' >&2
    printf '       set UNITY_PLUGIN_API_DIR or UNITY_EDITOR_PATH.\n' >&2
    exit 1
fi

gcc -Wall -Wextra -O2 -fPIC -shared \
    -I"$plugin_api" \
    -I"$project_dir/Native/WaylandPresenter" \
    -o "$destination" \
    "$source_dir/matee_dmabuf.c" \
    -lEGL -lGLESv2 -lpthread
printf 'Installed dma-buf export plugin to %s (headers from %s)\n' "$destination" "$plugin_api"