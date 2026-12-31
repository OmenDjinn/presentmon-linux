// SPDX-License-Identifier: MIT
// Frame cap: a precise frame limiter for the layer's present hook, and the policy that decides how a cap is
// enforced (docs/ARCHITECTURE.md, 3.1.2; research summary in the same section).
//
// The limiter keeps an absolute deadline grid (DXVK / vkd3d-proton style): deadline k+1 = deadline k + T, so
// oversleeping never accumulates and the long-run rate is exact. It differs where the research pointed to:
//   * Timer slack: Linux delays a normal thread's timer by up to 50 us (its timer slack). The wait sets the
//     calling thread's slack to 1 ns for the sleep and restores it right after (the thread belongs to the app).
//   * Sleep, then spin: clock_nanosleep(TIMER_ABSTIME) until deadline - margin, then PAUSE until the deadline.
//     The margin adapts to the measured wake-up lateness: 1.5 x p99 + 20 us, within [30 us, min(1 ms, T/4)].
//   * No catch-up burst: a frame that comes later than the deadline by more than a small tolerance (wake-up
//     noise) re-anchors the grid at now + T instead of keeping the old grid (RivaTuner's async; with clock sync,
//     RivaTuner's back edge sync, it waits for the grid's next tick instead). DXVK keeps up to one interval of
//     catch-up, which keeps the average rate but makes the next frame short: under VRR that short frame is a
//     refresh-rate jump (what the VRR verdict counts as uneven).
//   * The first frame after (re)anchoring passes without waiting.
// No locks are held while waiting; presents to one swapchain are externally synchronized (Vulkan), so one
// limiter per swapchain needs none.
#pragma once

#include <cstddef>
#include <cstdint>

namespace pml::layer {

// Time source and waiting primitives (tests use a fake).
class WaitClock
{
public:
	virtual ~WaitClock() = default;
	virtual uint64_t now() = 0;                    // CLOCK_MONOTONIC ns
	// May return late (or, for a fake, at any time >= now). False: the thread could not sleep at all (a sandbox
	// refused both clock_nanosleep and nanosleep); the limiter then spins the rest of the interval.
	virtual bool sleepUntil(uint64_t deadlineNs) = 0;
	virtual void relax() = 0;                      // one spin step
};

// CLOCK_MONOTONIC, clock_nanosleep(TIMER_ABSTIME) with the thread's timer slack at 1 ns during the sleep (relative
// nanosleep when the absolute sleep is refused), PAUSE.
WaitClock &systemWaitClock();

struct LimiterStats
{
	uint64_t frames = 0;          // wait() calls with a cap
	uint64_t waits = 0;           // ... that actually waited
	uint64_t reanchors = 0;       // late frames that moved the grid (async)
	uint64_t skippedTicks = 0;    // clock ticks late frames missed (clock sync)
	uint64_t lastWaitNs = 0;
	double meanWaitNs = 0;        // exponential average over ~1 s of frames
	uint32_t marginNs = 0;        // current spin margin
	uint32_t releaseP99Ns = 0;    // p99 of (release - deadline) over the last 128 waits: the limiter's precision
	uint64_t sleepFailures = 0;   // sleeps that could not happen (spun instead)
};

class FrameLimiter
{
public:
	static constexpr uint64_t kInitialMarginNs = 200'000;
	static constexpr uint64_t kMinMarginNs = 30'000;
	static constexpr uint64_t kMaxMarginNs = 1'000'000;
	static constexpr uint64_t kMaxCatchUpNs = 500'000;   // lateness kept on the grid (min with T/8)
	static constexpr uint64_t kMaxIntervalNs = 1'000'000'000;  // setInterval clamps: never hold a present > 1 s

	explicit FrameLimiter(WaitClock &clock);

