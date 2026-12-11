# Window sitting validation

Run from the repository root. Unity Editor 6000.2.6f2 and the Arch packages from
`scripts/install-arch-deps.sh` are required for the player checks. Do not change global display or
compositor settings automatically to satisfy this matrix.

## Automated checks

Set `UNITY_EDITOR_PATH` to the Editor, for example
`~/.local/share/mate-engine/unity/6000.2.6f2/Editor/Unity` after
`scripts/install-unity-editor.sh`.

```sh
node tests/desktop-observer.test.cjs
"$UNITY_EDITOR_PATH" -batchmode -quit -nographics -projectPath "$PWD" \
  -job-worker-count 4 -logFile /tmp/matee-sitting-tests.log \
  -executeMethod WaylandSittingTests.Run
"$UNITY_EDITOR_PATH" -batchmode -quit -nographics -projectPath "$PWD" \
  -job-worker-count 4 -logFile /tmp/matee-sitting-handler-tests.log \
  -executeMethod WaylandSittingTests.RunHandler
cmake -S Native/WaylandPresenter -B /tmp/matee-presenter-tests -DBUILD_TESTING=ON && cmake --build /tmp/matee-presenter-tests -j4 && ctest --test-dir /tmp/matee-presenter-tests --output-on-failure
./build.sh build
```

The observer test exercises events, visibility, panel auto-hide, desktop/activity
membership, stacking, and capability loss. The Unity check covers immutable
snapshots, stable IDs, removed handles, seat eligibility, malformed input, and
fractional geometry. The handler regression replays geometry from a sitting transition that moved the
hip outside the snap band with a stationary cursor, verifies held dragging preserves
seat alignment, and checks incremental sliding and intentional drag-away. The native test verifies protocol rejection and conservative
input masks under scaling and vertical flipping.

An optional live test uses Python with dbus-python and PyGObject
(`python-dbus` and `python-gobject` on Arch). It briefly displays a test
rectangle on each attached output, checks KWin geometry and layer state, and
checks that stale frames stop the heartbeat. It loads and unloads its own
read-only KWin observer and leaves diagnostic evidence in a unique `/tmp` folder.
If KWin has an occupied script object path, the test retains that attempt and
tries the next script ID, matching the player's startup recovery.
It does not test the animated pet's seat alignment.

```sh
python3 tests/wayland-presenter-live.py ./build/matee-wayland-presenter
```

## Dma-buf export gate

The dma-buf socket transport passed its end-to-end live gate on 2026-12-09
(commit `a79229d` + docs): the player sent its first frame over the Unix socket
(`first frame sent to presenter socket ... seq=1`), the presenter connected,
created its offscreen EGL context on the NVIDIA dGPU, and imported 27 sampled
frames (frame=1..1620) with valid metadata; the presenter's fd count stayed
stable (44/44/44) proving the release ring bounds in-flight fds; there were zero
errors and both processes shut down cleanly.

```sh
# Reproduce the gate from Build/:
./launch.sh   # expect: socket provisioned, plugin "first frame sent",
              # presenter "dmabuf import: frame=N" lines, stable fd count (no leak)
```

## Dma-buf GL rendering gate

The GL-render path passed its end-to-end live gate on 2026-12-09
(commits `7878b7f`, `1671547`, `d0021bc`, `a550d67`): the player exported frames
to the presenter socket (`first frame sent ... seq=1 planes=1`), the presenter
initialized its GL context on the NVIDIA dGPU (`vendor=NVIDIA Corporation`),
connected the Unity client, and imported frames continuously (frame=240..660,
planes=1, fourcc=0x34324241, modifier=0x300000000e08014) while drawing them as
GL quads; the pet was visible on screen (screenshot shows the avatar's distinct
colors against the desktop); fd counts stayed stable across samples (player
85→82→82, presenter 50), proving the release ring and release-back pacing bound
in-flight fds; player CPU was ~41% of one core. Framerate met the "≥ baseline"
criterion: the transport produced at the same rate (timestamped import counts
showed 20 fps — the ~20 fps ceiling is the Unity player's own render rate, not a
transport limit; `DefaultCaptureRate` is 60). The viewport is scaled by
`devicePixelRatioF()` so the frame maps 1:1 to physical pixels.

```sh
# Reproduce the gate from Build/:
./launch.sh   # expect: GL backend on NVIDIA, "dmabuf import: frame=N" lines,
              # pet visible, stable fd count
```

## Socket input mask

The presenter also receives the avatar's input mask as a separate typed `MASK`
message on the same DMA-BUF socket. The mask is produced on its own 15 Hz clock
and its own async readback, decoupled from display capture pacing, so it
stays fresh while the display animates and the radial menu stays clickable. The
mask is eroded by `cellCoveredMedian()` (median alpha per logical cell,
threshold `AlphaOpaqueThreshold = 8/255`) and applied on arrival.

Fast, headless checks that do **not** need Unity or a display:

```sh
cmake -S Native/WaylandPresenter -B /tmp/matee-presenter-tests -DBUILD_TESTING=ON
cmake --build /tmp/matee-presenter-tests -j4
ctest --test-dir /tmp/matee-presenter-tests --output-on-failure
```

`presenter-protocol` pins the mask transport contract:

- `cellCoveredMedian()` — strict-majority coverage; the exact 50/50 tie at the
  threshold resolves to **not** covered (conservative), pinned explicitly.
- `maskRegion()` — mask→logical-cell mapping (including a mask coarser than the
  logical grid, which `MATEENGINE_MASK_DOWNSCALE` relies on), y-flip, fully
  transparent masks, wrong-format rejection, and the majority-vs-tie boundary.

