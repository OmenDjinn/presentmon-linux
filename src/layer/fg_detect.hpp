// SPDX-License-Identifier: MIT
// Frame cap and frame generation: what the layer can tell about a frame generator in the game, and where the cap may
// wait because of it (docs/ARCHITECTURE.md 3.4.2, docs/FINDINGS.md 6).
//
// The rule behind all of it: a wait inside a vkQueuePresentKHR that carries generated frames holds real and generated
// frames alike. It adds latency and, between the presents of one game frame, changes the generator's own pacing. So
// the cap paces game frames (cap / N, N = presented frames per game frame) and waits only where a game frame ends:
//   * through the game's Reflex sleep (VK_NV_low_latency2 minimumIntervalUs): the generator's sanctioned place. What
//     the driver spaces with that interval differs: the game's Reflex sleeps (interval N / cap), or every present of a
//     generator that marks its presents for the driver, as DLSS frame generation does (interval 1 / cap): FgPaceProbe;
//   * after the last present of a game frame, when all of them come from the thread that starts the game frame;
//   * nowhere, when neither is possible. The cap is then reported as not applied instead of applied badly.
//
// What the layer measures is S, the presents it sees per game frame: presents counted between the game's Reflex sleeps
// (ticks). S = 1 says nothing about a generator below the layer (NVIDIA Smooth Motion, lsfg-vk): its multiplier is
// invisible from here and the user sets it.
//
// None of this runs unless a cap was ever set in the process. All of it is plain state: the caller synchronizes
// (SwapchainState::fgMutex: ticks come from the game's thread, presents from the presenting one).
#pragma once

#include "pml/fg_status.hpp"
#include "pml/protocol.hpp"

#include <cstdint>

namespace pml::layer {

// Hints from the process environment, read once.
struct FgHints
{
	bool smoothMotionEnv = false;    // NVPRESENT_ENABLE_SMOOTH_MOTION is exactly "1"
	bool smoothMotionBelow = false;  // ... and nothing puts NVIDIA's present layer above this one
};

// VK_INSTANCE_LAYERS lists layers top (nearest the app) first. NVIDIA's layer named before this one is above it: the
// layer then sees Smooth Motion's presents and the hint says nothing about the layout.
FgHints parseFgHints(const char *smoothMotion, const char *instanceLayers);
FgHints fgHintsFromEnvironment();

// The presenter thread of FSR 3 frame generation ("AMD FSR Presenter Thread", FidelityFX SDK
// FrameInterpolationSwapchainVK.cpp; Linux keeps 15 characters of a thread's name).
bool fgIsGeneratorThreadName(const char *name);

// A counted S, handed from a swapchain to the one that replaces it (VkSwapchainCreateInfoKHR::oldSwapchain): a
// resolution change must not cost 48 game frames of counting again. 0 = nothing. freshNs: the last tick that
// confirmed it; the new swapchain keeps that age.
uint64_t packFgCarry(uint32_t s, bool sameThread, bool even, uint64_t freshNs);

struct FgVerdict
{
	pml::FgLayout layout = pml::FgLayout::Unknown;
	pml::FgConf conf = pml::FgConf::None;
	pml::FgSource source = pml::FgSource::Observed;
	uint32_t s = 0;                 // counted presents per game frame (0: not counted)
	bool sameThread = false;        // ... all from the thread that calls the Reflex sleep
	bool even = false;              // ... evenly spaced
	bool ticksFresh = false;        // the game called its Reflex sleep within kTickFreshNs
	bool ticksOnPresentThread = false;
	bool generatorThread = false;   // the presenting thread is a frame generator's presenter thread
	bool oscillating = false;
	bool smoothMotionHint = false;
	// More presents in the window in progress than s allows: s is about to change. Only with fresh ticks (without them
	// the window does not end and says nothing).
	bool overfull = false;
};

class FgClassifier
{
public:
	static constexpr uint32_t kWindowTicks = 16;        // game frames per counting window
	static constexpr uint32_t kMaxS = pml::kCapMaxFgMultiplier;
	// Presents a window may be off n * 16 by. A window with presents from another thread than the tick's may be off by
	// one game frame's presents (n) when that is more: they are not ordered against the ticks (evaluate()).
	static constexpr uint32_t kCleanSlack = 2;
	// Presents a window in progress may be ahead of the counted S by. More than a presenting thread flushes at once
	// after a hitch (D3D's default of 3 queued frames), fewer than a generator switched on adds in 5 game frames at 2x
	// (3 at 3x, 2 at 4x). A window that ends within them starts the comparison again: 9, 5 and 3 game frames at worst.
	static constexpr uint32_t kOverfullSlack = 4;
	static constexpr uint32_t kLockWindows = 3;         // equal clean windows in a row before S counts
	static constexpr uint32_t kLockWindowsUnstable = 6; // ... while the count keeps changing
	// Unclean windows in a row that end a counted S: with more presents than counted, or a number that rounds to
	// another S.
	static constexpr uint32_t kNoisyDropWindows = 4;
	// Windows an open count keeps the waits out of the present for. More than a count takes while it keeps changing
	// (kLockWindowsUnstable); after them presents and Reflex calls that fit no whole number are not a generator's.
	static constexpr uint32_t kSettleWindows = 8;
	static constexpr uint64_t kTickFreshNs = 500'000'000;       // as the cap's "Reflex in use" (kReflexRecentNs)
	static constexpr uint64_t kLockKeepNs = 5'000'000'000;      // a counted S outlives the ticks by this much
	// A counted generation keeps the waits out of the present for this long after the game's last Reflex call
	// (verdict()). A design choice, not measured: longer than a loading screen or a menu that stops the calls is
	// expected to last, short enough that a game whose generation and Reflex were both switched off gets its cap back.
	static constexpr uint64_t kSeenKeepNs = 30'000'000'000;
	static constexpr uint64_t kUnstableSpanNs = 10'000'000'000; // more than 3 changes of S within it: unstable