	// 0 = no cap. A changed interval re-anchors the grid. Clamped to kMaxIntervalNs.
	void setInterval(uint64_t intervalNs);
	uint64_t interval() const { return intervalNs_; }
	// Re-anchor (swapchain recreated, method changed): the next wait() passes.
	void reset();
	// What a frame later than its deadline (by more than wake-up noise) does: false (async, RivaTuner's default) the
	// next interval starts from it, the cadence carries on from the late frame; true (clock sync, RivaTuner's back
	// edge sync) it waits for the next tick of the grid, skipping the ticks it missed, so frames keep starting on one
	// clock (phase-locked: for fixed refresh and scanline-sync-like use), at up to an interval more after a hitch.
	void setClockSync(bool on) { clockSync_ = on; }
	bool clockSync() const { return clockSync_; }

	// Holds the calling thread until this frame's deadline. Returns the time waited (ns).
	uint64_t wait();

	// The deadline the next wait() holds to; 0 while not anchored (the next wait() then passes).
	uint64_t nextDeadline() const { return intervalNs_ && anchored_ ? nextNs_ : 0; }

	LimiterStats stats() const { return stats_; }

private:
	void noteWake(uint64_t sleptUntil, uint64_t wokeAt);
	void noteRelease(uint64_t deadline, uint64_t releasedAt);

	WaitClock &clock_;
	uint64_t intervalNs_ = 0;
	uint64_t nextNs_ = 0;
	bool anchored_ = false;
	bool clockSync_ = false;
	uint64_t marginNs_ = kInitialMarginNs;
	static constexpr size_t kSamples = 128;
	uint32_t wakeLate_[kSamples] = {};     // sleep return - requested time
	uint32_t releaseLate_[kSamples] = {};  // release - deadline
	size_t wakeCount_ = 0;
	size_t releaseCount_ = 0;
	LimiterStats stats_;
};

// ---- Predictive edge sync (pml::CapPlacement::Predictive) ------------------------------------
//
// Front edge sync (FrameLimiter::wait() before the driver's present) gives even present intervals whatever the
// game's CPU work per frame, but a frame starts up to a whole interval (DXVK: two) before its present slot: its work
// is done early and the finished frame waits, showing old input. Back edge sync (the wait after the present) starts
// every frame on the grid instead, so the work's variation shows in the present intervals (1 % and 0.1 % lows).
// Predictive edge sync keeps the front edge wait and also delays the release of the game's next frame to
//     the next present deadline - lead,
// so frames reach their present shortly before their deadline: even present intervals as front edge, latency close
// to back edge when the work is steady.
//
// The lead is a controller on the slack each present arrives with (its deadline - its arrival; negative: late),
// not a model of the frame: the frame a release starts is presented one slot later in a native game (the game thread
// presents) but two under DXVK (its latency event lets the game start frame n+1 once frame n-1 is released), and
// the slack tells either the same thing: how much later frames could start.
//   * It starts at one interval (target = the current deadline: no delay, front edge).
//   * Slow release: after each window of about a second (round(1 s / T) presents within [32, 256]) with no late
//     present, the lead shrinks by half of (the window's smallest slack - the margin): towards the lead at which the
//     slowest frame of the window would have arrived just `margin` before its deadline, half the way per window
//     (counted from at most one interval: a larger lead delayed nothing, so the slack was measured at one). Half
//     steps because work measured while the thread never sleeps runs faster than right after a long delay (measured:
//     the first frame after a full step from 10 ms of slack missed by 0.6 ms).
//   * DXVK: while a frame waits in DXVK's queue ahead of its submit thread, that thread calls the present right
//     after the previous one, so every present arrives a whole interval early (slack ~T - 0.2 ms) however late the
//     game started; the slack only follows the release once the delay has drained that queue (measured with DXVK
//     3.1.1: below a lead of 0). The half steps get there in about 6 s (lead -4 ms at work 1-5 ms, 100 fps). The
//     drain itself costs one late frame, once: when the frame age falls below one interval the pipeline loses a
//     slot, and the game thread waits one extra interval for it (measured: one 20 ms game step, two presents
//     12.5 ms apart). No controller avoids that: a queued frame of latency goes only with a slot without a new
//     frame. A late present that raises the lead past the queue's edge refills it, and the next descent pays again.
//   * Slew: the lead moves down towards that goal by at most max(50 us, T/64) per present. A lower lead starts
//     the next frame later, which lengthens the game's own frame step (its simulation time) once by the change: in
//     one step a 4.6 ms jump (measured), slewed at most T/64 per frame (0.16 ms at 90 fps), within the noise.
//   * Fast attack: a late present raises the lead at once to (the smallest lead of the last 3 presents, the one its
//     frame may have started under) + lateness + margin, and starts a new window. A hitch longer than the interval
//     thus gives front edge sync until a window passes; a game slower than the cap is never delayed.
//   * Margin: 500 us + 1/8 of the window's slack spread (the work's variation), at most a quarter interval
//     (200 us left a window's smallest slack at 0.2 ms, too close for scheduling noise).
//   * Bounds: [-T, 2T] (a delay of at most two intervals; >= T delays nothing).
// Window, margin and bounds are design choices, checked with tests/e2e/test_cap.py (docs/ARCHITECTURE.md 3.4.2).
// Prior art: Special K's "delay bias" splits its wait around the frame by a fixed, hand-set share; Reflex and
// LatencyFleX predict the frame's time from measurements but pace frame starts only.
class EdgePredictor
{
public:
	static constexpr size_t kMinWindow = 32;
	static constexpr size_t kMaxWindow = 256;
	static constexpr int64_t kBaseMarginNs = 500'000;

