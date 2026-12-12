# Mate Engine native Wayland usage

This fork runs Mate Engine on KDE Plasma 6 as a native Wayland application. It
does not support X11 or XWayland. The Unity player renders the scene, and the
packaged `matee-wayland-presenter` displays those frames in a transparent
layer-shell surface. The presenter also sends pointer buttons, wheel movement,
and pointer position back to Unity.

## Requirements

- Arch Linux (or a derivative) running KDE Plasma 6 in a Wayland session
- The packages from `./scripts/install-arch-deps.sh` and the pinned Unity
  Editor from `./scripts/install-unity-editor.sh`
- For the Unity Editor GUI only: a Unity account with a Unity Personal or other
  suitable license activated for Unity `6000.2.6f2`. `build.sh` needs no
  account or license.

Check the session before launching:

```sh
printf 'session=%s wayland=%s display=%s\n' \
  "$XDG_SESSION_TYPE" "${WAYLAND_DISPLAY:-unset}" "${DISPLAY:-unset}"
```

`XDG_SESSION_TYPE` must be `wayland`, and `WAYLAND_DISPLAY` must be set.

## Build a player

From a graphical session, install the dependencies once and build to a local
output directory:

```sh
./scripts/install-arch-deps.sh
./scripts/install-unity-editor.sh
./build.sh ./Build
```

`install-unity-editor.sh` downloads the pinned Unity Editor (about 4 GiB),
verifies its SHA-256 checksum, and installs it to
`~/.local/share/mate-engine/unity/6000.2.6f2`. Set `MATEENGINE_UNITY_ROOT` to
install somewhere else. `build.sh` looks for the Editor in `UNITY_EDITOR_PATH`,
then `unity` on `PATH`, then that install location, then Unity Hub's default
`~/Unity/Hub/Editor/6000.2.6f2`. `build.sh` builds the reviewed StandaloneFileBrowser plugin, runs
Unity in batch mode, builds the native presenter, and places the presenter next
to `Build/MateEngineX.x86_64`. Batch mode needs no Unity account, Unity Hub, or
license activation.

To rebuild, run `./build.sh ./Build` again. It overwrites the player in place
and reuses the `Library/` cache. Re-export any portable copy afterwards.

`build.sh` runs Unity in batch mode with a graphics device. Building with
`-nographics`, or without GPU access, produces player data that renders a
broken splash screen, so a display and a working GPU are required for builds
you publish. Unity uses the host's GPU drivers directly: `mesa` with
`vulkan-radeon` or `vulkan-intel` for AMD and Intel, or `nvidia-utils` for
NVIDIA. `build.sh` prints a warning when the Unity log shows
that no GPU was available (`NullGfxDevice`). On a machine without one,
`MATEENGINE_BUILD_HEADLESS=1` restores the `-nographics` build for quick
iteration; `build.sh` then prints a warning, and the result should not be
published.

LLMUnity downloads its LlamaLib runtime into `Assets/StreamingAssets` on
every Editor start unless it finds its completion marker, and its own pre-build
step removes that marker. `build.sh` runs `scripts/prepare-llamalib.sh` to
restore the marker when the Linux libraries are already present, so builds stay
offline and bundle only the Linux libraries. The first build on a fresh
checkout still downloads LlamaLib; if `build.sh` then warns that the player
bundles non-Linux files, run it again.

To build from the Unity Editor GUI instead, first sign in and activate a license
in Unity Hub (AUR package `unityhub`), which the Editor requires, then build the
plugin and open the project:

```sh
./scripts/build-file-browser.sh
./scripts/prepare-llamalib.sh
~/.local/share/mate-engine/unity/6000.2.6f2/Editor/Unity -projectPath "$PWD"
```

Choose **MateEngine > Build Linux Player...** and select `Build`. The menu uses
the same scene and build options as `build.sh`. Then package the presenter:

```sh
./scripts/package-build.sh ./Build
```

To prepare a copyable player directory for another machine, run:

```sh
./scripts/export-portable.sh ./Build ./MateEngine-portable
```

