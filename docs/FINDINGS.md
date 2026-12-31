# Findings

What building presentmon-linux taught us about frame timing on Linux. Most of it was measured, not read
anywhere, and several items cost days. `docs/ARCHITECTURE.md` has the design. This file covers what someone
measuring frames on Linux, or writing a layer, a limiter or a DXVK patch, should know first.

The numbers come from one test system unless stated otherwise:
- **GPU and desktop:** an NVIDIA GPU on driver 615 (620.70 for the 2026-11-13 items), KDE Plasma 6 (KWin 6.8) on
  Wayland.
- **Screens:** one 240 Hz VRR screen (EDID range 48-500 Hz) and one 120 Hz fixed-refresh screen, later run at
  165 Hz with VRR (48-180 Hz).
- **Proton:** GE-Proton 11 (DXVK v3.1.1-134-g2cb40186c), plus a Proton 11 build with vkd3d-proton.

Other drivers and compositors may behave differently. What was measured on AMD
(RADV) is at the end of this file.

---

## 1. Display times need VK_EXT_present_timing

- **Present-call timestamps are not display times.** The return of `vkQueuePresentKHR` says nothing about when the
  frame reached the screen. With FIFO and a 3-image queue we measured 29-49 ms from present to first pixel; with
  mailbox a frame can be replaced and never shown at all. "Displayed fps", "until displayed", display latency and
  dropped frames must come from the driver.
- **What `VK_EXT_present_timing` gives on NVIDIA 615 / Wayland:**
  - Only the `IMAGE_FIRST_PIXEL_OUT` stage (no `FIRST_PIXEL_VISIBLE`, no `REQUEST_DEQUEUED`).
  - Only the present-stage-local time domain, which the layer calibrates against CLOCK_MONOTONIC about once a
    second.
  - `refreshDuration` (`vkGetSwapchainTimingPropertiesEXT`; this and the next item on driver 620.70) is 0 at
    swapchain creation and valid a few presents later, once the surface is on a screen: the mode's refresh cycle of **that** screen (4166822 ns on the 240 Hz
    one, 6060606 ns on the 165 Hz one), also with VRR on, and it follows the window to another screen. Ask again
    later; it is the only thing that tells a layer which output a game is on. `refreshInterval` stays 0 (fixed or
    variable is not told), and the properties do not change when VRR switches on or off.
  - The `timingPropertiesCounter` that `vkGetPastPresentationTimingEXT` returns should say when to ask again. It
    counts on FIFO swapchains and stays 0 on MAILBOX and IMMEDIATE ones although the properties changed. Poll the
    properties instead (the layer does, every 250 ms).
  - No present-at-absolute or present-at-relative time (`abs=0 rel=0`).
  - Reports leave the driver's queue when returned complete. A full queue rejects new timed presents
    (`VK_ERROR_PRESENT_TIMING_QUEUE_FULL_EXT`).
- **Covered (composited) windows:** display times can sit 0.15-0.35 ms off the vblank grid. Uncovered fullscreen
  windows land within 0.05-0.1 ms. nvidia-drm does not answer `drmWaitVBlank` / `CRTC_GET_SEQUENCE`, so there is
  no kernel vblank time to check against.
- **Xwayland gives no display times at all on NVIDIA.** Use Wine's Wayland driver for Proton games
  (`PROTON_ENABLE_WAYLAND=1`, or a Proton that defaults to it).
- **The app may use present timing too.** DXVK 3.1+ requests stage feedback on every present. A layer that adds
  its own requests must share the driver's timing queue and the IDs with the app: emulate the app's queue size,
  never steal its reports. A mistake there changes DXVK's frame pacing.
- **Screens asleep (DPMS off):** KWin throttles windows and reports no display times. Measure only with the
  screens on.

## 2. Present IDs: vkd3d-proton sends them only with V-Sync on

- **Symptom:** in a D3D12 game with V-Sync off, every display column was empty, even though vkd3d-proton had
  created the swapchain with `PRESENT_ID_2` + present timing.
- **Cause:** vkd3d-proton (`swapchain.c`, `dxgi_vk_swap_chain_present_iteration`) attaches a present ID, and its
  own timing request, only to FIFO presents. Tearing (IMMEDIATE) presents have no ID, and timing reports are
  matched by ID.
- **Fix:** on ID-less presents of app-owned `PRESENT_ID_2` swapchains, the layer injects its own ID, kept above
  every ID the app has sent. If the app ever sends an ID at or below an injected one, the layer stops injecting on
  that swapchain.
- **Debugging empty display columns:** dump the ring first (`ring_dump --pid N --info`) and look at
  `present_id` / `timing_flags` before suspecting the driver.

## 3. GPU timing

- **Attribute on the GPU timeline, not by submission.** DXVK and vkd3d-proton submit the next frame's work
  before the current frame's present call. Assign GPU intervals by when they end, relative to the present's ready
  time.
- **Two calibrations disagree by 10-20 us.** Present-timing ready times and GPU timestamps both convert to
  CLOCK_MONOTONIC, through separate calibrations. Without a 0.5 ms slack (only for batches submitted before the
  present call), every frame got the previous frame's GPU work: the GPU start read exactly one frame early.
- **Overhead:** each submit batch is wrapped in two pre-recorded command buffers (query reset, two timestamps).
  This cost +0.03 ms per 4 ms GPU-bound frame (0.7 %, within noise). GPU busy matched the test app's own
  timestamps within 5-17 us.

## 4. Under DXVK the "CPU" columns describe DXVK's thread

