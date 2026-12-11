# Native Wayland presenter

This is the native KDE Wayland presentation foundation for Mate Engine. It owns
a `zwlr_layer_shell_v1` overlay surface with an alpha channel and an independent
input region. It intentionally reserves no panel/work area. An exclusive zone
of -1 positions against the whole output, including panel space, without
reserving space. Keyboard focus is
requested on demand only while Avatar Controls is open.

This is the project's default and only supported presentation backend. The
integrated player/presenter path completed its first native Wayland milestone: RGBA transport, alpha-derived
click-through, pointer and wheel input, dragging, scaling, position and topmost
propagation, clean exit, and failure recovery were validated on KDE Plasma 6.
The sitting integration uses KWin desktop snapshots and explicit output binding.
The user has accepted sitting and detection, fractional scaling, and expected
performance / parity on their KDE native Wayland setup. See
[validation](VALIDATION.md) for the acceptance scope, automated checks, and
interactive regression matrix.

Without arguments (and without `--socket`) the window stays transparent: there
is no demo fallback, dma-buf is the only display source. In production mode
(`--socket PATH`) the Unity player exports each frame as an EGL dma-buf and
sends the fd plus a 232-byte control meta (placement, flags, output) over the
socket, which the listener applies and uses to import the frame. An alpha mask
supplied over the same socket derives the input region; each logical input cell
is accepted only when the median alpha of its covered source pixels is at least
8/255, so scaling cannot turn a masked area into a click target. Topmost uses
the layer-shell overlay layer; disabling it uses the bottom layer so ordinary
application windows can cover Matee.

Input state — pointer position, scroll totals, lossless per-button transition
counters, and a bounded Unicode text-event ring — is published over the dma-buf
socket when `--socket` is set, so there is no per-event file write.
There is no file-based input path: the legacy `--input-file` fallback was removed
once the socket became the only input sink. Unity installs the pointer source
through `BaseInput.inputOverride` and delivers text to focused Avatar Controls
fields. A 250 ms heartbeat lets the Unity bridge restore its source window if the
presenter stops.

Build it against the system Qt 6 (`qt6-base`, `qt6-wayland`, and
`layer-shell-qt` on Arch) from the repository root, then run it:

```sh
./scripts/build-wayland-presenter.sh
env -u DISPLAY QT_QPA_PLATFORM=wayland ./Native/WaylandPresenter/build/matee-wayland-presenter
```

To serve a player started with the dma-buf socket environment variable:

```sh
env -u DISPLAY QT_QPA_PLATFORM=wayland ./Native/WaylandPresenter/build/matee-wayland-presenter \
  --socket "$XDG_RUNTIME_DIR/matee-presenter.dmabuf.sock"
```

With `WAYLAND_DEBUG=client`, a successful run includes
`zwlr_layer_shell_v1.get_layer_surface` and `wl_surface.set_input_region`.

## Dma-buf socket transport

With `--socket PATH` the presenter additionally accepts dma-buf frames from the
Unity player over a Unix `SOCK_SEQPACKET` socket. The Unity-side plugin
(`Plugins/MateeDmabuf`) exports each render target as an EGL dma-buf and hands
the fds to the listener with `SCM_RIGHTS` plus the shared 232-byte metadata
payload from `DmabufProtocol.h`. The listener first *validates* each frame by
importing it as an EGLImage on its own offscreen context, which is explicitly
pinned to the NVIDIA dGPU (`ensureEglContext`); the display window then imports
it for real on Qt's EGL context. Qt's context is not hard-pinned — on a hybrid
machine the Wayland-platform EGL dispatch already resolves it to the NVIDIA
dGPU, and the presenter logs `GL_VENDOR` at init as a runtime guard — so no
risky `__EGL_VENDOR_LIBRARY_FILENAMES` pin is shipped (that env var breaks EGL
display creation here). The listener then releases the fd into a bounded
triple-buffer ring (`DmabufReleaseRing.h`, drop-oldest) so in-flight fds never
pile up.