The output directory must not already exist. The command copies the Unity
player, its data, its launcher, and the presenter. Run
`env -u DISPLAY ./launch.sh` from inside the exported directory. This remains
an x86-64 Linux build for KDE Plasma 6 native Wayland, not a universal Linux
binary: the presenter links against the host Qt 6, so the destination needs
`qt6-base`, `qt6-wayland`, and `layer-shell-qt`, plus graphics drivers, audio
and GTK libraries, and compatible host libraries for Unity's native plugins. The exporter intentionally
omits local logs and debug output. Test the exported directory on the target
machine before distribution; that cross-system launch is not yet validated.

Rebuild the player after updating the export integration. The launcher passes
the presenter's process ID to the KWin observer so bundled presenters with an
empty window class are excluded from sitting targets and occlusion checks.
Always start exported players through `launch.sh` to supply that identity.

Useful build controls:

```sh
# Use more Unity workers on a machine with enough memory.
MATEENGINE_JOB_WORKER_COUNT=8 ./build.sh ./Build

# Use an explicitly installed matching Unity Editor.
UNITY_EDITOR_PATH=/absolute/path/to/Unity ./build.sh ./Build

# Build without a graphics device (broken splash screen; don't publish).
MATEENGINE_BUILD_HEADLESS=1 ./build.sh ./Build

# Put the Unity batch-build log somewhere else.
MATEENGINE_BUILD_LOG=/tmp/matee-build.log ./build.sh ./Build
```

The default worker count is four to avoid exhausting memory during shader-heavy
imports. The main build log is `Library/Logs/cli-build.log` unless overridden.

To build only a native component while developing:

```sh
./scripts/build-file-browser.sh
./scripts/build-wayland-presenter.sh
```

## Run the built player

Run through the launcher from the build directory:

```sh
cd Build
env -u DISPLAY ./launch.sh
```

If `launch.sh` is being run from the repository instead, point it at the player:

```sh
env -u DISPLAY \
  MATEENGINE_BINARY="$PWD/Build/MateEngineX.x86_64" \
  MATEENGINE_PRESENTER_BINARY="$PWD/Build/matee-wayland-presenter" \
  ./launch.sh
```

The launcher creates a private transport directory under `XDG_RUNTIME_DIR`,
starts the presenter with Qt's Wayland backend, and starts Unity with
`-force-wayland`. It also enables SDL's alpha-buffer transparency hint and
requests OpenGL Core (`-force-glcore`), because that hint only applies to EGL;
under Vulkan the window is opaque. Passing your own `-force-vulkan`,
`-force-glcore`, or `-force-gles*` argument overrides that default. The
temporary transport is removed when the player exits.

The presenter targets 60 captured frames per second by default. Lower values
reduce capture and memory-bandwidth cost if a particular GPU cannot sustain
that rate:

```sh
MATEENGINE_PRESENTER_FPS=30 env -u DISPLAY ./launch.sh
MATEENGINE_PRESENTER_FPS=20 env -u DISPLAY ./launch.sh
```

This setting controls Unity-to-presenter capture, not Mate Engine's in-app FPS
limit. Values from 1 through 60 are accepted.

The Unity player exports each captured frame as a DMA-BUF from the render thread
via `libmatee_dmabuf.so`. The presenter imports each fd
on its own GL context and draws it as a fullscreen quad at native physical resolution
(1:1 texel mapping), and paces Unity's capture with a release-back notice so frames are
never produced faster than the presenter consumes them. This is now unconditional —
dma-buf is the only display source. The player log records the first export and then
a summary every 60 frames:

```sh
rg 'matee-dmabuf' ~/.config/unity3d/Shinymoon/MateEngineX/Player.log
```

The avatar's input mask also travels over the same socket as a distinct typed `MASK`
message. Its production is decoupled from the display capture pacing: the
mask runs on its own 15 Hz clock and its own async readback, so it stays fresh while the
display animates and the radial menu remains clickable. Two optional gates tune it:

- `MATEENGINE_MASK_DIAG=1` logs the mask send rate on the Unity side (player
  log) and the mask arrival rate on the presenter side (its stderr), so you can
  confirm the mask is flowing at ~15 Hz on both ends.
- `MATEENGINE_MASK_DOWNSCALE=N` blits the captured frame into an N-times-
  smaller RGBA32 render target on the GPU and reads that back, so the
  GPU→CPU transfer shrinks by N². Default `4` = 1/16 the mask pixels; set
  `1` for full resolution (no blit). The mask
  message carries its own width/height, so the presenter's mapping is generic.
  N=4 was measured to have no CPU effect and no visible change at the mask
  edges, so it is the shipped default; an invalid value falls back to `1`.