DXVK calls `vkQueuePresentKHR` from its own thread (`dxvk-submit`), once per game `Present()`, in order:
- **Unaffected:** frame times and display times (median within 0.005 ms of the game's own `Present()` intervals).
- **Presenter-thread CPU columns:** `MsInPresentAPI`, `CPUBusy` and `CPUWait` describe the presenter thread. A
  V-Sync-bound game waits 8.3 ms inside `Present()`, but the columns show 0.04 ms in the API.
- **Latency columns, one refresh off:** with L = how long after the game's `Present()` DXVK's
  `vkQueuePresentKHR` comes, `MsUntilDisplayed` is short by L and `DisplayLatency` is long by the game's wait
  minus L.
  - DXVK 3.1.1 presents about one refresh late, so `DisplayLatency` is right and `MsUntilDisplayed` is one refresh
    short.
  - DXVK 2.5.1 presents at once, so the reverse.
  - Frame-capped without V-Sync, both are right.
- **Useful identity:** `DisplayLatency` (frame CPU start to first pixel) = `MsUntilDisplayed + MsCPUBusy`,
  exactly. Default-format CSVs without a `DisplayLatency` column still give it.

## 5. How DXVK 3.1.1+ and vkd3d-proton pace frames

Read this before writing any limiter, latency feature or presenter patch.

- **DXVK's frame thread.** `Presenter::runFrameThread` (`dxvk-frame`) handles each presented frame in order:
  1. `updatePresentTiming()` polls `vkGetPastPresentationTimingEXT` under `m_timingMutex` when present timing is
     available.
  2. It waits: either `waitUntilFrameTargetTime` (a CPU sleep to a computed target), or, for FIFO without timing,
     `vkWaitForPresent2KHR(UINT64_MAX)`.
  3. It runs `FpsLimiter::delay()`, unless it already waited.
  4. It signals the frame latency event.

  The game thread blocks on that event inside `Present()`, so delaying it holds the game **before** its next frame.
- **Present timing replaces per-frame present waits.** When present timing is available, the frame thread does
  not call `vkWaitForPresent*` per frame (we saw two calls at start-up, 100 ms timeout). With
  `DXVK_FRAME_RATE`, FIFO frames get target times `reference + (id - refId) * interval` and the frame thread sleeps
  to them. That is DXVK's limiter now. DXVK 3.2 waits again for every FIFO present that has no target time (no
  frame rate limit set in DXVK), before the poll and without the mutex.
- **`presentImage` takes `m_timingMutex`: for FIFO presents in DXVK 3.1.x, for every present since 3.2** (commit
  `0ac7e284e`, 2026-10-29, so some builds between the two as well). Anything
  that blocks inside the timing poll also blocks those presents. In 3.1.x mailbox and immediate presents don't take
  it. DXVK 3.2 computes each frame's target time under it, whatever the present mode.
- **DXVK 3.2 with V-Sync off gives a layer no place to hold the frame thread** (read in `dxvk_presenter.cpp`, v3.2).
  Per frame, the thread waits on DXVK's own condition variable, polls the timing with `m_timingMutex` held, sleeps
  to a target time only if DXVK's own frame rate limit is set, and signals the latency event. The poll is its only
  Vulkan call. To start the game's frame n+2 on time the signal for frame n must be late, and frame n+1 must be
  presented during that delay: that takes a wait without the mutex, and there is none.
- **vkd3d-proton.** Its wait worker calls `vkWaitForPresent2KHR(UINT64_MAX)` only for FIFO presents, then
  `VKD3D_FRAME_RATE`'s sleep, then releases the frame latency fence. With V-Sync off it waits on a timeline
  semaphore instead.

## 6. Frame caps: where the wait sits decides the latency

**The algorithm matters little.** The best known one is an absolute deadline grid, as in DXVK's `FpsLimiter`, with
a sleep and then a short spin. Lowering the thread's timer slack to 1 ns for the sleep cuts wake-up lateness from
about 50 us to a few us. Our limiter releases frames within 3 us (p99) of the deadline.

**What matters is which thread waits.** A wait inside `vkQueuePresentKHR` runs on DXVK's or vkd3d-proton's
submit thread. The next frame's work queues behind it while the game thread runs a frame ahead.

Latency at 100 fps, from the game's frame start to the first pixel (medians of 2-3 runs):

| Case | Game's own cap | Wait in the present (MangoHud late) | Translation layer's limiter | presentmon-linux |
|---|---|---|---|---|
| Native Vulkan | 8-10 ms | 8-9 ms | - | 9 ms (late) |
| DXVK 3.1.x, V-Sync off | 10 ms | 18-21 ms | `DXVK_FRAME_RATE` 9.5-9.9 ms | 9.7-10.6 ms (holds DXVK's timing poll) |
| DXVK 3.1.x, V-Sync on | 10 ms | 18.5 ms | `DXVK_FRAME_RATE` 10 ms | 19.5 ms (late; see below) |
| DXVK 3.2, V-Sync off (*) | 5.5 ms | 14.4 ms | `DXVK_FRAME_RATE` 5.5 ms | 14.5 ms (late; 24.2 ms while it held the poll) |
| DXVK 3.2, V-Sync on (*) | 5.5-5.6 ms | 14.6 ms | `DXVK_FRAME_RATE` 5.5-5.6 ms | 5.5 ms (holds its present wait) |
| vkd3d-proton, V-Sync on | 7-9 ms | 28-29 ms | `VKD3D_FRAME_RATE` 8-10 ms | 8-9 ms (holds its present wait) |

(*) 2026-12-30, RX 9070 XT, RADV (Mesa 26.3.3), GE-Proton11-17 (DXVK v3.2-24), a window in a private
`kwin_wayland --virtual`: compare these two rows with each other, not with the ones above. V-Sync off: medians of 3
runs (`DXVK_FRAME_RATE`: 2), V-Sync on: 2 runs.

- **Waiting before the present ("early") adds about a frame everywhere** (native 18 ms, DXVK 28 ms).
- **Holding the frame thread.** A layer can match the game's own latency by holding the call the translation
  layer's frame thread makes before it releases the game: the present wait (vkd3d-proton, older DXVK with V-Sync
  on; DXVK 3.2 too) or the present-timing poll (DXVK 3.1.1+ before 3.2, V-Sync off).