	// A new swapchain. carry: carry() of the swapchain it replaces (0: none).
	void reset(const FgHints &hints, uint64_t carry, uint64_t nowNs);

	// The game's Reflex sleep returned on thread tid: a game frame starts.
	void onTick(uint64_t nowNs, uint32_t tid);
	// A present on thread tid. Returns whether the presenting thread changed (then: setGeneratorThread).
	bool onPresent(uint64_t nowNs, uint32_t tid);
	void setGeneratorThread(bool yes) { generatorThread_ = yes; }

	FgVerdict verdict(uint64_t nowNs) const;
	// The last onTick (0: none yet on this swapchain).
	uint64_t lastTickNs() const { return lastTickNs_; }
	// For the swapchain that replaces this one (0 while nothing is counted).
	uint64_t carry() const;

private:
	void openWindow();
	void evaluate(uint64_t nowNs);
	void startSettling();
	void noteChange(uint64_t nowNs);
	bool unstable(uint64_t nowNs) const;
	bool ticksFresh(uint64_t nowNs) const;
	uint64_t tickGapNs() const;

	FgHints hints_;
	bool generatorThread_ = false;
	uint32_t presentTid_ = 0;
	uint32_t tickTid_ = 0;
	uint64_t lastTickNs_ = 0;
	uint64_t lastPresentNs_ = 0;

	// Counting window: opened by a tick, evaluated at the 16th tick after it.
	bool winOpen_ = false;
	uint32_t winTicks_ = 0;
	uint32_t winPresents_ = 0;
	// Presents that did not come from the tick thread, and ticks that came from another thread than the one before.
	uint32_t winOtherThread_ = 0;
	// Time between the last ticks, a ring that a pause in the ticks empties: the game's recent frame time (tickGapNs).
	uint32_t tickGapsUs_[kWindowTicks] = {};
	uint32_t tickGapCount_ = 0;
	uint32_t tickGapPos_ = 0;
	static constexpr uint32_t kMaxGaps = 128;
	uint32_t gapsUs_[kMaxGaps] = {};              // spacing of the window's presents
	uint32_t gapCount_ = 0;

	uint32_t cand_ = 0;
	uint32_t candStreak_ = 0;
	uint32_t lockedS_ = 0;                        // 0: not counted
	bool carried_ = false;
	uint32_t sameVotes_ = 0;                      // 0..4, >= 2: the presents come from the tick thread
	uint32_t evenVotes_ = 0;                      // 0..4, >= 2: evenly spaced
	uint32_t noisyStreak_ = 0;
	uint64_t lockFreshNs_ = 0;                    // the last tick while counted
	// The count is open and something presents more often than the game calls Reflex: waits in the present stay off,
	// for kSettleWindows windows at most. Once those are spent it takes a count to open again.
	bool settling_ = false;
	bool settleSpent_ = false;
	// No window with a present has ended since the game's Reflex calls started, or came back after a pause: nothing
	// says yet how many presents a game frame has, so nothing waits in a present (verdict()). A game without a
	// generator runs its first 16 game frames without the wait. Measured without this (docs/FINDINGS.md 6): the wait
	// reached 10 presents of a 2x generator before the count noticed, and a presenter that paces on the game's own
	// frame time kept that slowdown for 5 s.
	bool untried_ = true;
	uint32_t settleWindows_ = 0;
	bool overfull_ = false;                       // more presents in the window so far than the counted S allows
	bool generationSeen_ = false;                 // S >= 2 was counted and S = 1 not since: see verdict() (kSeenKeepNs)
	bool hintVoid_ = false;                       // S >= 2 was counted: the Smooth Motion hint is not the whole story
	uint64_t changeNs_[4] = {};                   // the last changes of S
};

// The presents of one game frame, counted from the game's Reflex sleep: the cap waits after the last one. Only presents
// on the thread that called the sleep count as that game frame's: a present from another thread ends the counting
// until the next sleep.
class GroupGate
{
public:
	static constexpr uint32_t kOverrunClearFrames = 2;   // game frames in a row with exactly S presents that end an overrun