	void reset() { intervalNs_ = 0; }
	// A present arrived slackNs before its deadline (negative: after it), at a cap of intervalNs. A changed interval
	// starts over (no delay).
	void add(int64_t slackNs, uint64_t intervalNs);
	// The next frame's release at a cap of intervalNs: next deadline - lead. One interval (no delay) until a present
	// at that cap was seen; a lead of one interval or more delays nothing.
	int64_t lead(uint64_t intervalNs) const { return intervalNs_ == intervalNs ? lead_ : int64_t(intervalNs); }
	uint64_t windowsDone() const { return windows_; }
	uint64_t latePresents() const { return late_; }
	int64_t lastWindowMinNs() const { return lastMin_; }   // the last completed window's smallest slack

private:
	int64_t margin(int64_t spread) const;

	uint64_t intervalNs_ = 0;
	int64_t lead_ = 0;
	int64_t goal_ = 0;            // where the slow release takes the lead (slewed)
	int64_t recent_[3] = {};      // the lead at the last 3 presents
	uint64_t presents_ = 0;
	int64_t windowMin_ = 0, windowMax_ = 0;
	size_t windowCount_ = 0;
	uint64_t windows_ = 0;        // slow-release windows completed
	uint64_t late_ = 0;           // late presents (fast attacks)
	int64_t lastMin_ = 0;
};

// Predictive edge sync's delay of a frame's release: sleeps (no spin) until targetNs, with the thread's timer slack
// lowered as for the limiter. Nothing when the target is not in the future or more than maxNs away (a stale
// target). Returns the time waited (ns).
uint64_t delayUntil(WaitClock &clock, uint64_t targetNs, uint64_t maxNs);

// ---- Does the timing-poll hold block presents? ------------------------------------------------
//
// The late cap can hold DXVK's frame thread in its vkGetPastPresentationTimingEXT poll. DXVK makes that call under a
// mutex; up to 3.1.x only FIFO presents took the same mutex, since 3.2 every present does. The hold then keeps the
// next frame, already finished, from being presented, and costs latency instead of saving it (docs/FINDINGS.md 5).
// No version is asked: the presenting thread shows it. It submits the frame's last work right before it presents, so
//   * a submit made before a hold ended, with its present right after that end, waited for the hold: blocked;
//   * a present that arrives while a hold is running proves that the hold blocks nothing.
// Presents that say neither (no hold since the submit, a hold too short to tell) change nothing. A game that presents
// only between holds is not blocked by them and keeps the hold.
class HoldBlockProbe
{
public:
	static constexpr uint32_t kBlockedInARow = 8;
	static constexpr uint64_t kMinBlockedNs = 500'000;      // (min with T/8) a submit-to-present gap that counts
	static constexpr uint64_t kMaxReleaseNs = 1'000'000;    // hold's end to the blocked present (a mutex hand-over)
	static constexpr uint64_t kMinInsideNs = 200'000;       // into a running hold: past a present that raced its start