- **A hold that blocks presents is worse than no hold.** DXVK 3.2 polls under the mutex every present takes (section
  5). The hold then keeps the next, finished frame from being presented: 24.2 ms where the game's own cap has 5.5 and
  a plain wait in the present 14.4. Its rate and its present intervals look perfect (100.000 fps, sd below 0.01 ms),
  so neither shows the fault. What does: the presenting thread's last `vkQueueSubmit2` returns while the poll is held,
  and its `vkQueuePresentKHR` comes only when the hold is over. The layer drops the poll hold for the rest of the
  device's life after 8 such presents in a row and waits late (`HoldBlockProbe`); one present inside a running hold
  resets the count. Another build with the same lock (proton-wineland 20261103) is recognised too: 24.4 -> 14.7 ms, one run.
  With uneven work (1-5 ms): predictive 24.6 -> 15.0 ms, front edge 24.4, async 24.6 -> 14.6, the game's cap 7.6.
  Async then spaces its presents evenly as well (sd 0.01 ms): a finished frame always waits behind the late wait.
  That the hold stays on DXVK 3.1.x is covered by unit tests with a model of both locks only; no such build was at
  hand to measure again.
- **Not reachable from a layer:**
  - DXVK 3.2 with V-Sync off (section 5).
  - DXVK 3.1.x with present timing and V-Sync on. Holding the poll there blocks FIFO presents through
    `m_timingMutex`; we measured 29 ms and an uneven rate.
  - vkd3d-proton with V-Sync off.

  Use the game's own cap, `DXVK_FRAME_RATE`/`VKD3D_FRAME_RATE`, or Reflex there.
- **Engage a hold only on a steady pattern.** We require 8+ calls in a row, the last within max(100 ms, 3 frame
  intervals). DXVK's two start-up present waits once switched a cap into "hold" mode, leaving a 500 ms uncapped hole.
- **No backstop wait on the present thread while holding.** A safety wait at 0.95 x the interval on DXVK's submit
  thread became the pacer itself: presents every 9.5 ms, the hold re-anchoring every frame, the rate drifting to
  105 fps.
- **Judge a hold by the average present interval over 32 presents, skipping the first window.** Frames queued
  before the switch drain in the first window: it read 9.2 ms for a 10 ms cap.
- **Reflex (NV_low_latency2) on NVIDIA 615:**
  - The driver enforces `minimumIntervalUs` even with `lowLatencyMode` false, a constant 0.05 ms long, not a
    percentage: 10.055 ms for 10000 us (615); 8.385, 16.718 and 18.302 ms for 8334, 16667 and 18251 us
    (620.85.02). A 100 fps cap gives 99.5 fps, a 60 fps cap 59.8.
  - To cap through it, raise the game's own interval to `max(game, ceil(1e6 / cap))`, so a game's lower cap stays.
  - vk.xml marks no external synchronization on these commands, so another thread may change the sleep mode.
  - For a native Vulkan game a present-side wait already equals a game-thread wait, so Reflex gains nothing there.
- **A Reflex interval evens out frame starts, not presents.** In a vkd3d-proton game (Spider-Man 2, V-Sync off, VRR,
  60 fps cap through `minimumIntervalUs`), frame starts were paced, but the game's per-frame CPU work varied by
  several ms. Presents, and under VRR the screen, came 11-27 ms apart: 67 % of frames jumped more than 2 ms and
  the animation error averaged 3.6 ms. An early present-side wait (`--placement early --no-reflex`) put presents on
  an even grid. Jumps fell to 16-30 %, animation error to 0.9-1.4 ms, and pacing went from 67 to 89-95, at the cost
  of about a frame of latency. For games with uneven CPU work per frame, pace the presents, not only the starts.
  presentmon-linux now uses the Reflex interval only with async and back edge placement; front edge and predictive
  wait at the present (but for a Reflex game's first 16 frames, below: frame generation).
- **RivaTuner's modes are our placements.** Unwinder: async and back edge sync apply the delay right after
  Present() and flatten frame start to frame start; front edge sync applies it right before Present() and flattens
  present to present. Async and back edge differ only after a stutter: async lets timings drift (the cadence carries
  on from the late frame), back edge stays on a clock ticking every frame interval. Our late placement, which
  re-anchors after a frame later than min(500 us, T/8), is RTSS's async (its default too), not back edge sync;
  `back` adds the clock (`setClockSync`). Measured: a 15 ms hitch is a 15.1 ms frame step with async, 20.0 ms with
  back edge (the next tick), whose frame starts keep their phase within 0.07 ms. Front edge sync is our early
  placement. For PresentMon on Windows RTSS's front edge wait
  comes before Present(); ours sat inside the app's call, so `MsBetweenPresents`, and the 1 % / 0.1 % lows from it,
  showed the app's CPU-time jitter however even the presents were (uneven work 1-5 ms at 100 fps: 1 % low 73 fps
  either way). The records' present now starts after a front edge wait: front edge then reads 99.8 / 99.6 fps.
- **Predictive edge sync** (front edge, plus the next frame released just in time; `EdgePredictor`) keeps front edge's
  lows with most of async's latency: native 13.1 ms to first pixel (front 17.1, async 10.6), DXVK 11.8 ms (front
  26.9, async 10.1). What it learned on the way:
  - Measure slack at the present, not the frame's work: the frame a release starts is presented one slot later in a
    native game but two under DXVK (pairing a release with the next present gave no samples at all there).
  - Work measured while a thread never sleeps runs faster than right after a long delay: a full step from 10 ms of
    slack made the next frame 0.6 ms late. Half steps and a 500 us margin.
  - A lower lead starts the game's next frame later and lengthens its own frame step once (its simulation time):
    4.6 ms unslewed. Slew down by at most T/64 per frame.
  - Under DXVK the slack reads ~T - 0.2 ms while a frame waits in its queue ahead of the submit thread (that thread
    presents right after its previous present), whatever the hold does; it follows the release only below a lead of
    0. Draining that queued frame costs one late frame (the game thread waits one extra slot, two presents 12.5 ms
    apart) once. A queued frame of latency goes only with a slot without a new frame.