	// The game's Reflex sleep returned on thread tid: a game frame starts.
	void onTick(uint32_t tid)
	{
		if (synced_ && overrun_)
		{
			exact_ = count_ == perFrame_ ? exact_ + 1 : 0;
			if (exact_ >= kOverrunClearFrames)
				overrun_ = false;
		}
		count_ = 0;
		tickTid_ = tid;
		synced_ = true;
	}
	// One present on thread tid; perFrame = S. True: this is the game frame's last present, wait after it.
	bool shouldWait(uint32_t perFrame, uint32_t tid)
	{
		if (perFrame != perFrame_)
		{
			perFrame_ = perFrame;   // another count: what was seen against the old one says nothing
			overrun_ = false;
			exact_ = 0;
		}
		if (tid != tickTid_)
			synced_ = false;   // not the thread this game frame started on
		if (!synced_)
			return false;
		if (++count_ > perFrame)
		{
			// More presents than counted: the wait after the S-th one sat between a game frame's presents. S is
			// stale (the classifier takes up to two windows to drop it): no wait until game frames show exactly S
			// presents again.
			overrun_ = true;
			exact_ = 0;
			return false;
		}
		return count_ == perFrame && !overrun_;
	}
	// The presents since the last tick are not one game frame's (a pause, another interval): no wait until the next tick.
	void unsync() { synced_ = false; }

private:
	uint32_t count_ = 0;
	uint32_t perFrame_ = 0;
	uint32_t exact_ = 0;
	uint32_t tickTid_ = 0;
	bool synced_ = false;
	bool overrun_ = false;
};

// What the driver's Reflex interval (VK_NV_low_latency2 minimumIntervalUs) spaces while the layer counts several
// presents per game frame.
enum class FgPacing : uint8_t
{
	Frames,     // the game's Reflex sleeps, one per game frame: the cap's interval is N / cap
	Presents,   // every present, generated frames included: the cap's interval is 1 / cap
};

// Tells the two apart for one swapchain (docs/FINDINGS.md 6, "DLSS frame generation").
//
// The driver attributes presents to game frames by the Reflex markers (VK_NV_low_latency2, "frame attribution"): a
// generator that puts each of its presents between OUT_OF_BAND_PRESENT_START and _END markers with the game frame's
// presentID tells the driver which presents belong to one game frame. vkd3d-proton does that for DLSS frame generation,
// and the driver then spaces the presents by the interval (measured, The Witcher 3 with DLSS frame generation, NVIDIA
// 620.85.02: 16667 us gave 60.3 presents/s at 3 presents per game frame, 33333 us gave 30.3). The markers are a hint
// and no more: vk_truth sends the same ones (--framegen-oob) and the driver spaces its Reflex sleeps, as it does
// without them (--framegen --ll2). What makes the driver space presents is not known.
//
// So: the same presentID on consecutive out-of-band present markers says Presents; nothing says Frames. The timing then
// has the last word, because the rule above is inferred from one game, the specification and vkd3d-proton's source:
//   * Presents assumed, and the presents come faster than the interval allows (mean gap below kFastRatio of it):
//     the driver does not space them. Frames, and the markers are not believed again on this swapchain.
//   * Frames assumed, and the presents come exactly one interval apart (mean gap within kPinnedBand of it; a driver
//     that spaces the sleeps gives interval / S, half of it or less): Presents.
//   * ... but a game that runs at that rate for a reason of its own (its GPU, its own limiter, V-Sync) looks the
//     same. So that switch is on probation: the layer's interval is shorter now, and presents that stay as far apart
//     as before were not spaced by the driver. Frames again, and presents pinned to that one interval are not
//     believed again on this swapchain (another cap or multiplier gives another interval, and another try).
// The markers switch at once (the fourth repeated id). Each timing rule needs kSwitchWindows windows in a row, a
// window being at least kWindowPresents presents and kWindowNs, and the first window after any change of the interval
// or of the verdict is not judged (the presents queued before it are in it): 2 s at 16 presents a second or more,
// 4 windows of 8 presents below that. So a generator that marks its presents and is not spaced by them runs at up to
// S times the cap for those 2 s, once, and one without markers that is spaced by presents runs at cap / S that long.
// The numbers are design choices: the driver ran 0.4 % fast in the measurement above, the mean gap of a window is
// good to about 1 % (two timestamps 0.5 s apart, a few ms of jitter each), and a wrong switch is undone by another
// rule. Presents assumed wrongly lets the game run up to 1 / kFastRatio of the cap (5 % over) unnoticed.
// A game that is slower than the cap gives the first two rules nothing; the interval does not bind it then either.
class FgPaceProbe
{
public:
	static constexpr uint32_t kOobWindow = 16;          // out-of-band present markers per window
	static constexpr uint32_t kOobGrouped = 4;          // ... with the id of the one before: grouped (2x gives 8)
	static constexpr uint32_t kWindowPresents = 8;
	static constexpr uint64_t kWindowNs = 500'000'000;
	static constexpr uint32_t kSwitchWindows = 3;
	static constexpr double kFastRatio = 0.95;
	static constexpr double kPinnedBand = 0.03;
	// A gap this long is a pause, not pacing: the window starts again (or 4 intervals when that is longer).
	static constexpr uint64_t kPauseNs = 250'000'000;
	// What a destroyed swapchain's probe says is good for the next one on its surface this long (as FgClassifier's).
	static constexpr uint64_t kCarryNs = 5'000'000'000;