	// A present that started at arrivalNs. lastSubmitNs: the presenting thread's last queue submission (0: none).
	// holdStartNs / holdEndNs: the last hold; end < start while it is running (0, 0: none yet). True once, when the
	// presents are found to be blocked.
	bool onPresent(uint64_t arrivalNs, uint64_t lastSubmitNs, uint64_t holdStartNs, uint64_t holdEndNs,
	               uint64_t intervalNs);
	bool blocks() const { return blocked_ >= kBlockedInARow; }

private:
	uint64_t lastArrivalNs_ = 0;
	uint32_t blocked_ = 0;   // blocked presents in a row
};

// ---- Policy ---------------------------------------------------------------------------------

// Valid caps (the CLI, the GUI and PRESENTMON_FPS_CAP accept the same range); a control block value outside it
// counts as no cap (Fixed) or no upper bound (Auto).
inline constexpr double kMinCapFps = 1.0;
inline constexpr double kMaxCapFps = 10000.0;

// What the auto cap and the VRR readout know about the game's output (from DRM: CRTC VRR_ENABLED, mode refresh,
// EDID range, the card's driver; pml::pickOutput finds the output).
struct AutoCapInfo
{
	int vrr = 0;               // the game's output: 0 unknown, 1 VRR on, 2 VRR off (or off on every output)
	double refreshHz = 0;      // its mode refresh (the VRR maximum); 0 = unknown, also when the output is
	double vrrMinHz = 0;       // its EDID VRR floor
	bool floorRescan = false;  // pml::rescansAtVrrFloor: the display engine re-scans by itself at the floor
};

// Cap just under the VRR maximum: floor(hz - hz^2/3600) (224 at 240 Hz, 138 at 144, 116 at 120). Community
// estimate of NVIDIA's Reflex + G-SYNC cap (no NVIDIA source; one report of 224 at 240 Hz fits it); 0 below 30 Hz.
double vrrAutoCap(double refreshHz);

// The cap in force for a control setting: Fixed -> fps; Auto -> vrrAutoCap of the VRR output (min with fps when
// set), nothing while VRR is off or unknown. 0 = no cap. fps outside [kMinCapFps, kMaxCapFps] counts as unset.
double effectiveCapFps(uint32_t mode, double fps, const AutoCapInfo &info);

// NV_low_latency2 interval for a cap: ceil(1e6 / fps) us (never faster than the cap); 0 for no cap.
uint32_t capIntervalUs(double fps);
// What the layer sends down: the app's own interval raised to the cap's (a game's own cap stays if lower fps).
inline uint32_t mergedIntervalUs(uint32_t appUs, uint32_t capUs) { return appUs > capUs ? appUs : capUs; }

// VK_AMD_anti_lag maxFPS for a cap: whole frames per second only (the field is an integer). A cap within 0.001 fps of
// a whole rate gives it; any other (59.94) gives 0, and the cap stays at the present instead of running 1 fps off.
uint32_t antiLagFps(double fps);
// What the layer sends down: the app's own maxFPS when it is lower (0 = the app has none).
inline uint32_t mergedAntiLagFps(uint32_t appFps, uint32_t capFps)
{
	return appFps && (appFps < capFps || !capFps) ? appFps : capFps;
}

} // namespace pml::layer