- **Frame generation: pace game frames, never presents that carry generated ones.** A wait in a
  `vkQueuePresentKHR` at or after the generator delays real and generated frames together (latency) and, between
  the presents of one game frame, replaces the generator's spacing with the limiter's. The cap is therefore the
  presented rate and the wait paces game frames at cap / multiplier: through the game's Reflex interval (the place
  NVIDIA's and AMD's generators expect a limiter), else after the last present of a game frame when the game's own
  thread presents them all, else not at all (FSR 3's presenter thread without Reflex: reported as not applied).
  A generator below the layer (Smooth Motion, lsfg-vk) cannot be seen; its multiplier is set by hand. On this
  machine the default implicit-layer order puts presentmon above NVIDIA's `VK_LAYER_NV_present`.
  - **How a generator's presents are spaced at the layer says nothing about the screen.** NVIDIA's driver here
    (620.85.02) lists `VK_NV_present_metering` and its `_nvngx.dll` names flip metering: a generator can hand the
    presents of one game frame over at once and leave their spacing to the driver (the extension is there; no
    game was observed using it here). So several presents per game frame from another thread are taken for a
    generator's, evenly spaced or in bunches, and are paced through Reflex only.
    `VkSetPresentConfigNV` (`numFramesPerBatch`, extends `VkPresentInfoKHR`) may name the batch size; it is not
    read (nothing here to check its meaning against).
  - **DLSS frame generation: the driver spaces the PRESENTED frames by the Reflex interval, not the game's.**
    Measured 2026-12-14 on The Witcher 3 (DX12 through vkd3d-proton, RTX 5070 Ti, 620.85.02, FIFO, 240 Hz, HDR;
    DLSS frame generation, 3 presents per rendered frame from another thread than the Reflex sleep's), the
    interval set through this layer:

    | `minimumIntervalUs` | presents per second | rendered frames per second |
    |---|---|---|
    | none | 68.4 (GPU-bound) | 22.7 |
    | 16667 | 60.3 | 20.1 |
    | 33333 | 30.3 | 10.1 |
    | 50000 | 20.3 | 6.8 |

    The mean gap between presents was 0.996 of the interval. So the interval N / cap divided the cap twice there:
    cap 60 with the multiplier at 3 gave 20 presented and 6.8 rendered frames per second (the user's "it is just
    lagging"). The simulated generator below is paced per game frame by the same driver. What differs: vkd3d-proton
    puts `VK_LATENCY_MARKER_OUT_OF_BAND_PRESENT_START_NV` / `_END_NV` around every `vkQueuePresentKHR`, with the
    low-latency frame id as `presentID`, so the presents of one rendered frame carry one id. What makes the
    driver space presents is not known (closed driver); these markers by themselves do not (below).
    The layer now decides per swapchain (`FgPaceProbe`, `src/layer/fg_detect.hpp`): presents marked in groups
    (at least 4 repeats of the previous id among 16 markers) start it at 1 / cap, and timing has the last word:
    three windows in a row (each at least 8 presents and 500 ms under one interval, the first after a change not
    judged: 2 s in all at 16 presents a second or more) with a mean present gap under 0.95 of the interval go back
    to N / cap and the markers are not believed again on that swapchain; three with the gap within 3 % of the
    interval go to 1 / cap without any marker.
    That last rule also fits a game that presents at cap / N for a reason of its own (GPU-bound there, its own
    limiter, V-Sync at half the cap). So it is on probation: when the presents stay as far apart as before under
    the shorter interval for three windows, the driver did not space them; back to N / cap, and presents pinned to
    that interval are not believed again on that swapchain or its successors (another cap or multiplier is another
    interval and another try). Such a game sees its interval at 1 / cap for about 2 s, once, which does not bind it.
    These numbers are design choices around the one measurement (0.4 % fast, a mean gap good to about 1 %).
    What the timing cannot see: a generator taken for present-paced wrongly that then runs up to 5 % over the cap
    (gap between 0.95 and 1 of the interval), and a marked generator that is not spaced by its presents runs at up
    to N times the cap for the 2 s it takes to notice, once.
    What a swapchain found out goes to the one that replaces it, also when the game destroys the old one first (by
    surface, good for 5 s).
    `presentmon cap status` says "the driver spaces the presented frames" when 1 / cap is in force.
    Seen in the same game: its frame generation option read 2x while 3 presents came per rendered frame.
    The markers alone are not what makes the driver do it: `vk_truth --framegen-oob` sends the same markers
    (`test_marked_presents_*`, 2026-12-14, same driver, cap 120, 3 runs each) and its game frames stay paced by the
    interval. The layer took the markers at their word, saw presents faster than the interval, and went back to
    N / cap: 119.61-119.63 presents per second with 2 presents per game frame, 119.74-119.75 with 3. So in a game
    the markers only pick the starting assumption; the timing decides.
    Not measured: the fixed layer on that game after a restart with the multiplier at 2x or auto (expected: 16667 us
    at cap 60), other DLSS frame generation games, FSR 3 with Anti-Lag 2 / Reflex.
  - **Measured with a simulated generator** (`vk_truth --framegen`, `tests/e2e/test_fg_cap.py`; 2026-12-13, RTX 5070
    Ti, 620.85.02, KWin, composited window on a 120 Hz fixed-refresh screen, mailbox, 1 ms of CPU work per game
    frame, no GPU load). The generated presents come first, the real one last, as in FidelityFX's frame
    interpolation swapchain; nothing is interpolated. Each cell: the layer's cap / the same app capping itself at
    cap / multiplier with no layer cap (the baseline is the app's own limiter, not an uncapped run). Cap 109.6 fps
    at 2 presents per game frame (164.4 at 3): a game frame every 18.25 ms = 2.19 refresh intervals, so every run
    passes through the same 100 phases of the refresh every 100 frames (at a whole number of refresh intervals each
    run keeps the phase it started with and runs cannot be compared). Medians of 5 runs of 9 s each (3 for the
    controls), measured after the first 2 s.

    | Generator, where the layer waits | game frame every | between the presents of a game frame | frame start to driver has the real present | real frame's start to screen |
    |---|---|---|---|---|
    | game thread presents both, Reflex interval | 18.30 / 18.25 ms | 0.047 / 0.046 ms | 1.147 / 1.144 ms | 9.98 / 9.87 ms |
    | the same, 3 presents | 18.30 / 18.25 | 0.033, 0.106 / 0.032, 0.107 | 1.205 / 1.188 | 10.06 / 10.09 |
    | game thread presents both, `--no-reflex`: wait after the last present | 18.25 / 18.25 | 0.032 / 0.045 | 1.145 / 1.146 | 9.94 / 9.89 |
    | presenter thread, evenly spaced, Reflex interval | 18.30 / 18.25 | 9.105 / 9.079 | 10.22 / 10.19 | 18.27 / 18.03 |
    | control: a wait after the driver in every present (`--fg-layer above` forced on the first app) | 36.5 / 18.25 | 17.24 / 0.046 | 18.36 / 1.148 | 24.83 / 9.95 |
    | control: a wait before the driver in every present (front edge placement, first app without Reflex, nothing set) | 18.25 / 18.25 | 8.118 / 0.046 | 18.29 / 1.150 | 26.18 / 10.10 |

    - The 0.05 ms on the Reflex rows is NVIDIA's constant (above; 0.050 to 0.053 ms here): the rate is the
      driver's, 0.3 % under the cap.
    - Screen times: with Reflex alone only the real present of `vk_truth` carries a present id, so the last column
      is over real frames, and the generated frames' time on screen is not in the rows above. With an id on every
      present (`--app-present-id`, presenter thread, Reflex interval) all but 1 of 385 generated presents got a
      screen time with the layer's cap and with the app's own, no present reached the screen before an earlier
      one or within 0.1 ms of it, and the other numbers stayed (9.108 / 9.083 ms between presents, 18.69 / 19.27
      ms to the screen).
    - Order: no present record out of call order and none missing between the first and the last, no generated
      frame dropped by the presenter thread, in every run of both sides.
    - Run to run: a run's median to the screen follows the compositor's lead in that run (how long before a refresh
      it takes the window's newest frame: mostly 4.6 to 5.8 ms for game-thread presents here, 3.3 to 5.6 ms for a
      presenter thread) one for one, and in some runs the lead is higher for the run's whole length, with either
      limiter: in 16 of 200 compared runs (7 of 100 with the layer's cap, 9 of 100 with the app's own) it was 1.1 to
      10.2 ms above the median of the side's calm runs (4.9 to 14.5 ms), and the median to the screen 1.1 to 11.0 ms
      higher. They come in groups. Once the lead was 6.0, 6.6 and 10.8 ms in three of a case's five runs with the
      layer's cap and 11.2 ms in two of the five with the app's own, and the median of the first five was 1.06 ms
      above the other's although every number up to the driver was the same (0.03 ms between the presents, the
      present 1.06 ms after the frame's start against 1.08): the test failed on the compositor. So each side's
      screen numbers are now the median of the 3 of its 5 runs with the lowest lead (`calm_runs` in the test). Over
      the 20 comparisons recorded so far that gives -0.22 to +0.26 ms between the sides (-0.58 to +1.06 with the
      median of all five), and the test allows 1 ms. The runs are picked by the lead and not by their latency: a
      wait in the present does not raise the lead (both controls: 15 to 16 ms more to the screen, lead 0.7 to 2.8 ms
      lower), so runs with one are kept. A cap that added screen latency in one or two of five runs would pass, one
      that added it in three of five is caught in 7 of 10 placements (always, with the median of all five), and one
      that delayed all frames of some runs after the driver had them would pass as the compositor's lead. The time
      up to the driver does not have that noise: the worst run of the layer's cap is within 0.04 ms of the app's
      own median, the median run's 99th percentile within 0.21 ms.
    - The two controls show what the checks catch. After the driver: half the rate, the two presents of a game frame
      17 ms apart instead of 0.05, 15 ms more to the screen. Before the driver (what a limiter that does not
      know about generated frames does): the rate holds, but the wait sits between the two presents (8.1 ms
      instead of 0.05), the real frame reaches the driver 17.1 ms later and the screen 16.1 ms later.
    - Where there is no safe place (presenter thread without Reflex, or Reflex use turned off) the rate stays
      within 0.02 % of uncapped, from the first 250 ms on, and the status says why.
  - **The first presents, before anything is counted.** Found by these tests: with the cap on from the start, the
    plain cap's wait reached the first 10 presents of a presenter thread at 2x (56 ms in all) before the count
    noticed the generator, and the app then started at about 88 instead of 990 game frames per second and needed 4.7
    s to get its rate back (its pacer had measured the delayed hand-offs). Now nothing waits in a present until the
    first 16-frame window of the game's Reflex sleeps has ended (docs/ARCHITECTURE.md, "Before the first window"): 0
    delayed presents among the first 88, and the slowest 250 ms of the run is as fast as uncapped (1.02 ms per game
    frame both). The price: where the Reflex interval is not used, a game without frame generation runs its first 16
    frames uncapped, and a generator on the game's own thread until its S is counted (61 game frames in the first
    250 ms instead of 14, measured at this cap).
  - **Not measured:** a real frame-generation game beyond the one above (FSR 3, Smooth Motion, lsfg-vk; latency
    and frame order under DLSS frame generation). The simulated generator presents the frames it is told to; it does not interpolate, wait for the next real frame,
    load the GPU or meter its presents in the driver, and whether FSR 3's swapchain paces every present as the
    simulated presenter does was not checked against a running game. Nor: FIFO present modes, VRR, fullscreen, a
    GPU-bound game, bunches from another thread (the "Multi" layout), a presenter thread at 3x or more, a generator
    on the game's thread in a game without Reflex (not recognised: with no multiplier set the cap waits in every
    present, as a limiter that knows nothing of frame generation does; the second control above is that with early
    placement. With `--fg N` the cap is not applied and the status says why. `--fg-layer below-sync` does not help:
    it needs the game's Reflex calls to tell a game frame's last present), and `--fg-layer above` with a generator
    really below the layer. And every detection number is a design choice: 16-frame windows, 2 presents of slack per
    window (one game frame's presents when they come from another thread than the Reflex sleep), 3 clean windows
    with the same count (6 while the count keeps changing), 4 presents ahead before the waits go, 8 windows of
    settling, 500 ms / 5 s / 30 s without Reflex sleeps, and the time between sleeps as the mean of the middle half
    of the last 16.
  - **With the other placements** (merged 2026-12-13; the placements and frame generation were built apart). The
    interval is cap / multiplier for every placement, the back edge clock and the predictor included. Back edge
    keeps its clock where a wait after the present is allowed (generator below the layer; game thread presents
    them all: the clock ticks once per game frame, after its last present). Front edge and predictive need a wait
    before the present: only with one present per game frame (no generator seen, or one below the layer), else
    async is used and the status says so. The compositor gap is off wherever the frame-thread holds are. Only front
    edge at 2 presents per game frame is measured (the second control above, a generator nothing told the layer
    about); back edge and predictive with a generator are not, simulated or real.
- **The "just under VRR maximum" cap.** `floor(hz - hz^2/3600)` (224 at 240 Hz, 138 at 144) is a community
  estimate; we found no NVIDIA source.
- **Rate accuracy:** an absolute grid holds the rate exactly (0.000 %). MangoHud's relative sleep runs 0.003-0.007 %
  slow, NVIDIA's Reflex interval a constant 0.05 ms long (0.3 % at 60 fps, 0.5 % at 100, 0.6 % at 120).
- **Frame-to-frame jitter** (sd of the app's present intervals): ours 0.011-0.028 ms, MangoHud's 0.026-0.031 ms.
  On screen, run-to-run noise (0.14-0.69 ms under VRR) is larger than either.

## 7. VRR on KWin

- **KWin ("Automatic" policy) enables VRR only while the active window is fullscreen on that output.** A click on
  any other window, even on another screen, switches VRR off mid-game. A test window that cannot take focus
  never gets VRR. Read the CRTC's `VRR_ENABLED` property (libdrm, read-only) to know the real state rather than
  guessing from timing.
- **VRR state is per output, and one output's says nothing about another's.** With policy "Always" on one screen
  its `VRR_ENABLED` is 1 all the time. A game on the other screen, with VRR off there, then looks like a VRR game
  to anything that asks "does an output have VRR on?": the readout showed `142 Hz ±71 unstable` while that monitor
  showed a fixed 240 Hz, and the auto cap capped for the wrong screen. Find the game's output first (the
  swapchain's refresh cycle, section 1), then read that output's state. Two screens in the same mode cannot be
  told apart this way: there the one with VRR on is taken, which is right with KWin's default policy (VRR only for
  the active fullscreen window) and wrong when the other one is on "Always".
- **A monitor's refresh counter counts refresh cycles, not frames.** Inside the VRR range they are the same. They
  differ when VRR is off on that screen (the panel runs at the mode's rate), when frames tear in (below), and below
  the minimum, where the panel is refreshed without new frames. What the panel does is inferred here from our own
  screen times and the driver's source; we did not read the monitors' counters ourselves.
- **NVIDIA under Linux has no low-framerate compensation; the display engine re-scans at the floor.** Neither KWin
  6.8.2 nor nvidia-drm / nvkms 620.70 multiplies frames (KWin: a FIXME in `renderloop.cpp`; nvkms: the head runs
  one-shot with a hardware MIN_REFRESH timer of 1 / (EDID minimum), `nvkms-vrr.c`, `nvkms-evo3.c`). What happens
  instead, measured from our own screen times:
  - 20.83 ms (48 Hz floor) after the last refresh **started**, the previous frame is scanned out again, and again
    every 20.83 ms while nothing comes.
  - A FIFO or MAILBOX frame that arrives during such a scan waits for its end (0.92-0.99 of a scan-out after the
    scan started: the mode's active lines). So no such frame reaches the screen between floor and about floor +
    one scan-out after the previous one.
  - A 45 fps MAILBOX cap (22.2 ms) therefore reaches the screen alternating 19.4 / 25.0 ms on the 240 Hz mode
    (25.0 = 20.83 + 4.17) and 17.7 / 26.9 ms on the 165 Hz mode (20.83 + 6.06); a 40 fps cap mostly at 26.9 ms
    with a 19.7 ms frame every fourth; 30 fps mostly at 33.3 ms (52-82 % of the frames within 1 ms of it). A
    steady game is shown unevenly: judder that is not the game's.
  - **IMMEDIATE frames tear in instead of waiting.** KWin flips them asynchronously under VRR (fullscreen): the
    same 45 fps cap with IMMEDIATE reaches the screen every 22.2 ms, evenly, 1.4 ms into the re-scan; and at
    400 fps all frames get screen times 2.5 ms apart on the 240 Hz mode. A torn-in frame starts no refresh, so
    the panel then runs at the floor rate with an occasional short refresh (45 fps: four refreshes per three
    frames), and above the maximum only the first frame after each scan-out starts a new one (400 fps: every
    second frame, 200 refreshes a second, not 240).
  - The panel's refresh intervals at 30 fps are 20.8 ms and 12.5 ms: 48 and 80 Hz, 60 refreshes a second. At
    45 fps (MAILBOX): 19.4, 20.8 and 4.2 ms. A counter that measures refresh cycles then reads anything between
    the floor and the maximum. The
    same model gives the numbers users read off their monitors' counters on NVIDIA under Linux (user reports in
    the NVIDIA developer forum threads 216567 and 379210, other monitors, not checked by us): 27 fps alternating
    48 and 61 Hz on a 48-144 Hz panel (1 / (37.0 - 20.8 ms) = 62 Hz); 30 fps shown as 110-130 Hz on a 40-165 Hz
    panel (1 / (33.3 - 25 ms) = 120 Hz) and as 175 Hz on a 32-175 Hz panel (the frame waiting for the re-scan);
    on an 80-280 Hz panel 70 fps shown as 280 Hz and 80 fps jumping between 80, 112 and 280 Hz
    (1 / (12.5 - 3.6 ms) = 112 Hz).
  - Windows drivers and amdgpu (below-the-range frame multiplication, `freesync.c`) do real LFC and show clean
    multiples instead. Not modelled here: untested.
- **KWin adds refreshes of its own in a few cases.** Cursor-only commits flip the screen without a game frame; with
  a game above 30 fps they are held up to 1 / (EDID minimum + 2) = 20 ms or merged into the game's commit, below
  that they go out at once. Repaints of other windows are held 33 ms behind a fast active window (KWin 6.8.2
  `renderloop.cpp`, `compositor.cpp`). A test window that is not the active one on a VRR screen had its frames
  shown 26-38 ms apart at a 141 fps cap. At a 30 fps cap 8-23 % of the frames came one scan-out late (29 / 37 ms
  pairs on the 240 Hz mode), probably such an extra refresh just before them. A game's own display times show
  only the delay, never the extra refresh.
- **DDC is no ground truth for the refresh rate.** VCP 0xAE (vertical frequency) on the 165 Hz screen read a
  constant 165.20 Hz on the idle desktop and during a 100 fps VRR run (other rates not sampled), and the 240 Hz
  screen does not implement it. Polling it (ddcutil, 8 reads a
  second) made frames arrive 27-47 ms late on that screen. nvidia-drm gives no vblank counter either
  (`vblank=0`), so the only checks are our own screen times and, by eye, the monitor's on-screen counter.
- **Another output's activity can disturb VRR pacing.** On NVIDIA, an animated wallpaper rendering at 15 fps on the
  second screen made every ~10th frame on the VRR screen arrive late, at multiples of 66.7 ms. The game's own
  frame times were steady. Pausing the animation restored even pacing. It was not HDR, not the cables, and not the
  other screen's VRR setting. If VRR pacing is uneven while the game is steady, look at what else renders.
- **There is no standard for "VRR stability".** Our readout counts screen-interval jumps larger than
  max(2 ms, 25 % of the median): 5 % of the frame pairs is jittery, 15 % unstable; 15 % of the frames re-scanned
  at the floor is "below range". A 1.2 ms threshold counted the
  games' normal noise. Show Hz, judge milliseconds: the same 2 ms step is 165 -> 124 Hz at 165 Hz and 60 -> 54 Hz at
  60 Hz, so a swing in Hz reads large at high refresh rates while nobody sees it. Fixed refresh can be told
  apart from VRR by screen intervals snapping to a refresh grid while the game's don't (try the lowest common rate
  first: a 120 Hz grid also fits 240 Hz).

## 8. Scoring the experience

- **GQI** (`1% low^2 / (60 x average fps)`) rewards raw frame rate without bound. An uncapped 975 fps run on a
  120 Hz screen scored 15.9 against about 2 for the same screen output capped. Its 60 fps reference ignores the
  display.
- **Use what reached the screen.** A V-Sync queue hides a 30 ms CPU hitch from the screen cadence: only
  `MsAnimationError` shows it. A 100 ms freeze moves screen and simulation together, so the animation error stays
  about 0. Detecting stutter needs both signals.
- **One missed refresh is judder, not a hitch.** A frame shown for exactly two refreshes (90 fps on 120 Hz) must
  not count as a stutter, or judder is penalised twice.
- **Report consistency separately from frame rate.** Players mean "frames come evenly" by smooth. A score that also
  rewards frame rate makes a steady 60 fps look like a defect. presentmon-linux showed a pacing score (judder and
  stutters only) next to the overall one, until both gave way to the VRR readout (2026-11-13).
- **Pacing needs its own scale.** Judder and stutter weighed lightly inside an overall score (fine next to frame
  rate and latency) compress a standalone pacing score: a visibly juddery 12/21 ms alternation still scored 89.
  At 3x it scores 67, against 89-95 for the same game evenly paced.
- **The 1% low / average ratio misses alternation.** Two runs of one game, one alternating 12/21 ms and one even, both
  read 0.71 on present times. Only screen intervals and animation error separate them.
- **Perception research gives anchors, not a full model.**
  - QoE is about linear in frame time and flattens above 75-90 fps.
  - Swings of about 2 ms go unnoticed.
  - Spike size matters, not frequency. Spikes under about 50 ms are acceptable, 150 ms or more hurt.
  - ITU-T G.1072 gives an input-delay curve.

  No study weighs smoothness against latency. That weight is a design choice; say so. Formula, citations and
  validation of the removed experience score: `docs/ARCHITECTURE.md` 3.4.3 as of commit `cfd545a`.

## 9. Measuring well

- **Latency on a composited fixed-refresh window varies by up to ~12 ms between runs.** One `DXVK_FRAME_RATE` run
  read 22 ms, the repeat 10. Compare medians of 3 runs. Two causes were measured (2026-12-13, KWin, 120 Hz fixed
  refresh, RTX 5070 Ti, 620.85.02):
  - **A frame rate that divides the refresh rate keeps one refresh phase for a whole run.** A frame waits for the
    next refresh, 0 to one refresh interval depending on where in the interval it was presented. At exactly 60 fps
    on 120 Hz every frame of a run lands at the same place: three runs read 6.4, 9.4 and 12.6 ms, each constant to
    0.1 ms. A cap whose interval is slightly off (NVIDIA's Reflex interval, 0.05 ms long) drifts through all phases
    in seconds and reads 7 to 15 ms within one run. Neither compares with the other. Use a frame interval of
    (k + 0.19) refresh intervals: every run then covers all phases every 100 frames (`beat_cap` in
    `tests/e2e/test_fg_cap.py`).
  - **The compositor sometimes takes a window's frames much earlier before the refresh, for a whole run.** Shown
    time = the first refresh at least L after the driver has the present. L depends on how the window presents:
    2 ms for one present every 18 ms, 3.5-3.9 ms for two evenly spaced, 5 ms for two back to back (a frame
    generator's burst). About one run in 12 (16 of 200), L is 1 to 10 ms higher from the run's first frame to its
    last, and after the highest ones (14-17 ms) falls back over the next two runs (about 20 s), although those
    are other processes: the whole latency distribution moves up by up to 12 ms, continuously, not in refresh
    steps. 9 of the 16 were runs that capped themselves with no layer cap, 7 were under the layer's cap. So it
    is desktop state, not the cap; the cause inside KWin was not looked for. One run in about 40 read 0.9 ms low
    instead. A median of 3 fails when two runs of one side are in such an episode, and a median of 5 failed once
    when three were. Run the two sides of a comparison in turn (a, b, a, b, ...), not in two blocks, five runs
    each, measure L in every run (5th percentile of shown time - the driver's end of the present) and take the
    median of the three runs of each side with the lowest L (section 6, "Run to run"). Picking runs would hide a
    difference that shows in some runs only, so also compare a number no compositor is in, on the worst run: the
    frame's start to the driver's end of the present's queue operations (`MsRenderPresentLatency` + the present's
    start - the frame's start). It repeats to 0.01 ms.
- **Keep test windows from disturbing the desktop.** Proton test windows without a Steam app ID get the class
  `steam_proton`: give them a window rule, or they open on the main screen. A covered or unfocused test window
  never gets VRR.
- **`MANGOHUD_CONFIG` replaces the user's MangoHud config file** (unless `read_cfg` is in it). To compare against
  MangoHud's limiter alone: `MANGOHUD=1 MANGOHUD_CONFIG=no_display,fps_limit=N,fps_limit_method=late|early`.
- **Use a test app whose frames have a known cause.** `vk_truth` logs its own timestamps for every frame
  (`--log`). It can cap itself (`--fps`), add CPU/GPU load (`--cpu-ms`, `--gpu-ms`), periodic hitches
  (`--stutter-every N --stutter-ms M`) and random jitter (`--jitter-ms J`), and use Reflex (`--ll2`). Validate a
  metric against those known causes before trusting it on a game.

## AMD / Mesa

Measured on a Radeon RX 9070 XT with RADV (Mesa 26.3.3) under KWin's virtual backend, a 60 Hz output without VRR. **Not
measured:** a real AMD-driven screen, VRR, a real game, an older AMD generation, and the other Mesa drivers (ANV, NVK),
which share the window system code but were not run. Items marked *(source)* were read in Mesa's source, not measured.

- **What RADV's present timing gives on Wayland:** `QUEUE_OPERATIONS_END` + `IMAGE_FIRST_PIXEL_OUT`; no absolute or
  relative target times. Only complete reports, no partial results *(source)*. On Xwayland there are no display times,
  as on NVIDIA.
- **One time domain, two clocks.** RADV offers only `VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT` (ID 0). For
  `QUEUE_OPERATIONS_END` it is the GPU timestamp in nanoseconds (14.3 s away from CLOCK_MONOTONIC in our run), for
  `IMAGE_FIRST_PIXEL_OUT` it is CLOCK_MONOTONIC (30 ns away). Calibrate each stage on its own; one offset for both puts the
  ready time seconds off.
- **Mesa does not report v1 present IDs.** Its timing reports carry only IDs given through `VkPresentId2KHR`; an
  app's `VkPresentIdKHR` IDs come back as 0. NVIDIA reports both. An app with v1 IDs (as DXVK 2.x) got a display time on
  0 of 80 frames. On every driver but NVIDIA's the layer now adds `PRESENT_ID_2` to such a swapchain and sends the app's
  IDs as `VkPresentId2KHR`: 63 of 64 (the last was still on its way). The app's `vkWaitForPresentKHR` still works.
  `PRESENTMON_PRESENT_ID1=keep|convert` forces either behaviour.
- **Taking reports out of order overwrites ready times.** `vkGetPastPresentationTimingEXT` in Mesa makes the
  `QUEUE_OPERATIONS_END` times it returns strictly increasing: `MAX2(time, newest returned + 1)`, with the comment "we
  always retire in-order" (`wsi_common.c`). With `ALLOW_OUT_OF_ORDER_RESULTS` that does not hold. In mailbox and
  immediate the displayed frame's report comes after those of the frames that replaced it, so its ready time becomes a
  later present's + 1 ns, 1-6 ms too late at 1000 fps. The display time is right. It hit nearly every displayed frame.
  The effect was worse than a wrong `ready` column: the GPU timer gave that frame the GPU work of the next ones, which
  then had none (14,692 rows without GPU data in one uncapped 3 s run, now 1). On one queue a present cannot end after a
  later one, so the layer recognises these times, drops them (`kFrameReadyReplaced`) and uses the end of the frame's own
  GPU work.
- **AMD Anti-Lag is the Reflex counterpart.** RADV sleeps inside the game's `vkAntiLagUpdateAMD` at the start of each
  frame and honours `maxFPS` there. The layer's cap goes into that `maxFPS` while the game uses Anti-Lag. With `vk_truth
  --anti-lag` and a 100 fps cap: 99.99 fps, interval deviation 0.02 ms, 8.9 ms slept in the app's update and 0.04 ms in
  the present; the app's own lower maxFPS (50) stays. Two limits: maxFPS is whole frames per second (a fractional cap
  stays at the present), and RADV spaces frames from the previous frame start, not on an absolute grid *(source)*.
  vkd3d-proton 3.0+ is said to use the extension when a game turns Anti-Lag on; not checked, and no game was tried.
- **GPU columns agree with the app's own timestamps** to 0.006 ms (median) at 3, 8 and 10 ms of GPU work.
- **A light GPU load takes longer than calibrated.** `vk_truth --gpu-ms 3 --fps 60` really runs 5.2 ms: the card drops
  to about 1.75 GHz, from 3.4 GHz in the calibration. Uncapped it is 2.9 ms. That is the GPU, not the measurement.
- **Without present timing** (Mesa before 26.1), display columns read NA and the VRR readout stays empty. Frame times and
  the frame cap work: every present gets a CPU-side record in the CSV and the overlay. GPU columns need a ready time, so
  they stay empty too.

**The live tests on a 60 Hz output.** These failed here and assume a faster screen, so they should fail on
any GPU at 60 Hz:
- `test_csv_truth` `test_fifo`, `test_v1_metrics` and `test_v2_metrics`, and `test_mangohud`: the last FIFO frames have no
  display time. Their reports come up to 50 ms after the present, and the layer waits 30 ms (`kTeardownWaitMs`) when the
  swapchain goes. With 80 ms the three `test_csv_truth` ones pass. A 60 Hz screen loses its last two frames this way.
- `test_lifecycle` `KillNine` (wants over 200 frames in 2.5 s), `test_proton` `test_frame_capped_immediate` and the V-Sync
  comparisons of `test_cap` (100 fps does not fit).

`test_load`'s two `--gpu-ms` checks fail for the clock reason above.
