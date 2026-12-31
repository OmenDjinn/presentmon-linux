# presentmon-linux

A Linux port of [Intel PresentMon](https://github.com/GameTechDev/PresentMon)'s frame-timing metrics, with
PresentMon-compatible CSV output and a PresentMon-style in-game overlay. It targets Vulkan (native games, and
DXVK/VKD3D under Proton) on Wayland, using `VK_EXT_present_timing`.

How it works: an implicit Vulkan layer (`VkLayer_presentmon`) records one entry per present into a
shared-memory ring (`/dev/shm/presentmon-linux.<pid>`), draws the overlay into the presented image, and the
`presentmon` CLI reads the rings and runs Intel's own metrics code (`third_party/PresentMon`, compiled
unmodified) to produce the CSV. Design: `docs/ARCHITECTURE.md`. What we learned about frame timing on Linux (present timing,
DXVK and vkd3d-proton pacing, frame caps, VRR, scoring): `docs/FINDINGS.md`. Working on the code with Claude Code:
the project skill in `.claude/skills/presentmon-linux/`.

Status: M1 (CLI + overlay) and M2's GPU columns (GPU busy / wait / latency / time, from GPU timestamps the layer
adds around each queue submission; `PRESENTMON_GPU=0` turns them off). Input/click-to-photon columns are NA.
Tested under Proton with D3D11 and D3D12 test programs (GE-Proton 11 with DXVK 3.1.1, DXVK 2.5.1, and
proton-wineland's vkd3d-proton), and live in Lies of P (vkd3d-proton). Also: a frame rate cap that waits where the
game is paced (`presentmon cap`), and a VRR readout like a monitor's refresh-rate counter.

GPUs: developed on NVIDIA; also measured on one AMD card (RX 9070 XT, RADV, Mesa 26.3.3). Other Mesa drivers share the
code this relies on but are untested. See "AMD / Mesa" below and the end of `docs/FINDINGS.md`.

Credits: built on [Intel PresentMon](https://github.com/GameTechDev/PresentMon) (its metrics code runs unmodified),
[PyroFling](https://github.com/Themaister/pyrofling) by Hans-Kristian Arntzen (the present-timing
measurement approach the layer's timing is based on), and [Dear ImGui](https://github.com/ocornut/imgui) by Omar Cornut (overlay). MIT licensed:
`LICENSE`; third-party licenses: `THIRD_PARTY_NOTICES.md`. Not affiliated with Intel.

## AppImage

Each [release](https://github.com/OmenDjinn/presentmon-linux/releases) has `PresentMon-<version>-x86_64.AppImage`:
the GUI, the `presentmon` CLI and the Vulkan layer in one file. It is built on Debian 13 and needs glibc 2.41 or
newer (Debian 13, Ubuntu 25.04, Fedora 42, current Arch and later; not Ubuntu 24.04).

```bash
chmod +x PresentMon-*.AppImage
./PresentMon-*.AppImage --install-layer     # once: copies the layer and its manifest into ~/.local
./PresentMon-*.AppImage                     # the GUI
./PresentMon-*.AppImage presentmon list     # the CLI (any presentmon arguments)
./PresentMon-*.AppImage --remove-layer
```

Games cannot load the layer from inside the AppImage (it is only mounted while it runs), which is why
`--install-layer` copies it to `~/.local/lib` with a manifest in `~/.local/share/vulkan/implicit_layer.d`. Run it
again after updating the AppImage. Then start a game with `PRESENTMON_LAYER=1` (see Run). The recipe is
`packaging/appimage/build.sh`; `.github/workflows/appimage.yml` builds it for every `v*` tag.

## Build

    git submodule update --init
    cmake -S . -B build/all -G Ninja -DPML_BUILD_METRICS=ON -DPML_BUILD_LAYER=ON -DPML_BUILD_OVERLAY=ON \
          -DPML_BUILD_COLLECTOR=ON -DPML_BUILD_GUI=ON -DPML_BUILD_TESTS=ON -DPML_BUILD_TEST_APPS=ON -DPML_BUILD_E2E=ON
    ninja -C build/all

Needs GCC (C++23), CMake, Ninja, glslangValidator, SDL3 (test app), GTest; for the GUI Qt 6.5+ (Quick, Quick
Controls 2, Widgets, Concurrent), KF6 Kirigami and KGlobalAccel, and at run time kirigami-addons and
qqc2-desktop-style (all part of Plasma 6; `-DPML_BUILD_GUI=OFF` skips it); optionally mingw-w64
(`x86_64-w64-mingw32-g++`) for the D3D11 and D3D12 test programs of the Proton test. Outputs: `build/all/bin/presentmon`,
`build/all/bin/presentmon-gui`, `build/all/layer/libVkLayer_presentmon.so` + `VkLayer_presentmon.json`,
`build/all/bin/vk_truth`, `build/all/bin/d3d11_truth.exe` and `build/all/bin/d3d12_truth.exe` (test apps). `cmake --install build/all --prefix ~/.local`
installs `presentmon`, `presentmon-gui` with its menu entry and icon, the layer and its manifest
(`~/.local/share/vulkan/implicit_layer.d`, found by the Vulkan loader without `VK_ADD_IMPLICIT_LAYER_PATH`; still
inert unless `PRESENTMON_LAYER=1`).

## Test

    ctest --test-dir build/all -LE live -j8   # no windows: unit, CSV gold, CLI, layer and GUI tests (~45 s)
    ctest --test-dir build/all -L live        # opens windows: layer smoke, overlay, e2e suite (~5 min)

The live tests open small windows and measure timing (ctest runs them one at a time):

- The screens must be awake. With a monitor in DPMS Off, KWin throttles windows and reports no display times, so
  the live tests skip; `PML_E2E_WAKE=1` lets them run `kscreen-doctor --dpms on` first.
- `PML_DESKTOP_LOCK=<file>` makes every e2e scenario hold an flock while it runs, for several test drivers on one
  desktop.
- `e2e.proton` runs a D3D11 test program through Proton and DXVK. It needs `x86_64-w64-mingw32-g++` at configure
  time (for `bin/d3d11_truth.exe`) and a GE-Proton with DXVK 3.x in `~/.local/share/Steam/compatibilitytools.d`
  (or `PML_PROTON=<dir>`); a Proton 10 there also gives it DXVK 2.x (or `PML_DXVK2_DIR=<dir with the dlls>`).
  Steam does not need to run. It skips when these are missing.

### Testing next to a game

To keep using the PC (or playing on the main screen) while the live tests run:

1. A KWin window rule (System Settings > Window Management > Window Rules) for the test programs: window class
   (regular expression) `^(vk_truth|vkcube|d3d11_truth[.]exe)$`, Position forced onto a spare screen (without it
   a test window opens where the cursor is), Keep below forced to Yes, Accept focus forced to No, Focus stealing
   prevention forced to Extreme. Test windows then open on that screen under your windows and never take focus;
   fullscreen tests still go fullscreen on the screen they ask for. Covered windows still present at full rate,
   but on NVIDIA their display times can be up to ~0.35 ms off the vblank grid (docs/ARCHITECTURE.md, Risks), which
   is too much for `e2e.csv_truth`'s refresh-multiple check, so keep the spare screen's test area free.
2. `PML_E2E_SHARED_DESKTOP=1`, which skips the tests that would disturb the game: fullscreen and VRR, GPU-bound
   loads, overhead benchmarks, the uncapped 19000 fps run, and the Proton test's Xwayland run (Proton names that
   window `steam_proton`, which the rule does not match).

        PML_E2E_SHARED_DESKTOP=1 nice -n 15 ctest --test-dir build/all -L live

Timing is a little noisier while the game shares the GPU; the assertions allow for that.

VRR needs the opposite. KWin (VRR policy Automatic) runs an output in VRR only while the active window is
fullscreen on it, so a test window without focus never gets VRR, and any click on another window switches VRR off
in the middle of a run. The VRR check in `e2e.fullscreen` reads the output's real VRR state (the CRTC's
`VRR_ENABLED`, through libdrm, read-only) and judges each frame against it (except frames right at a switch:
within 40 ms of one, or less than 120 ms after VRR turns on), so it passes either way and prints
what happened ("VRR off (VRR_ENABLED stayed 0)" under such a rule). To see VRR in it, run `e2e.fullscreen` without
the rule and leave the PC alone for the 15 s it takes.

## Run

    # Terminal 1: capture to CSV for the named process, stop 30 s after starting or when the game exits
    build/all/bin/presentmon --process_name vk_truth --output_file out.csv --timed 30 --terminate_on_proc_exit

    # Terminal 2: any Vulkan app with the layer enabled (build-tree layer shown)
    VK_ADD_IMPLICIT_LAYER_PATH=$PWD/build/all/layer PRESENTMON_LAYER=1 build/all/bin/vk_truth --seconds 10

The layer is inert unless `PRESENTMON_LAYER=1` is set (`DISABLE_PRESENTMON_LAYER=1` forces it off): the loader
does not even load the library otherwise. Nothing is installed by the build; after `cmake --install` (see Build) the
installed manifest is found without `VK_ADD_IMPLICIT_LAYER_PATH`, and a build-tree layer added with that variable
takes precedence over it (same layer name, the added path is searched first).

### Steam / Proton

Wayland is required for display-time metrics (Xwayland only reports queue-end times, so display columns and
overlay display items show NA). Launch options:

    PRESENTMON_LAYER=1 PROTON_ENABLE_WAYLAND=1 %command%

for GE-Proton / CachyOS Proton, or use `proton-wineland`. The layer must be installed for Steam's process to
find it (`cmake --install ... --prefix ~/.local`, or set `VK_ADD_IMPLICIT_LAYER_PATH` to the layer directory).
Verified: GE-Proton 11 run directly finds the installed manifest (capture and overlay work). Not tested yet: games
Steam runs inside the Steam Linux Runtime container (pressure-vessel, e.g. `proton-cachyos-*-slr`), which has to
pick the layer up from the host.

### AMD / Mesa

- Display columns need `VK_EXT_present_timing`: RADV on Wayland has it from Mesa 26.x. With an older Mesa every
  present is still recorded (frame times, CPU columns, the frame cap, the overlay's frame rate), but the display and
  GPU columns are NA.
- Games that use AMD Anti-Lag (vkd3d-proton 3.0+ with Anti-Lag on in the game) get the frame cap through Anti-Lag's
  `maxFPS`, the counterpart of the Reflex path on NVIDIA (whole frame rates only; `--no-reflex` turns both off).
- `PRESENTMON_LOG=info` prints, per swapchain, whether timing is on and how present IDs are handled, and which
  method the frame cap uses: useful in a report from an AMD system.

## GUI

`presentmon-gui` (in the KDE menu as PresentMon after `cmake --install`) works on the same data as the CLI and the
overlay, in-process: it reads the same shared-memory segments, and its live numbers come from the overlay's own
statistics code.

- **Live**: the running layer-enabled processes with their present rate. For the selected one: frame rate (presented
  and displayed), frame time and its 99th percentile, 1% and 0.1% lows, display latency, CPU busy/wait and dropped
  frames (the in-game overlay's numbers), a scrolling frame-time chart (5-60 s, with the refresh interval as a
  reference line), recording, and the in-game overlay's controls: shown/hidden, corner, size, panels (the same control
  block as `presentmon overlay ...`).
- **Recording** runs the CLI (`presentmon --process_id <pid> --output_file <file> ...`), so the files are exactly the
  CLI's: `<Documents>/PresentMon/pmcap-<exe>-YYMMDD-HHMMSS.csv` (folder, length, PresentMon 1.x/2.x columns and
  stop-when-the-game-exits in Settings). The CLI must be next to the GUI or in `PATH`.
- **Global shortcuts** (KDE, work while a game has focus): Meta+F11 starts/stops recording, Meta+F10 shows/hides the
  overlay, for the process selected on the Live page or else the one presenting the most frames. Change them in
  System Settings > Keyboard > Shortcuts > PresentMon, or turn them off in Settings.
- **Captures**: the CSVs in the capture folder. One selected: average fps, 1% / 0.1% lows, 95th/99th percentile,
  slowest frame, displayed fps and dropped frames, frame times over the whole capture and their distribution. Tick
  several to compare them against the first (changes in percent, green where better). Reads every PresentMon CSV
  layout (ours, Intel's 1.x and 2.x); a file with several processes or swapchains shows the one with the most frames.
  The numbers use the overlay's definitions (`pml/metrics/summary.hpp`): lows are the frame rate of the mean of the
  slowest 1% / 0.1% of the frames, percentiles are nearest-rank.
- **Settings**: the above, whether the Vulkan layer is installed where the loader finds it, and launch options to copy.

Options: `--page live|captures|settings`, `--pid <pid>`, `--capture <file.csv>` (repeat to compare), and for tests
`--screenshot <file.png>` (save the window after `--screenshot-delay` ms and quit). `PML_GUI_TEST=1` never registers
global shortcuts and keeps settings out of `~/.config`; `PML_GUI_APP_ID` sets the Wayland app id (test runs use
`presentmon-gui-test`, see "Testing next to a game").

## CLI

    presentmon [capture] [options]       PresentMon-style flags: --process_name, --exclude, --process_id,
                                         --output_file, --output_stdout, --no_csv, --multi_csv, --v1_metrics,
                                         --v2_metrics, --qpc_time, --timed S, --delay S, --terminate_after_timed,
                                         --terminate_on_proc_exit, --no_console_stats, ...
    presentmon list [--process_name N] [--process_id P]
    presentmon overlay show|hide|toggle|status [--process_name N] [--process_id P]
                       [--position top-left|top-right|bottom-left|bottom-right] [--scale F|auto] [--panels LIST]
    presentmon cap <fps>|auto|off|status [--process_name N] [--process_id P] [--placement async|back|front|predictive]
                   [--max F] [--reflex|--no-reflex] [--compositor-gap US] [--fg auto|off|1..6]
                   [--fg-layer auto|above|below-sync|below-async]          (see "Frame cap" below)

Full flag table: `src/collector/README.md`. Windows-only flags (ETW, hotkeys) are rejected with a message. In v2
mode the last displayed frame is not written (as in PresentMon). `Application` is the process name (the exe name
under Wine), `PresentRuntime` is Vulkan/DXVK/VKD3D, `PresentMode` is the Vulkan mode.

- `list` shows live layer-enabled processes; ones that are gone are only counted. Their segments are removed by
  the next capture or by the next layer-enabled game that starts.
- `--delay`/`--timed` select frames by their present time; a timed capture closes 250 ms after its end so frames
  presented just before the end still land.
- Lost records (ring overwritten before they were read) are reported as a warning and in the final summary.
- Ctrl+C, SIGTERM, SIGHUP (terminal closed) and SIGQUIT flush and close the CSV. A signal the parent left
  ignored stays ignored: `nohup presentmon ...` survives a closed terminal, and a capture a script started with
  `&` ignores SIGINT (non-interactive shells start background jobs that way), so stop it with SIGTERM.
- Under DXVK, `MsInPresentAPI`, `MsCPUBusy` and `MsCPUWait` describe DXVK's presenter thread, not the game thread,
  and when the game is vsync-bound one latency column is about one refresh off: `MsUntilDisplayed` reads short
  with DXVK 3.x (it presents each frame about one refresh after the game's `Present()`), `DisplayLatency` reads
  long with DXVK 2.x. Frame times and display times are unaffected. Details: `docs/ARCHITECTURE.md`, Risks.

## Overlay

Environment (set on the game):

| Variable | Meaning |
|---|---|
| `PRESENTMON_OVERLAY=1` / `0` / `off` | visible from the start / loaded but hidden (default) / not loaded. Only `off` leaves the swapchain exactly as the game created it; `0` still adds colour-attachment usage so the overlay can be shown later |
| `PRESENTMON_OVERLAY_POSITION` | `top-left`, `top-right`, `bottom-left`, `bottom-right` |
| `PRESENTMON_OVERLAY_SCALE` | float; default automatic (shorter edge/1440, clamped 0.75-3) |
| `PRESENTMON_OVERLAY_PANELS` | what it shows, for example `+gpu,+cpu,+ram` (see "Panels" below) |
| `PRESENTMON_OVERLAY_DUMP=<path.png>` + `_DUMP_FRAME=<n>` | write one frame with the overlay, for testing |
| `PRESENTMON_LOG=error\|warn\|info\|debug` | layer log to stderr, prefix `[presentmon] ` |
| `PRESENTMON_PRESENT_ID1=keep\|convert` | how a game's v1 present IDs (`VkPresentIdKHR`) reach the driver: as they are (NVIDIA's default) or as `VkPresentId2KHR` (default on Mesa, whose timing reports carry only those) |

Runtime control from another terminal: `presentmon overlay toggle` (or show/hide/status, `--position`, `--scale`,
`--panels`), or the overlay switches on the GUI's Live page.

### Panels

`PRESENTMON_OVERLAY_PANELS` and `presentmon overlay show --panels` take a comma-separated list. Names alone replace the
set (`fps,graph,gpu`); a list that starts with a sign changes it (`+gpu,+cpu,+ram`, `-swapchain`); `default`, `all` and
`hw` (= `gpu,cpu,ram`) stand for several.

| Panel | Shows |
|---|---|
| `fps` | frame rate on the screen (large), what the game presents, 1% and 0.1% lows; average and 99th percentile frame time, GQI |
| `graph` | the last 3 s of frame times: presented and on screen |
| `gpu` | **GPU** usage, core clock, temperature, power; **VRAM** used / total, memory clock |
| `cpu` | **CPU** usage of all cores, clock of the fastest core, temperature, usage of the busiest core (`max`: near 100 % while the total is low means one thread holds the game back) |
| `ram` | **RAM** used / total, speed. Used is `MemTotal - MemAvailable`, so files the system only caches do not count |
| `cpu-time`, `gpu-time` | milliseconds per frame: busy, waiting, and for the GPU the latency from the frame's CPU start to its GPU start |
| `latency` | milliseconds to the screen: from the frame's start (`total`), from its present (`present`), from the end of its GPU work (`ready`) |
| `vrr`, `cap`, `dropped`, `swapchain` | the VRR readout (below), the frame cap while one is set, frames that never reached the screen, format and timing |

`gpu`, `cpu` and `ram` are off by default. They are read twice a second on a thread of their own, only while they are
shown, and need no root. GPU: NVIDIA through the driver's NVML (the numbers `nvidia-smi` prints), AMD through amdgpu's
files in `/sys` (tested with made-up files only, not yet on an AMD card); Intel GPUs show NA. The memory bars turn
amber from 95 % of the VRAM and 90 % of the RAM. A value the system does not offer shows NA. Inside Steam's
runtime container, where Proton games run, all of them can be read.

The **VRR** row works like a monitor's refresh-rate counter: the panel's refresh rate now (last 250 ms), how far it
swings (±, last 2 s) and a verdict: stable, varying, at max, jittery, stutter, below range, unstable or no new
frames, with the cause when it jitters (`VRR  141 Hz  ±3  stable`; `off  fixed 240 Hz` without VRR on the game's
screen). It counts panel refreshes, not frames, because that is what a monitor's counter measures: a 30 fps game on
a 48 Hz VRR floor reads about `60 Hz  ±16  below range` on NVIDIA, where the panel is refreshed twice per frame
(after 20.8 and 12.5 ms). The refreshes are worked out from the frames' screen times (`docs/FINDINGS.md` 7). The GUI shows the same with a bar over the
screen's VRR range; how it is judged: `docs/ARCHITECTURE.md` 3.4.1. The FPS section also shows Blackbird PC Tech's
GQI next to the lows.

### Global shortcut in KDE (instructions, not configured)

System Settings > Keyboard > Shortcuts > Add New > Command or Script. Enter the command
`/home/<you>/.local/bin/presentmon overlay toggle` (after `cmake --install ... --prefix ~/.local`; or the build tree's
`bin/presentmon`), then assign the key (for example Meta+F10). Works while a game is focused since KDE handles the
key; with several layer-enabled processes it toggles all of them, add `--process_name <exe>` to target one.

## Frame cap

A frame rate limiter inside the layer (design and measurements: `docs/ARCHITECTURE.md`, 3.4.2). Set on the game:

| Variable | Meaning |
|---|---|
| `PRESENTMON_FPS_CAP=<fps>` / `auto` / `off` | cap at that rate (1-10000, e.g. `141` or `59.94`); `auto`: just under the VRR maximum of the output with VRR on (223 at 239.99 Hz), nothing while VRR is off |
| `PRESENTMON_CAP_PLACEMENT=async` / `back` / `front` / `predictive` | RivaTuner's sync modes. `async` (default, as in RTSS; also `late`): lowest latency (through the game's Reflex when it has it), but uneven CPU work per frame shows in the frame times; after a hitch the cadence carries on from the late frame. `back` (back edge sync): the same on a fixed clock, so after a hitch the next frame waits for the clock's next tick (frames keep one phase, up to a frame more after each hitch). `front` (front edge sync; also `early`): waits before the present, flat frame times (1% / 0.1% lows at the average), about a frame more latency. `predictive`: front edge sync whose frames start just in time, as flat with latency close to `async` when the game's work per frame is steady. `front` and `predictive` never go through Reflex (but for a Reflex game's first 16 frames), and need one present per game frame: where a frame generator above the layer presents several, `async` is used and `presentmon cap status` says so |
| `PRESENTMON_CAP_REFLEX=0` | never use the game's Reflex (NV_low_latency2) interval or AMD Anti-Lag maxFPS |
| `PRESENTMON_CAP_COMPOSITOR_GAP_US=<us>` | experimental, 0-3000 (0 = off): after each capped present, hold the game's next GPU work this long so the compositor gets the GPU first (steadier screen times under VRR). Off where a frame generator presents several frames per game frame |
| `PRESENTMON_CAP_FG=auto` / `off` / `1`..`6` | frame generation multiplier (presented frames per game frame). `auto` (default): counted from the game's Reflex calls; `off` or `1`: cap as if there were none |
| `PRESENTMON_CAP_FG_LAYOUT=auto` / `above` / `below-sync` / `below-async` | where this layer sits relative to the frame generator, when it cannot tell (see below) |

Live, from another terminal (or the GUI's Live page, "Frame cap"):

    presentmon cap 141 [--process_name N] [--process_id P] [--placement async|back|front|predictive] [--no-reflex|--reflex]
                       [--compositor-gap US]
    presentmon cap 141 --fg 2 [--fg-layer above|below-sync|below-async]
    presentmon cap auto [--max 200]
    presentmon cap off
    presentmon cap status

Where the layer waits, by what the game offers: through the game's Reflex interval (Reflex games) or AMD Anti-Lag
maxFPS (Anti-Lag games on RADV, whole rates only); on DXVK's or vkd3d-proton's frame-pacing thread, as their own
limiters do (DXVK 3.1.x with V-Sync off, DXVK 3.2 and vkd3d-proton with V-Sync on); else after the present, like MangoHud. Measured at 100 fps: as fast as the game's own cap in native
Vulkan games and wherever it reaches the pacing thread: DXVK 3.1.x with V-Sync off (about 10 ms against MangoHud's
18-21), DXVK 3.2 with V-Sync on (5.5 against 14.6, another machine) and vkd3d-proton with V-Sync on (8-9 against
28-29). In DXVK 3.2 games with V-Sync off and DXVK 3.1.x games with V-Sync on it is level with MangoHud, and the
game's own limiter or `DXVK_FRAME_RATE` is a frame faster than both. The overlay's "Cap" line and
`presentmon cap status` show the rate and method in force.

**Frame generation.** The cap is the presented rate: with a 2x generator, `presentmon cap 141` paces the game at
70.5 fps and 141 frames reach the screen. Once the layer knows how the game presents, it does not wait where it
would hold a generated frame or sit between the presents of one game frame (that adds latency and breaks the
generator's pacing); it paces game frames only. With DLSS frame generation the driver spaces the presented frames
by the Reflex interval itself; the layer notices and sets that interval to the cap (the status then says "the
driver spaces the presented frames"). Before that (the first game frames after a generator is switched on
in a running game) a wait can still land there: docs/ARCHITECTURE.md, "Frame generation".

| Frame generator | What to set | Where the cap waits |
|---|---|---|
| NVIDIA Smooth Motion, lsfg-vk loaded after this layer (the layer sees one present per game frame) | `--fg 2` (the multiplier is invisible to the layer). In a game without Reflex `--fg-layer above` too, unless the layer sees Smooth Motion's own switch (`NVPRESENT_ENABLE_SMOOTH_MOTION=1`, NVIDIA's layer not listed before this one) | as without frame generation, at cap / multiplier |
| Generated frames presented by the game's own thread, game uses Reflex | nothing: counted from the game's Reflex calls | the game's Reflex interval; else after the last present of each game frame |
| A generator that presents from a thread of its own, evenly spaced or in bunches (as FSR 3's frame interpolation swapchain does), game uses Reflex | nothing | the game's Reflex interval only |
| The same without Reflex, known by its thread's name (`AMD FSR Present...`) or set with `--fg-layer below-async` | - | nowhere: `presentmon cap status` says `cap not applied` and why. Use the game's own limiter at cap / multiplier |

A generator the layer sees but cannot recognise (a game without Reflex whose generator presents on the game's
thread, or from a thread with another name): with no multiplier set the cap waits in every present, as a limiter
that knows nothing of frame generation does. With `--fg N` the cap is not applied instead and the status says
why; use the game's own limiter at cap / multiplier.

`--fg off` caps as if there were no frame generation. Counting takes 48 to 64 game frames (again after generation
is switched on or off in the game). Until then nothing waits in a present of a game that calls Reflex: the cap is
the game's Reflex interval at the cap itself, so up to multiplier x cap frames are presented, and with
`--no-reflex` the game is not capped for those frames (a game without frame generation: its first 16 frames).
`--fg 2` avoids the first; with the layout set as well (`--fg-layer`) the cap waits from the first frame.

The frame generation paths are covered by unit tests and measured with a simulated generator in `vk_truth`
(mailbox, composited window on a 120 Hz fixed-refresh screen, no GPU load) against the same app capping itself:
the game frame interval is 0.05 ms longer through Reflex (NVIDIA's constant) and equal otherwise, the spacing of a
game frame's presents and the time from a frame's start to the driver stay within 0.04 ms, the order of the
presents as the layer records them is unchanged, and the median time to the screen is at most 0.25 ms above and
up to 0.6 ms below the app's own cap, less than runs differ (docs/FINDINGS.md, 6). They have not been measured on a real frame-generation game, with V-Sync (FIFO) or on a
VRR screen yet.