Extra Unity player arguments can be appended to the launcher command. For
example, save a dedicated log while testing:

```sh
env -u DISPLAY ./launch.sh -logFile "$PWD/Player.log"
```

Confirm native Wayland in the log:

```sh
rg 'Selected window backend|Wayland presenter capture|GfxDevice' Player.log
```

The expected backend line contains `Selected window backend: wayland`. The
presenter capture line records the graphics API, capture rate, and whether the
frame transport needs a vertical flip.

## Controls

- Right-click the model to open its radial settings menu.
- Left-click and drag the model to move it.
- Scroll over the model to change its scale.
- Use the tray/status-notifier menu for lifecycle and window actions.

Hair, skirts, and other spring-bone accessories hang down under the gravity
shipped in the VRM model itself (models with no gravity stay gravity-free), and
dragging the window adds a short inertia impulse on top of that.

## Run only the presenter test

The presenter can show its built-in translucent test shape without Unity:

```sh
./scripts/build-wayland-presenter.sh
env -u DISPLAY QT_QPA_PLATFORM=wayland ./Native/WaylandPresenter/build/matee-wayland-presenter
```

For protocol diagnostics:

```sh
env -u DISPLAY WAYLAND_DEBUG=client QT_QPA_PLATFORM=wayland \
  ./Native/WaylandPresenter/build/matee-wayland-presenter 2>wayland-presenter.log
rg 'get_layer_surface|set_input_region' wayland-presenter.log
```

## Development and troubleshooting

Run the pinned Unity Editor with
`~/.local/share/mate-engine/unity/6000.2.6f2/Editor/Unity -projectPath "$PWD"`.
Unity Hub (AUR package `unityhub`) is used for sign-in and license activation,
not for selecting a different Editor version. If the Editor fails to start with
a missing `libxml2.so.2`, install `libxml2-legacy` (included in
`install-arch-deps.sh`).

If the splash screen is broken, the player was probably built without a
graphics device (`-nographics`, `MATEENGINE_BUILD_HEADLESS=1`, or missing GPU
drivers). Check the build output for the GPU warning, then rebuild from a
graphical session with plain `./build.sh`.

If the model is upside down, retain `Player.log` and check the logged graphics
API and vertical-flip decision. If animation is choppy, compare the default 60
FPS with `MATEENGINE_PRESENTER_FPS=30` while recording the GPU, driver, monitor
layout, scale factor, and resolution. Frame transport is zero-copy dma-buf (no
GPU readback for the display); the input mask uses its own asynchronous GPU
readback on a fixed 15 Hz clock.

For stutter only while dragging, enable the opt-in timing counters and drag for
at least three seconds:

```sh
MATEENGINE_DRAG_DIAGNOSTICS=1 env -u DISPLAY ./launch.sh \
  -logFile "$PWD/Player.log" 2>presenter-drag.log
rg 'Wayland drag|KWin native drag|Matee drag presenter' Player.log presenter-drag.log
```

The Unity line reports frames slower than 33 ms, the KWin line reports move
requests and scripting latency, and the presenter line reports consumed frames,
position changes, and its longest frame gap. These logs distinguish a Unity
frame stall from lag in moving or displaying the presenter. During a working
native drag, KWin should no longer receive one move request per position
change; it should receive a single source-window move at release. A warning
about the cursor stream means the older per-move path was used instead. Keep
logs local and share only the relevant lines.

For a useful issue report, include the Git revision, exact launch command,
Plasma and KWin versions, graphics API and renderer, monitor layout and scaling,
the three display environment variables shown above, and the relevant Unity and
presenter logs. Multi-monitor, fractional-scaling, HDR, and physical-GPU results
must be reported as tested on the actual configuration rather than inferred from
a different setup.
# Portable file-browser dependencies

Build with `MATEENGINE_PORTABLE_PLUGIN=1 ./build.sh <output>` before portable
export. This mode makes sure the embedded file dialog uses
`/lib64/ld-linux-x86-64.so.2` and removes any RPATHs from both the dialog and
its plugin. The destination must provide glibc at least as new as the build
machine's, GTK 3, and its shared-library dependencies. This mode
changes only the built native plugin; it does not change host settings.