	// A new swapchain. from: the probe of the swapchain it replaces (null: none); what that one found out stays.
	void reset(const FgPaceProbe *from = nullptr);

	// A VK_LATENCY_MARKER_OUT_OF_BAND_PRESENT_START_NV marker and its presentID.
	void onOobPresent(uint64_t presentId);
	// A present. intervalUs: the Reflex interval the driver held for the cap since the present before (0: none, or the
	// cap does not go through Reflex). s: presents per game frame counted with fresh Reflex calls (FgVerdict::s), else 0.
	void onPresent(uint64_t nowNs, uint32_t intervalUs, uint32_t s);

	FgPacing pacing() const { return pacing_; }
	bool groupedPresents() const { return grouped_; }   // the generator marks its presents for the driver

private:
	void restart(bool settle);
	void closeWindow();

	FgPacing pacing_ = FgPacing::Frames;
	bool grouped_ = false;
	bool refuted_ = false;            // Presents was assumed from the markers and the timing said no
	uint32_t pinnedAtUs_ = 0;         // on probation: Presents was assumed from presents pinned to this interval
	uint32_t pinnedRefutedUs_ = 0;    // ... and that was wrong under this one: not believed again
	uint64_t oobLastId_ = 0;
	uint32_t oobCount_ = 0;
	uint32_t oobRepeats_ = 0;
	// Timing window: presents with one interval in force and S >= 2 throughout.
	uint32_t intervalUs_ = 0;
	uint64_t winStartNs_ = 0;
	uint64_t lastNs_ = 0;
	uint32_t winPresents_ = 0;
	bool settle_ = false;             // the next window is not judged (the interval just changed)
	uint32_t fastStreak_ = 0;
	uint32_t pinnedStreak_ = 0;
	uint32_t unmovedStreak_ = 0;
};

// What the cap does with a verdict and the user's settings.
struct FgPlan
{
	uint32_t usedN = 1;              // the cap paces game frames at cap / usedN
	uint32_t presentsPerFrame = 1;   // gate: presents per game frame
	bool gate = false;               // the present-side wait goes after the last present of a game frame (GroupGate)
	bool presentWaitOk = true;       // a wait in vkQueuePresentKHR is safe
	bool holdOk = true;              // ... and so are the holds on the app's frame thread
	bool earlyOk = true;             // ... and a wait before the present (front edge, predictive)
	pml::FgWhy why = pml::FgWhy::None; // presentWaitOk false: why (None: the layer names the Reflex reason)
	pml::FgStatus status;            // layout, counts and flags for the status word (the layer adds what it enforces)
};

// fgMultiplier: CapControl::fgMultiplier (0 automatic); fgLayout: pml::CapFgLayout.
FgPlan planFg(const FgVerdict &v, uint32_t fgMultiplier, uint32_t fgLayout);

// The reason named when the cap is not applied: the plan leaves the present no place to wait at (planWhy, FgPlan::why)
// and the game's Reflex sleep does not carry the interval. reflexSeen: the game called its Reflex sleep lately;
// allowReflex: the cap may use it (CapFlag kCapNoReflex not set).
pml::FgWhy fgNotAppliedWhy(pml::FgWhy planWhy, bool reflexSeen, bool allowReflex);

// The interval game frames are paced at: n / cap, at most 1 s (*clamped says so; the cap itself is at least 1 fps).
// n <= 1: exactly what the cap uses without frame generation (microseconds rounded up as capIntervalUs does,
// nanoseconds to the nearest).
// The Reflex interval takes n = 1 where the driver spaces the presents themselves (FgPacing::Presents).
uint32_t fgIntervalUs(double capFps, uint32_t n);
uint64_t fgIntervalNs(double capFps, uint32_t n, bool *clamped);

} // namespace pml::layer