Live behaviour check (needs a graphical session and the player): run the player
with `MATEENGINE_MASK_DIAG=1 env -u DISPLAY ./launch.sh` and confirm the
Unity-side log reports a mask send rate near 15 Hz and the presenter reports a
matching arrival rate with a continuous, gap-free sequence number. Then click
through the radial menu's Settings option (which does not overlap the avatar) and
confirm it opens — the regression this transport fixes.

## Pacing and buffering

The pacing goals are met by the shipped stack, verified rather than rewritten:

- Qt 6.12.1's wayland backend already gates commits on `wl_surface.frame`
  (WAYLAND_DEBUG trace: 477/479 pet-surface commits immediately follow a frame
  callback; steady-state commit intervals snap to the 120 Hz presentation grid
  within 0.1 ms). No commit-gating code is needed.
- The stale-hide watchdog (`poll()`) costs 0.00-0.50% idle CPU (two 2 s
  samples of the real presenter PID). Follow-up (2026-12-11, commit
  `5cd393c`): its interval was raised 8 ms -> 700 ms — the check only needs
  granularity far coarser than the 2 s threshold, so a slower tick cuts
  wakeups with no measurable CPU change; the hide now fires 2.0-2.7 s after
  the last frame.

Triple-buffer verification passed on 2026-12-10 (60 s bounded run of the
committed build, `MATEENGINE_DRAG_DIAGNOSTICS=1 timeout --signal=TERM 60s env -u
DISPLAY ./launch.sh`): the presenter's fd count stayed at 41 across four samples
spanning ~32 s and the player's at 86→85 (bounded in-flight fds, no leak); the
import counter advanced monotonically frame=1→2580 in exact 60-frame samples
(no duplicate or dropped seqs — the release ring rejects in-flight seqs, pinned
by `presenter-ring`); zero stalls, stale hides, errors, or warnings.

```sh
# Reproduce from Build/ (self-cleans via the timeout + launch.sh trap):
MATEENGINE_DRAG_DIAGNOSTICS=1 timeout --signal=TERM 60s env -u DISPLAY ./launch.sh
# Expect: "dmabuf import: frame=N" lines at exact 60-frame intervals,
# monotonic to the end; stable fd counts (sample /proc/<pid>/fd during the run).
```

The live gate (drag, seated, handoff while dragging the pet) is
interactive and user-driven; see the acceptance matrix below.

## Interactive acceptance

Launch the packaged player from `build/`:

```sh
env -u DISPLAY ./launch.sh -logFile "$PWD/Player.log"
```

Record the commit/build, command, session type, Wayland display, DISPLAY presence,
KWin version, output geometry/scales, Unity graphics backend, and the Unity log
line `Selected window backend: wayland`. Startup should also report
`KWin desktop observer ready` and the presenter handoff. Do not publish unrelated
environment variables, private application titles, or personal settings.

| Scenario | Required result |
| --- | --- |
| Drag held less than one second | No new seat attachment |
| Exposed application top edge | Snap, release, and stable sitting alignment |
| Drag along edge / away | Slide / detach without fighting cursor movement |
| Move and resize supporting window | Follow position and horizontal seat fraction |
| Overlap with dialog or application | Stay attached; covered pixels are invisible and click-through |
| Close, minimize, maximize, fullscreen | Detach in place; no automatic reattachment |
| Visible floating or edge panel | Sit on its top edge if there is room above |
| Panel auto-hide | Detach; never force panel visibility |
| Desktop/activity switch, show desktop | Detach from surfaces no longer visible |
| Always-on-top off | Temporary overlay while seated, configured layer restored on detach |
| Observer interruption and restart | Detach after expiry; fresh detection resumes without old targets |
| Presenter interruption / stalled frames | Unity source returns; no invisible input-blocking overlay |
| Each output and negative origins | Correct logical alignment, sizing, masks, and pointer mapping |
| Cross-output motion | Hold a drag across outputs and release once; pet drops immediately and can be dragged again on the destination output. |
| Ordinary dragging, menus, scale changes | Existing input, transparency, and lifecycle behavior preserved |

The user accepted window sitting and detection, fractional scaling, and expected
performance / parity on their KDE native Wayland setup on September 30, 2026.
These acceptance items are complete for that setup. Exact display scales, GPU
details, and benchmark measurements were not recorded with the confirmation;
the result does not establish every scenario in the matrix on every configuration.
Use the matrix above for regression checks and additional display configurations.
Synthetic geometry and successful builds do not substitute for interactive
acceptance on those configurations.

## Diagnosing a rejected snap

From `build/`, run `MATEENGINE_SITTING_DIAGNOSTICS=1 env -u DISPLAY ./launch.sh -logFile /tmp/matee-sitting.log`.
Hold a drag for at least one second, move at least four logical pixels, and slowly
cross an exposed window top edge with the avatar's hips. The room-above check can
reject edges near the top of an output; start with a restored window lower down.

`Sitting decision:` lines identify initialization, setting, drag, hold, projection,
clearance, and occlusion failures. They include both movement and avatar drag states,
snapshot freshness, probe coordinates, nearest candidate edge, and required clearance.
Repeated unchanged decisions are limited to one per second. Attachment and detach
reasons are logged separately. Window titles and avatar file paths are not included
in these diagnostic lines; review other player log messages before sharing a full log.
Disable the environment variable after diagnosis. An observer-ready message or a
presenter drag message alone does not prove that the avatar has attached to a seat.

Native Wayland snap tolerance scales with the logical height of the monitor containing
the hip probe: `40 × monitorHeight / 1440` logical pixels above or below the edge
(30 at 1080, 40 at 1440, 60 at 2160). Avatar size does not change this tolerance.
The same tolerance is used for the drag-away band. At output boundaries, the probe's
monitor determines the tolerance; outside all outputs, the nearest output is used.
Fractional output scale is already reflected in logical geometry and is not applied twice.