The imported texture is drawn as a premultiplied-alpha GL quad covering
the whole framebuffer, with the viewport scaled by `devicePixelRatioF()`.
Note the capture render target is created at the player's *windowed* size
(`Screen.width x Screen.height`, which Unity reports in logical pixels), so
under fractional scaling the frame is upscaled by the scale factor rather than
mapped 1:1 — e.g. at KDE Scale 1.25 a 1536x1052 RT is drawn across 1920x1315
physical pixels. The Unity-side `WaylandFrameBridge` logs `Screen` vs
`Display.main` native resolution at startup so this is observable in
`Player.log`. After each
successful import+draw the presenter sends an 8-byte release notice back to the
plugin (`sendReleaseBack`); the Unity-side capture coroutine skips producing a
new frame while the previous one is still busy (timeout fallback: 4x the capture
interval, so a lost notice never stalls the pet). The plugin tracks this with
`GetLastReleasedSeq()`/`GetExportCount()` exports.

Control data (placement/flags/output) rides the dma-buf meta — there is no frame
file. The socket is provisioned by `launch.sh` inside the per-run transport
directory (unconditionally); the plugin reconnects automatically if the listener
is not up yet or the connection breaks.

## Window sitting

Enable **window sitting** in the existing settings. Hold a drag for at least one
second and bring the pet's hip probe near an exposed window or panel top edge.
The pet follows movement and resizing, and can slide along the edge or be dragged
off. Fullscreen/maximized application windows, popups, and desktop surfaces are
not seats. Panel top edges need enough room above them for the sitting pose.

Higher windows mask the seated pet using rectangular frame bounds. Attachment
survives overlap; close, minimize, panel auto-hide, switching away from the target's
desktop/activity, and invalid desktop state detach in place. Reappearance does not
automatically reattach. While seated, the presenter temporarily uses the overlay
layer even if always-on-top is disabled, then restores the saved preference.
Window translucency, rounded corners, shadows, and compositor animations are not
pixel-accurate occluders. The presenter migrates between outputs; content extending
beyond the selected output is clipped by the compositor. During a held drag,
the old surface stays mapped to receive the button release while a new surface
displays the pet on the destination output.

The KWin observer is loaded for the player session, uses public scripting
properties, and is unloaded on exit. Snapshots contain geometry and classification,
not window titles. Missing `hidden` or `maximizeMode` capability disables sitting
with a warning while preserving native presentation. Snapshot expiry detaches the
pet and starts observer recovery; no global settings or XWayland fallback are used.

## Transport contract

Rebuild the player and presenter together; the shared protocol lives in
`DmabufProtocol.h` and is pinned by the `presenter-protocol` test suite.
Unknown magics, versions, and message types are rejected, not misrouted. The
socket carries two message kinds, sniffed by magic:

- `FRAME` — the 232-byte control meta (magic `MATEEDMB`, version 1: pixel
  dimensions, fourcc, modifier, per-plane strides/offsets, logical rectangle,
  flags, sequence number, output name and origin) plus the frame's plane fds
  via `SCM_RIGHTS`. Control data (placement, flags, output) rides this meta;
  there is no frame file.
- `MASK` — pure alpha data: a `{width, height, flip, format}` header plus
  `width*height` Alpha8 bytes, no fds. It is produced on Unity's own 15 Hz
  clock, independent of display capture pacing.

Flags are topmost (1), vertical flip (2), keyboard capture (4), and seated (8).
The presenter applies control data on arrival, maps pointer input back to frame
pixels using the meta's dimensions, and recreates the layer surface when
changing outputs outside a held drag, applying margins relative to that output's
origin. The input region is derived from the socket mask (`maskRegion()`,
median-alpha rule); mask updates are throttled to 15 Hz except while seated or
when placement/output changes. After two seconds without control data, the
presenter hides and stops its heartbeat so Unity can restore its source
surface.
