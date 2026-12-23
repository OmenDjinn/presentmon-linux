// SPDX-License-Identifier: MIT
// Frame generation and the cap (fg_detect.hpp): counting presents per game frame, the plan made from it, the gate that
// places the wait after a game frame's last present.
#include "fg_detect.hpp"
#include "frame_limiter.hpp"

#include <gtest/gtest.h>

#include <cmath>
#include <vector>

using namespace pml::layer;
using pml::CapFgLayout;
using pml::FgConf;
using pml::FgLayout;
using pml::FgSource;
using pml::FgWhy;

namespace {

constexpr uint32_t kGame = 100;       // the game's thread: Reflex sleep, and the presents of a synchronous generator
constexpr uint32_t kPresenter = 200;  // a presenter thread
constexpr uint64_t kMs = 1'000'000;

uint32_t layoutOf(CapFgLayout l) { return uint32_t(l); }
constexpr uint32_t kAuto = 0;

// The cap as without any of this.
void expectPlainCap(const FgPlan &p)
{
	EXPECT_EQ(p.usedN, 1u);
	EXPECT_EQ(p.presentsPerFrame, 1u);
	EXPECT_FALSE(p.gate);
	EXPECT_TRUE(p.presentWaitOk);
	EXPECT_TRUE(p.holdOk);
	EXPECT_TRUE(p.earlyOk);
	EXPECT_EQ(p.why, FgWhy::None);
}

// A game on a fake clock: every frame one Reflex sleep, then `s` presents.
struct Sim
{
	FgClassifier fg;
	uint64_t t = 10'000'000'000;
	uint64_t frameNs = 16 * kMs;
	uint32_t tickTid = kGame;
	uint32_t presentTid = kGame;
	bool ticks = true;
	bool burst = true;   // presents back to back at the end of the frame; else evenly spaced

	Sim() { fg.reset(FgHints(), 0, t); }

	void frame(uint32_t s)
	{
		if (ticks)
			fg.onTick(t, tickTid);
		for (uint32_t i = 0; i < s; i++)
		{
			const uint64_t at = burst ? t + frameNs - (s - i) * 100'000 : t + (i + 1) * frameNs / (s + 1);
			fg.onPresent(at, presentTid);
		}
		t += frameNs;
	}
	void frames(uint32_t n, uint32_t s)
	{
		for (uint32_t i = 0; i < n; i++)
			frame(s);
	}
	// Whole frames up to the time `atNs` at the latest.
	void until(uint64_t atNs, uint32_t s)
	{
		while (t + frameNs <= atNs)
			frame(s);
	}
	FgVerdict verdict() const { return fg.verdict(t); }
};

// Frames until the count of `s` is taken: 3 windows of 16 ticks, the first tick only opens the first window.
constexpr uint32_t kLockFrames = 3 * FgClassifier::kWindowTicks + 1;

} // namespace

// ---------------------------------------------------------------------------------------
// Hints
// ---------------------------------------------------------------------------------------

TEST(FgHints, SmoothMotionNeedsExactlyOne)
{
	EXPECT_FALSE(parseFgHints(nullptr, nullptr).smoothMotionEnv);
	EXPECT_FALSE(parseFgHints("0", nullptr).smoothMotionEnv);
	EXPECT_FALSE(parseFgHints("", nullptr).smoothMotionEnv);
	EXPECT_FALSE(parseFgHints("true", nullptr).smoothMotionEnv);
	EXPECT_FALSE(parseFgHints("11", nullptr).smoothMotionEnv);
	const FgHints h = parseFgHints("1", nullptr);
	EXPECT_TRUE(h.smoothMotionEnv);
	EXPECT_TRUE(h.smoothMotionBelow);
}

TEST(FgHints, LayerOrderFromInstanceLayers)
{
	// Top first: NVIDIA's layer named before this one sits above it.
	EXPECT_FALSE(parseFgHints("1", "VK_LAYER_NV_present:VK_LAYER_presentmon_linux").smoothMotionBelow);
	EXPECT_FALSE(parseFgHints("1", "NV_present,other,presentmon").smoothMotionBelow);
	EXPECT_TRUE(parseFgHints("1", "VK_LAYER_presentmon_linux:VK_LAYER_NV_present").smoothMotionBelow);
	EXPECT_TRUE(parseFgHints("1", "VK_LAYER_MANGOHUD_overlay").smoothMotionBelow);
	EXPECT_TRUE(parseFgHints("1", "").smoothMotionBelow);
	// Without Smooth Motion the order says nothing.
	EXPECT_FALSE(parseFgHints(nullptr, "VK_LAYER_presentmon_linux:VK_LAYER_NV_present").smoothMotionBelow);
}

TEST(FgHints, GeneratorThreadName)
{
	EXPECT_TRUE(fgIsGeneratorThreadName("AMD FSR Presenter Thread"));
	EXPECT_TRUE(fgIsGeneratorThreadName("AMD FSR Present"));   // what Linux keeps of it
	EXPECT_FALSE(fgIsGeneratorThreadName("AMD FSR"));
	EXPECT_FALSE(fgIsGeneratorThreadName("dxvk-submit"));
	EXPECT_FALSE(fgIsGeneratorThreadName(""));
	EXPECT_FALSE(fgIsGeneratorThreadName(nullptr));
}

// ---------------------------------------------------------------------------------------
// Counting
// ---------------------------------------------------------------------------------------

TEST(FgClassifier, NothingKnownWithoutTicks)
{
	Sim sim;
	sim.ticks = false;
	sim.frames(200, 2);
	const FgVerdict v = sim.verdict();
	EXPECT_EQ(v.layout, FgLayout::Unknown);
	EXPECT_EQ(v.s, 0u);
	EXPECT_EQ(v.conf, FgConf::None);
	EXPECT_FALSE(v.ticksFresh);
	EXPECT_EQ(sim.fg.carry(), 0u);
}

TEST(FgClassifier, OnePresentPerFrame)
{
	Sim sim;
	sim.frames(kLockFrames - 1, 1);
	EXPECT_EQ(sim.verdict().s, 0u);
	EXPECT_EQ(sim.verdict().layout, FgLayout::Unknown);   // nothing says "generator" before the count is taken
	sim.frame(1);
	const FgVerdict v = sim.verdict();
	EXPECT_EQ(v.s, 1u);
	EXPECT_EQ(v.layout, FgLayout::None);
	EXPECT_EQ(v.conf, FgConf::High);
	EXPECT_EQ(v.source, FgSource::Observed);
	EXPECT_TRUE(v.ticksFresh);
	EXPECT_TRUE(v.ticksOnPresentThread);
}

TEST(FgClassifier, BurstOnTheGameThread)
{
	for (uint32_t s = 2; s <= FgClassifier::kMaxS; s++)
	{
		Sim sim;
		sim.frames(kLockFrames - 1, s);
		EXPECT_EQ(sim.verdict().s, 0u) << s;
		EXPECT_EQ(sim.verdict().layout, FgLayout::Settling) << s;   // more presents than game frames, count open
		sim.frame(s);
		const FgVerdict v = sim.verdict();
		EXPECT_EQ(v.s, s);
		EXPECT_EQ(v.layout, FgLayout::SyncBurst) << s;
		EXPECT_TRUE(v.sameThread) << s;
		EXPECT_FALSE(v.even) << s;
		EXPECT_EQ(v.conf, FgConf::High);
	}
}

TEST(FgClassifier, EvenPresentsFromAPresenterThread)
{
	Sim sim;
	sim.presentTid = kPresenter;
	sim.burst = false;
	sim.frames(kLockFrames, 2);
	const FgVerdict v = sim.verdict();
	EXPECT_EQ(v.s, 2u);
	EXPECT_EQ(v.layout, FgLayout::AsyncReflex);
	EXPECT_FALSE(v.sameThread);
	EXPECT_TRUE(v.even);
	EXPECT_TRUE(v.ticksFresh);
	EXPECT_FALSE(v.ticksOnPresentThread);
}

TEST(FgClassifier, BurstsFromAnotherThread)
{
	// A game frame's presents handed over back to back by another thread, for the driver to space out
	// (VK_NV_present_metering): a generator's pattern like the evenly spaced one, and no place to wait either.
	Sim sim;
	sim.presentTid = kPresenter;
	sim.burst = true;
	sim.frames(kLockFrames, 2);
	const FgVerdict v = sim.verdict();
	EXPECT_EQ(v.s, 2u);
	EXPECT_FALSE(v.sameThread);
	EXPECT_FALSE(v.even);
	EXPECT_EQ(v.layout, FgLayout::Multi);
	const FgPlan p = planFg(v, 0, kAuto);
	EXPECT_EQ(p.usedN, 2u);
	EXPECT_FALSE(p.gate);
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_FALSE(p.holdOk);
	EXPECT_EQ(p.why, FgWhy::None);
}

TEST(FgClassifier, OneFrameThreadAndASubmitThread)
{
	// DXVK: the game's thread sleeps, the submit thread presents. One present per frame: no generator seen.
	Sim sim;
	sim.presentTid = kPresenter;
	sim.frames(kLockFrames, 1);
	const FgVerdict v = sim.verdict();
	EXPECT_EQ(v.s, 1u);
	EXPECT_EQ(v.layout, FgLayout::None);
	EXPECT_FALSE(v.ticksOnPresentThread);
}

TEST(FgClassifier, TolerantOfAFewOddPresents)
{
	Sim sim;
	// Every window one present short or one over: still S = 2.
	for (uint32_t w = 0; w < 4; w++)
		for (uint32_t i = 0; i < FgClassifier::kWindowTicks; i++)
			sim.frame(i == 5 ? (w % 2 ? 1 : 3) : 2);
	EXPECT_EQ(sim.verdict().s, 2u);
}

TEST(FgClassifier, NoisyCountsDoNotLock)
{
	Sim sim;
	// 1.5 presents per game frame: no whole number fits.
	uint32_t i = 0;
	for (; i < FgClassifier::kWindowTicks; i++)
		sim.frame(1 + i % 2);
	EXPECT_EQ(sim.verdict().s, 0u);
	// More presents than game frames: a generator may be starting, no wait may go between its frames ...
	EXPECT_EQ(sim.verdict().layout, FgLayout::Settling);
	// ... but not for ever: this is no generator's pattern, and the game keeps its cap.
	for (; i < (FgClassifier::kSettleWindows + 1) * FgClassifier::kWindowTicks + 1; i++)
		sim.frame(1 + i % 2);
	EXPECT_EQ(sim.verdict().s, 0u);
	EXPECT_EQ(sim.verdict().layout, FgLayout::Unknown);
	const FgPlan p = planFg(sim.verdict(), 0, kAuto);
	EXPECT_TRUE(p.presentWaitOk);
	EXPECT_TRUE(p.holdOk);
	EXPECT_EQ(p.usedN, 1u);
	// And it stays so: no flapping between the two.
	for (uint32_t k = 0; k < 400; k++)
	{
		sim.frame(1 + k % 2);
		ASSERT_EQ(sim.verdict().layout, FgLayout::Unknown) << k;
	}
	// A real count opens it again.
	sim.frames(kLockFrames + FgClassifier::kWindowTicks, 2);
	EXPECT_EQ(sim.verdict().s, 2u);
	sim.frames(FgClassifier::kWindowTicks + 1, 3);
	EXPECT_EQ(sim.verdict().layout, FgLayout::Settling);
}

TEST(FgClassifier, GenerationFromTheFirstFrame)
{
	Sim sim;
	// Nothing is counted yet, and a few game frames cannot be told from a game that hands over queued frames at once:
	// no wait goes into a present from the first Reflex call on.
	sim.frame(2);
	EXPECT_EQ(sim.verdict().layout, FgLayout::Settling);
	EXPECT_FALSE(planFg(sim.verdict(), 0, kAuto).presentWaitOk);
	sim.frames(FgClassifier::kOverfullSlack, 2);
	EXPECT_EQ(sim.verdict().layout, FgLayout::Settling);
	sim.frames(kLockFrames - FgClassifier::kOverfullSlack - 1, 2);
	EXPECT_EQ(sim.verdict().s, 2u);
	EXPECT_EQ(sim.verdict().layout, FgLayout::SyncBurst);
}

TEST(FgClassifier, NoWaitInAPresentBeforeTheFirstWindowEnds)
{
	// A game that calls Reflex and has no generator. Until its first window has ended nothing says so: the wait in the
	// present would reach the first presents of a generator (measured: 10 of them at 2x, docs/FINDINGS.md 6).
	Sim sim;
	for (uint32_t i = 0; i < FgClassifier::kWindowTicks; i++)
	{
		sim.frame(1);
		ASSERT_EQ(sim.verdict().layout, FgLayout::Settling) << i;
		const FgPlan p = planFg(sim.verdict(), 0, kAuto);
		ASSERT_FALSE(p.presentWaitOk) << i;
		ASSERT_FALSE(p.holdOk) << i;
		ASSERT_FALSE(p.earlyOk) << i;
		ASSERT_EQ(p.usedN, 1u) << i;
		ASSERT_EQ(p.why, FgWhy::Settling) << i;
		// With the game's Reflex calls in use the cap is in force all the same; switched off, that is the reason.
		ASSERT_EQ(fgNotAppliedWhy(p.why, true, false), FgWhy::ReflexOff) << i;
	}
	// The window ended with one present per game frame: the cap as without any of this, before S is counted.
	sim.frame(1);
	EXPECT_EQ(sim.verdict().s, 0u);
	EXPECT_EQ(sim.verdict().layout, FgLayout::Unknown);
	expectPlainCap(planFg(sim.verdict(), 0, kAuto));
	sim.frames(kLockFrames, 1);
	EXPECT_EQ(sim.verdict().layout, FgLayout::None);
	expectPlainCap(planFg(sim.verdict(), 0, kAuto));
}

TEST(FgClassifier, NoReflexCallsNoWaitingForACount)
{
	// Without Reflex calls there is nothing to count from and nothing to wait for: the cap from the first present.
	Sim sim;
	sim.ticks = false;
	for (uint32_t i = 0; i < 3 * FgClassifier::kWindowTicks; i++)
	{
		sim.frame(1);
		ASSERT_EQ(sim.verdict().layout, FgLayout::Unknown) << i;
		expectPlainCap(planFg(sim.verdict(), 0, kAuto));
	}
}

TEST(FgClassifier, FrameGenerationHandlingOffWaitsFromTheFirstPresent)
{
	Sim sim;
	sim.frame(2);
	ASSERT_EQ(sim.verdict().layout, FgLayout::Settling);
	expectPlainCap(planFg(sim.verdict(), 1, kAuto));
}

TEST(FgClassifier, ReflexCallsThatComeBackStartUncounted)
{
	// Not counted (one window only), then a pause in the Reflex calls: what comes after may be a generator's presents.
	Sim sim;
	sim.frames(FgClassifier::kWindowTicks + 1, 1);
	ASSERT_EQ(sim.verdict().layout, FgLayout::Unknown);
	sim.t += 2 * FgClassifier::kTickFreshNs;
	sim.frame(1);
	EXPECT_EQ(sim.verdict().layout, FgLayout::Settling);
	sim.frames(FgClassifier::kWindowTicks, 1);
	EXPECT_EQ(sim.verdict().layout, FgLayout::Unknown);
	// A counted S outlives the pause (kLockKeepNs): nothing to wait for.
	Sim counted;
	counted.frames(kLockFrames, 1);
	ASSERT_EQ(counted.verdict().layout, FgLayout::None);
	counted.t += 2 * FgClassifier::kTickFreshNs;
	counted.frame(1);
	EXPECT_EQ(counted.verdict().layout, FgLayout::None);
	expectPlainCap(planFg(counted.verdict(), 0, kAuto));
}

TEST(FgClassifier, AWindowWithoutPresentsDoesNotEndTheWaitForACount)
{
	// Reflex calls and no present (a loading screen that keeps calling): the first presents are still to come.
	Sim sim;
	sim.frames(2 * FgClassifier::kWindowTicks + 1, 0);
	EXPECT_EQ(sim.verdict().layout, FgLayout::Settling);
	sim.frames(FgClassifier::kWindowTicks, 2);
	EXPECT_EQ(sim.verdict().layout, FgLayout::Settling);
	EXPECT_FALSE(planFg(sim.verdict(), 0, kAuto).presentWaitOk);
}

TEST(FgClassifier, WindowsWithoutPresentsSayNothing)
{
	// A minimized game that keeps calling its Reflex sleep.
	for (uint32_t s : {1u, 2u})
	{
		Sim sim;
		sim.frames(kLockFrames, s);
		ASSERT_EQ(sim.verdict().s, s);
		sim.frames(8 * FgClassifier::kWindowTicks, 0);
		EXPECT_EQ(sim.verdict().s, s) << s;
		EXPECT_FALSE(sim.verdict().overfull);
	}
}

TEST(FgClassifier, OddWindowsMustComeInARow)
{
	// One present per game frame counted; every second window has a few presents more (a loading thread, a video).
	Sim sim;
	sim.frames(kLockFrames, 1);
	ASSERT_EQ(sim.verdict().s, 1u);
	for (uint32_t w = 0; w < 4 * FgClassifier::kNoisyDropWindows; w++)
		for (uint32_t i = 0; i < FgClassifier::kWindowTicks; i++)
			sim.frame(w % 2 == 0 && i >= 3 && i < 7 ? 2 : 1);
	EXPECT_EQ(sim.verdict().s, 1u);
	EXPECT_EQ(sim.verdict().layout, FgLayout::None);
	// In a row they end the count.
	for (uint32_t w = 0; w < FgClassifier::kNoisyDropWindows + 1; w++)
		for (uint32_t i = 0; i < FgClassifier::kWindowTicks; i++)
			sim.frame(i >= 3 && i < 7 ? 2 : 1);
	EXPECT_EQ(sim.verdict().s, 0u);
	EXPECT_EQ(sim.verdict().layout, FgLayout::Settling);
}

TEST(FgClassifier, MorePresentsThanCountedMidWindow)
{
	// Generation switched on: the window in progress cannot end at one present per game frame any more.
	Sim sim;
	sim.frames(kLockFrames, 1);
	ASSERT_EQ(sim.verdict().s, 1u);
	sim.frames(FgClassifier::kOverfullSlack, 2);
	EXPECT_FALSE(sim.verdict().overfull);
	sim.frames(2, 2);
	FgVerdict v = sim.verdict();
	EXPECT_EQ(v.s, 1u);
	EXPECT_TRUE(v.overfull);
	FgPlan p = planFg(v, 0, kAuto);
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_FALSE(p.holdOk);
	EXPECT_EQ(p.why, FgWhy::Settling);
	// From there to the new count nothing may wait in a present.
	for (uint32_t i = 0; i < kLockFrames + FgClassifier::kWindowTicks; i++)
	{
		sim.frame(2);
		v = sim.verdict();
		p = planFg(v, 0, kAuto);
		if (v.s == 2)
			break;
		ASSERT_FALSE(p.presentWaitOk) << i;
	}
	EXPECT_EQ(sim.verdict().s, 2u);
	EXPECT_FALSE(sim.verdict().overfull);

	// Queued frames handed over at once after a hitch are not that: fewer presents than counted at the window's end.
	Sim hitch;
	hitch.frames(kLockFrames, 2);
	ASSERT_EQ(hitch.verdict().s, 2u);
	hitch.frame(2 + FgClassifier::kOverfullSlack - 1);
	EXPECT_FALSE(hitch.verdict().overfull);
	hitch.frame(9);
	EXPECT_TRUE(hitch.verdict().overfull);
	hitch.frames(FgClassifier::kWindowTicks, 1);
	EXPECT_EQ(hitch.verdict().s, 2u);
	EXPECT_FALSE(hitch.verdict().overfull);
}

TEST(FgClassifier, GenerationSwitchedOnAndOff)
{
	Sim sim;
	sim.frames(kLockFrames, 1);
	ASSERT_EQ(sim.verdict().s, 1u);
	// On: the first full window with two presents per frame ends the count of 1 at once.
	sim.frames(2 * FgClassifier::kWindowTicks, 2);
	FgVerdict v = sim.verdict();
	EXPECT_EQ(v.s, 0u);
	EXPECT_EQ(v.layout, FgLayout::Settling);
	sim.frames(2 * FgClassifier::kWindowTicks, 2);
	v = sim.verdict();
	EXPECT_EQ(v.s, 2u);
	EXPECT_EQ(v.layout, FgLayout::SyncBurst);
	// Off again.
	sim.frames(2 * FgClassifier::kWindowTicks, 1);
	v = sim.verdict();
	EXPECT_EQ(v.s, 0u);
	EXPECT_EQ(v.layout, FgLayout::Settling);   // until 1 is counted, no wait in a present
	sim.frames(2 * FgClassifier::kWindowTicks, 1);
	v = sim.verdict();
	EXPECT_EQ(v.s, 1u);
	EXPECT_EQ(v.layout, FgLayout::None);
	EXPECT_FALSE(v.oscillating);
}

TEST(FgClassifier, SkippedPresentsDoNotEndACountOfOne)
{
	Sim sim;
	sim.frames(kLockFrames, 1);
	ASSERT_EQ(sim.verdict().s, 1u);
	// A game that skips every third present (minimized, occluded): fewer presents than game frames.
	for (uint32_t i = 0; i < 300; i++)
		sim.frame(i % 3 ? 1 : 0);
	EXPECT_EQ(sim.verdict().s, 1u);
	EXPECT_EQ(sim.verdict().layout, FgLayout::None);
}

TEST(FgClassifier, UncleanWindowsEndACountAfterSeveral)
{
	// More presents than counted: 2.5 per game frame against a count of 2 (40 a window, which rounds to 3).
	{
		Sim sim;
		sim.frames(kLockFrames, 2);
		ASSERT_EQ(sim.verdict().s, 2u);
		uint32_t i = 0;
		for (; i < (FgClassifier::kNoisyDropWindows - 1) * FgClassifier::kWindowTicks; i++)
			sim.frame(2 + i % 2);
		EXPECT_EQ(sim.verdict().s, 2u);
		for (; i < (FgClassifier::kNoisyDropWindows + 1) * FgClassifier::kWindowTicks; i++)
			sim.frame(2 + i % 2);
		EXPECT_EQ(sim.verdict().s, 0u);
		EXPECT_EQ(sim.verdict().layout, FgLayout::Settling);
	}
	// Fewer presents that round to another count: 1.25 per game frame against a count of 2 (20 a window, 1).
	{
		Sim sim;
		sim.frames(kLockFrames, 2);
		ASSERT_EQ(sim.verdict().s, 2u);
		uint32_t i = 0;
		for (; i < (FgClassifier::kNoisyDropWindows - 1) * FgClassifier::kWindowTicks; i++)
			sim.frame(i % 4 == 0 ? 2 : 1);
		EXPECT_EQ(sim.verdict().s, 2u);
		for (; i < (FgClassifier::kNoisyDropWindows + 1) * FgClassifier::kWindowTicks; i++)
			sim.frame(i % 4 == 0 ? 2 : 1);
		EXPECT_EQ(sim.verdict().s, 0u);
	}
	// A little more than counted, still rounding to it: 35 a window against 32.
	{
		Sim sim;
		sim.frames(kLockFrames, 2);
		ASSERT_EQ(sim.verdict().s, 2u);
		for (uint32_t i = 0; i < (FgClassifier::kNoisyDropWindows + 1) * FgClassifier::kWindowTicks; i++)
			sim.frame(i % 16 < 3 ? 3 : 2);
		EXPECT_EQ(sim.verdict().s, 0u);
	}
	// To the game frame: the window under way when the count is taken ends with the 16th game frame after it, each
	// further one 16 later. The count goes with the end of the kNoisyDropWindows-th unclean one, not a window sooner
	// or later. (0: it never went.)
	const auto droppedAfter = [](uint32_t counted, auto presents) {
		Sim sim;
		sim.frames(kLockFrames, counted);
		EXPECT_EQ(sim.verdict().s, counted);
		for (uint32_t i = 0; i < 3 * FgClassifier::kNoisyDropWindows * FgClassifier::kWindowTicks; i++)
		{
			sim.frame(presents(i));
			if (sim.verdict().s != counted)
			{
				EXPECT_EQ(sim.verdict().s, 0u);
				return i + 1;
			}
		}
		return 0u;
	};
	const uint32_t expected = FgClassifier::kNoisyDropWindows * FgClassifier::kWindowTicks;
	EXPECT_EQ(expected, 64u) << "the 4 windows of 16 game frames docs/ARCHITECTURE.md 3.4.2 names: change both together";
	EXPECT_EQ(droppedAfter(2, [](uint32_t i) { return 2 + i % 2; }), expected);
	EXPECT_EQ(droppedAfter(2, [](uint32_t i) { return i % 4 == 0 ? 2u : 1u; }), expected);
	EXPECT_EQ(droppedAfter(2, [](uint32_t i) { return i % 16 < 3 ? 3u : 2u; }), expected);
	// Fewer presents than counted that round to a lower count (27 a window against a count of 3: 2), where the
	// rounded count alone says so: the window holds fewer presents than either count asks for.
	EXPECT_EQ(droppedAfter(3, [](uint32_t i) { return i % 16 < 11 ? 2u : 1u; }), expected);
	// And the ones that keep the count never end it.
	EXPECT_EQ(droppedAfter(2, [](uint32_t i) { return i % 4 == 0 ? 1u : 2u; }), 0u);
}

TEST(FgClassifier, SkippedGeneratedFramesKeepTheCount)
{
	// A generator that leaves frames out (a hitch, a scene cut): fewer presents than counted, which still round to
	// the count. Nothing about the generator changed, and a game frame short of presents simply gets no wait.
	for (uint32_t every : {4u, 2u})
	{
		Sim sim;
		sim.frames(kLockFrames, 2);
		ASSERT_EQ(sim.verdict().s, 2u);
		for (uint32_t i = 0; i < 20 * FgClassifier::kWindowTicks; i++)
		{
			sim.frame(i % every == 0 ? 1 : 2);   // 28 or 24 a window
			ASSERT_EQ(sim.verdict().s, 2u) << every << " frame " << i;
		}
		EXPECT_EQ(sim.verdict().layout, FgLayout::SyncBurst);
		EXPECT_FALSE(sim.verdict().oscillating);
	}
	// At 3x with every fourth game frame alone: 40 a window, which rounds to 3.
	Sim three;
	three.frames(kLockFrames, 3);
	ASSERT_EQ(three.verdict().s, 3u);
	for (uint32_t i = 0; i < 20 * FgClassifier::kWindowTicks; i++)
		three.frame(i % 4 == 0 ? 1 : 3);
	EXPECT_EQ(three.verdict().s, 3u);
	// Clean windows after the unclean ones start the streak of unclean windows again.
	Sim mixed;
	mixed.frames(kLockFrames, 2);
	for (uint32_t round = 0; round < 6; round++)
	{
		for (uint32_t i = 0; i < (FgClassifier::kNoisyDropWindows - 1) * FgClassifier::kWindowTicks; i++)
			mixed.frame(2 + i % 2);                          // more than counted, one window short of the drop
		mixed.frames(FgClassifier::kWindowTicks, 2);          // a clean window (after the first ticks of it)
		mixed.frames(FgClassifier::kWindowTicks, 2);
		ASSERT_EQ(mixed.verdict().s, 2u) << round;
	}
	// So do windows of skipped frames (unclean themselves, but nothing against the count).
	Sim skipped;
	skipped.frames(kLockFrames, 2);
	for (uint32_t round = 0; round < 6; round++)
	{
		for (uint32_t i = 0; i < (FgClassifier::kNoisyDropWindows - 1) * FgClassifier::kWindowTicks; i++)
			skipped.frame(2 + i % 2);                         // more than counted, one window short of the drop
		for (uint32_t i = 0; i < 2 * FgClassifier::kWindowTicks; i++)
			skipped.frame(i % 4 == 0 ? 1 : 2);                // 28 a window: fewer than counted, same rounded count
		ASSERT_EQ(skipped.verdict().s, 2u) << round;
	}
}

TEST(FgClassifier, UnstableCountNeedsLonger)
{
	Sim sim;
	sim.frameNs = 4 * kMs;   // 10 s is 2500 frames
	sim.frames(kLockFrames, 1);
	uint32_t s = 1;
	// Toggle as soon as each count is taken.
	for (uint32_t toggles = 0; toggles < 4; toggles++)
	{
		s = 3 - s;
		for (uint32_t i = 0; i < 20 * FgClassifier::kWindowTicks && sim.verdict().s != s; i++)
			sim.frame(s);
		ASSERT_EQ(sim.verdict().s, s) << toggles;
	}
	EXPECT_TRUE(sim.verdict().oscillating);
	// The next change takes kLockWindowsUnstable windows, not kLockWindows.
	s = 3 - s;
	sim.frames((FgClassifier::kLockWindowsUnstable - 1) * FgClassifier::kWindowTicks, s);
	EXPECT_EQ(sim.verdict().s, 0u);
	sim.frames(2 * FgClassifier::kWindowTicks, s);
	EXPECT_EQ(sim.verdict().s, s);
	// Quiet for 10 s: stable again.
	sim.frames(uint32_t(FgClassifier::kUnstableSpanNs / sim.frameNs) + 10, s);
	EXPECT_FALSE(sim.verdict().oscillating);
}

TEST(FgClassifier, TicksStopTheCountStaysForAWhile)
{
	Sim sim;
	sim.frames(kLockFrames, 2);
	ASSERT_EQ(sim.verdict().s, 2u);
	sim.ticks = false;   // a menu without Reflex sleeps
	sim.frames(uint32_t(FgClassifier::kTickFreshNs / sim.frameNs) + 2, 2);
	FgVerdict v = sim.verdict();
	EXPECT_EQ(v.s, 2u);
	EXPECT_FALSE(v.ticksFresh);
	EXPECT_NE(sim.fg.carry(), 0u);
	sim.frames(uint32_t(FgClassifier::kLockKeepNs / sim.frameNs) + 2, 2);
	v = sim.verdict();
	EXPECT_EQ(v.s, 0u);
	EXPECT_EQ(sim.fg.carry(), 0u);
	// The generator may well be presenting still: no waits in the present until one present per game frame is counted.
	EXPECT_EQ(v.layout, FgLayout::Settling);
	FgPlan p = planFg(v, 0, kAuto);
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_FALSE(p.holdOk);
	EXPECT_EQ(p.why, FgWhy::StaleTicks);
	sim.frames(600, 2);
	EXPECT_EQ(sim.verdict().layout, FgLayout::Settling);
	sim.ticks = true;
	sim.frames(kLockFrames, 1);
	EXPECT_EQ(sim.verdict().s, 1u);
	EXPECT_EQ(sim.verdict().layout, FgLayout::None);
	sim.ticks = false;
	sim.frames(uint32_t((FgClassifier::kLockKeepNs + FgClassifier::kTickFreshNs) / sim.frameNs) + 4, 1);
	EXPECT_EQ(sim.verdict().layout, FgLayout::Unknown);
	expectPlainCap(planFg(sim.verdict(), 0, kAuto));
}

TEST(FgClassifier, OnePresentCountedThenTheTicksStop)
{
	// Never a generator: once the count is gone the cap is the plain one again.
	Sim sim;
	sim.frames(kLockFrames, 1);
	sim.ticks = false;
	sim.frames(uint32_t((FgClassifier::kLockKeepNs + FgClassifier::kTickFreshNs) / sim.frameNs) + 4, 1);
	EXPECT_EQ(sim.verdict().s, 0u);
	EXPECT_EQ(sim.verdict().layout, FgLayout::Unknown);
	expectPlainCap(planFg(sim.verdict(), 0, kAuto));
}

TEST(FgClassifier, APauseInTheTicksRestartsTheWindow)
{
	Sim sim;
	sim.frames(kLockFrames, 1);
	ASSERT_EQ(sim.verdict().s, 1u);
	// Half a window, then 1 s of presents without ticks (a loading screen), over and over: the presents of the
	// pauses must not count as "more presents than game frames".
	for (uint32_t round = 0; round < 6; round++)
	{
		sim.ticks = true;
		sim.frames(FgClassifier::kWindowTicks / 2, 1);
		sim.ticks = false;
		sim.frames(uint32_t(1'000 * kMs / sim.frameNs), 1);
	}
	sim.ticks = true;
	sim.frames(2, 1);
	EXPECT_EQ(sim.verdict().s, 1u);
	EXPECT_EQ(sim.verdict().layout, FgLayout::None);
}

TEST(FgClassifier, PresentThreadChangeIsReported)
{
	FgClassifier fg;
	fg.reset(FgHints(), 0, 1000);
	EXPECT_TRUE(fg.onPresent(2000, kGame));
	EXPECT_FALSE(fg.onPresent(3000, kGame));
	EXPECT_TRUE(fg.onPresent(4000, kPresenter));
	fg.onTick(5000, kGame);   // a tick is not a present
	EXPECT_FALSE(fg.onPresent(6000, kPresenter));
}

TEST(FgClassifier, GeneratorThreadWithoutTicks)
{
	Sim sim;
	sim.ticks = false;
	sim.presentTid = kPresenter;
	sim.frames(10, 2);
	sim.fg.setGeneratorThread(true);
	FgVerdict v = sim.verdict();
	EXPECT_EQ(v.layout, FgLayout::AsyncNoReflex);
	EXPECT_EQ(v.conf, FgConf::Medium);
	EXPECT_EQ(v.source, FgSource::Hint);
	EXPECT_TRUE(v.generatorThread);
	sim.fg.setGeneratorThread(false);
	EXPECT_EQ(sim.verdict().layout, FgLayout::Unknown);
}

TEST(FgClassifier, SmoothMotionHint)
{
	Sim sim;
	sim.fg.reset(parseFgHints("1", nullptr), 0, sim.t);
	sim.ticks = false;
	sim.frames(10, 1);
	FgVerdict v = sim.verdict();
	EXPECT_EQ(v.layout, FgLayout::Above);
	EXPECT_EQ(v.conf, FgConf::Medium);
	EXPECT_EQ(v.source, FgSource::Hint);
	EXPECT_TRUE(v.smoothMotionHint);
	// A counted 1 says the same and is what the verdict then reports.
	sim.ticks = true;
	sim.frames(kLockFrames, 1);
	v = sim.verdict();
	EXPECT_EQ(v.layout, FgLayout::None);
	EXPECT_TRUE(v.smoothMotionHint);

	// NVIDIA's layer above this one: the hint says nothing about the layout.
	Sim above;
	above.fg.reset(parseFgHints("1", "VK_LAYER_NV_present:VK_LAYER_presentmon_linux"), 0, above.t);
	above.ticks = false;
	above.frames(10, 2);
	v = above.verdict();
	EXPECT_EQ(v.layout, FgLayout::Unknown);
	EXPECT_TRUE(v.smoothMotionHint);
}

TEST(FgClassifier, CountedGeneratorVoidsTheSmoothMotionHint)
{
	Sim sim;
	sim.fg.reset(parseFgHints("1", nullptr), 0, sim.t);
	sim.frames(kLockFrames, 2);
	ASSERT_EQ(sim.verdict().layout, FgLayout::SyncBurst);
	sim.ticks = false;
	sim.frames(uint32_t((FgClassifier::kLockKeepNs + FgClassifier::kTickFreshNs) / sim.frameNs) + 4, 2);
	FgVerdict v = sim.verdict();
	EXPECT_EQ(v.s, 0u);
	EXPECT_EQ(v.layout, FgLayout::Settling);   // not "Above": this layer saw generated frames
	// Generation switched off in the game and the ticks gone: still not "Above".
	sim.ticks = true;
	sim.frames(kLockFrames + FgClassifier::kWindowTicks, 1);
	ASSERT_EQ(sim.verdict().s, 1u);
	sim.ticks = false;
	sim.frames(uint32_t((FgClassifier::kLockKeepNs + FgClassifier::kTickFreshNs) / sim.frameNs) + 4, 1);
	v = sim.verdict();
	EXPECT_EQ(v.s, 0u);
	EXPECT_EQ(v.layout, FgLayout::Unknown);
}

TEST(FgClassifier, CarryAcrossSwapchains)
{
	Sim sim;
	sim.frames(kLockFrames, 2);
	const uint64_t carry = sim.fg.carry();
	ASSERT_NE(carry, 0u);

	// A new swapchain right away: counted from its first present.
	FgClassifier next;
	next.reset(FgHints(), carry, sim.t + 50 * kMs);
	next.onTick(sim.t + 51 * kMs, kGame);
	next.onPresent(sim.t + 52 * kMs, kGame);
	FgVerdict v = next.verdict(sim.t + 52 * kMs);
	EXPECT_EQ(v.s, 2u);
	EXPECT_EQ(v.layout, FgLayout::SyncBurst);
	EXPECT_EQ(v.source, FgSource::Carried);
	EXPECT_EQ(v.conf, FgConf::High);

	// One clean window of its own: observed.
	Sim cont;
	cont.t = sim.t;
	cont.fg.reset(FgHints(), carry, cont.t);
	cont.frames(FgClassifier::kWindowTicks + 1, 2);
	EXPECT_EQ(cont.verdict().source, FgSource::Observed);
	EXPECT_EQ(cont.verdict().s, 2u);

	// The new swapchain disagrees: one clean window ends the carried count.
	Sim off;
	off.t = sim.t;
	off.fg.reset(FgHints(), carry, off.t);
	off.frames(FgClassifier::kWindowTicks + 1, 1);
	EXPECT_EQ(off.verdict().s, 0u);
	EXPECT_EQ(off.verdict().layout, FgLayout::Settling);

	// Too old: nothing.
	FgClassifier late;
	late.reset(FgHints(), carry, sim.t + FgClassifier::kLockKeepNs + 1'000 * kMs);
	EXPECT_EQ(late.verdict(sim.t + FgClassifier::kLockKeepNs + 1'000 * kMs).s, 0u);
	EXPECT_EQ(late.verdict(sim.t + FgClassifier::kLockKeepNs + 1'000 * kMs).layout, FgLayout::Unknown);

	// Handed on again and again without a tick (a window being resized in a menu): the count keeps its age.
	FgClassifier a, b, c;
	a.reset(FgHints(), carry, sim.t + 2'000 * kMs);
	a.onPresent(sim.t + 2'001 * kMs, kGame);
	ASSERT_EQ(a.verdict(sim.t + 2'001 * kMs).s, 2u);
	b.reset(FgHints(), a.carry(), sim.t + 4'000 * kMs);
	b.onPresent(sim.t + 4'001 * kMs, kGame);
	ASSERT_EQ(b.verdict(sim.t + 4'001 * kMs).s, 2u);
	c.reset(FgHints(), b.carry(), sim.t + FgClassifier::kLockKeepNs + 1'000 * kMs);
	EXPECT_EQ(c.verdict(sim.t + FgClassifier::kLockKeepNs + 1'000 * kMs).s, 0u);
	// A tick renews it.
	FgClassifier d, e;
	d.reset(FgHints(), carry, sim.t + 4'000 * kMs);
	d.onTick(sim.t + 4'000 * kMs, kGame);
	e.reset(FgHints(), d.carry(), sim.t + FgClassifier::kLockKeepNs + 1'000 * kMs);
	EXPECT_EQ(e.verdict(sim.t + FgClassifier::kLockKeepNs + 1'000 * kMs).s, 2u);
}

TEST(FgCarry, Packing)
{
	EXPECT_EQ(packFgCarry(0, true, true, 123456789), 0u);
	EXPECT_EQ(packFgCarry(FgClassifier::kMaxS + 1, true, true, 123456789), 0u);
	EXPECT_NE(packFgCarry(2, false, false, 123456789), packFgCarry(2, true, false, 123456789));
	EXPECT_NE(packFgCarry(2, false, false, 123456789), packFgCarry(2, false, true, 123456789));
	FgClassifier fg;
	fg.reset(FgHints(), packFgCarry(3, false, true, 5'000'000'000), 5'000'000'000);
	const FgVerdict v = fg.verdict(5'000'000'000);
	EXPECT_EQ(v.s, 3u);
	EXPECT_EQ(v.layout, FgLayout::AsyncReflex);
}

// ---------------------------------------------------------------------------------------
// Counting: what a pause, a hitch, stopped ticks or a change of thread may cost
// ---------------------------------------------------------------------------------------

TEST(FgClassifier, WindowsWithoutPresentsDoNotSpendTheSettleBudget)
{
	// Generation switches on, then nothing is presented for a while although the Reflex calls go on (a loading
	// screen): windows without a present say nothing, so they must not use up the windows the count has to settle in.
	Sim sim;
	sim.frames(FgClassifier::kOverfullSlack + 1, 2);
	ASSERT_EQ(sim.verdict().layout, FgLayout::Settling);
	sim.frames(10 * FgClassifier::kWindowTicks, 0);
	EXPECT_EQ(sim.verdict().layout, FgLayout::Settling);
	EXPECT_FALSE(planFg(sim.verdict(), 0, kAuto).presentWaitOk);
	// The presents come back: no wait in a present on the way to the count.
	uint32_t n = 0;
	for (; n < 5 * FgClassifier::kWindowTicks && sim.verdict().s != 2; n++)
	{
		ASSERT_FALSE(planFg(sim.verdict(), 0, kAuto).presentWaitOk) << n;
		sim.frame(2);
	}
	EXPECT_EQ(sim.verdict().s, 2u);
	EXPECT_EQ(sim.verdict().layout, FgLayout::SyncBurst);
}

TEST(FgClassifier, TicksStopThePresentsGoOn)
{
	// The game stops its Reflex calls and keeps presenting (a menu, a cutscene). The presents after the last tick are
	// not "more than counted": until the ticks count as stopped, the time since the last one says how many game frames
	// went by untold. Past kLockKeepNs the count is gone and the cap is the plain one.
	Sim sim;
	sim.frames(kLockFrames, 1);
	ASSERT_EQ(sim.verdict().s, 1u);
	sim.ticks = false;
	for (uint32_t i = 0; i < 400; i++)
	{
		sim.frame(1);
		const FgVerdict v = sim.verdict();
		ASSERT_FALSE(v.overfull) << i;
		ASSERT_TRUE(planFg(v, 0, kAuto).presentWaitOk) << i;
	}
	EXPECT_EQ(sim.verdict().s, 0u);
	EXPECT_EQ(sim.verdict().layout, FgLayout::Unknown);
}

TEST(FgClassifier, TicksStopWithAlternatingFrameTimes)
{
	// Every second frame slow (10 and 22 ms): the length of a game frame must not be taken as the longer of the two,
	// or the presents of the short frames look like too many once the ticks stop.
	for (const bool slowFirst : { false, true })
	{
		SCOPED_TRACE(slowFirst ? "22 ms first" : "10 ms first");
		Sim sim;
		const uint64_t aNs = (slowFirst ? 22 : 10) * kMs, bNs = (slowFirst ? 10 : 22) * kMs;
		const auto frame = [&](uint32_t s) {
			sim.frameNs = sim.frameNs == aNs ? bNs : aNs;
			sim.frame(s);
		};
		for (uint32_t i = 0; i < kLockFrames; i++)
			frame(1);
		ASSERT_EQ(sim.verdict().s, 1u);
		sim.ticks = false;
		for (uint32_t i = 0; i < 40; i++)
		{
			frame(1);
			const FgVerdict v = sim.verdict();
			ASSERT_FALSE(v.overfull) << i;
			ASSERT_TRUE(planFg(v, 0, kAuto).presentWaitOk) << i;
		}
	}
}

TEST(FgClassifier, TicksStopAfterAHitch)
{
	// One long frame just before the ticks stop must not stretch the length of a game frame (a plain mean would).
	Sim sim;
	sim.frames(kLockFrames, 1);
	sim.frameNs = 200 * kMs;
	sim.frame(1);
	sim.frameNs = 16 * kMs;
	sim.frame(1);
	ASSERT_EQ(sim.verdict().s, 1u);
	ASSERT_FALSE(sim.verdict().overfull);
	sim.ticks = false;
	for (uint32_t i = 0; i < 40; i++)
	{
		sim.frame(1);
		const FgVerdict v = sim.verdict();
		ASSERT_FALSE(v.overfull) << i;
		ASSERT_TRUE(planFg(v, 0, kAuto).presentWaitOk) << i;
	}
}

TEST(FgClassifier, MoreThanCountedSaysNothingWithoutTicks)
{
	// "More presents than counted" is about the window in progress. Without ticks that window never ends, so the
	// statement must not outlive them, and the first tick after the pause starts afresh.
	Sim sim;
	sim.frames(kLockFrames, 1);
	sim.frame(FgClassifier::kOverfullSlack + 2);
	ASSERT_TRUE(sim.verdict().overfull);
	EXPECT_FALSE(planFg(sim.verdict(), 0, kAuto).presentWaitOk);
	sim.ticks = false;
	sim.frames(uint32_t(FgClassifier::kTickFreshNs / sim.frameNs) + 2, 1);
	FgVerdict v = sim.verdict();
	EXPECT_FALSE(v.ticksFresh);
	EXPECT_FALSE(v.overfull);
	EXPECT_EQ(v.s, 1u);
	EXPECT_EQ(v.layout, FgLayout::None);
	expectPlainCap(planFg(v, 0, kAuto));
	sim.ticks = true;
	sim.frame(1);
	v = sim.verdict();
	EXPECT_TRUE(v.ticksFresh);
	EXPECT_FALSE(v.overfull);
	EXPECT_EQ(v.s, 1u);
	expectPlainCap(planFg(v, 0, kAuto));

	// With a count of 2 the waits stay away during the pause, for the stopped ticks alone, and come back with them.
	Sim two;
	two.frames(kLockFrames, 2);
	two.frame(2 * 2 + FgClassifier::kOverfullSlack + 1);
	ASSERT_TRUE(two.verdict().overfull);
	FgPlan p = planFg(two.verdict(), 0, kAuto);
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_EQ(p.why, FgWhy::Settling);
	two.ticks = false;
	two.frames(uint32_t(FgClassifier::kTickFreshNs / two.frameNs) + 2, 2);
	v = two.verdict();
	EXPECT_FALSE(v.overfull);
	EXPECT_EQ(v.s, 2u);
	p = planFg(v, 0, kAuto);
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_EQ(p.why, FgWhy::StaleTicks);
	two.ticks = true;
	two.frame(2);
	v = two.verdict();
	EXPECT_FALSE(v.overfull);
	EXPECT_EQ(v.layout, FgLayout::SyncBurst);
	p = planFg(v, 0, kAuto);
	EXPECT_TRUE(p.gate);
	EXPECT_TRUE(p.presentWaitOk);
	EXPECT_EQ(p.why, FgWhy::None);
}

TEST(FgClassifier, GenerationSeenIsForgottenAfterAWhile)
{
	// Generation was counted, then the Reflex calls stop for good (generation and Reflex switched off in the game's
	// options): no wait in a present for kSeenKeepNs after the last call, then the cap as without any of this.
	Sim sim;
	sim.frames(kLockFrames, 2);
	const uint64_t lastTick = sim.t - sim.frameNs;
	sim.ticks = false;
	sim.until(lastTick + FgClassifier::kSeenKeepNs - 2 * sim.frameNs, 2);
	FgVerdict v = sim.verdict();
	EXPECT_EQ(v.s, 0u) << "the count itself is gone after kLockKeepNs";
	EXPECT_EQ(v.layout, FgLayout::Settling);
	FgPlan p = planFg(v, 0, kAuto);
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_EQ(p.why, FgWhy::StaleTicks);
	sim.frames(4, 2);
	v = sim.verdict();
	EXPECT_EQ(v.layout, FgLayout::Unknown);
	expectPlainCap(planFg(v, 0, kAuto));

	// A generator's presenter thread still speaks for itself.
	sim.fg.setGeneratorThread(true);
	EXPECT_EQ(sim.verdict().layout, FgLayout::AsyncNoReflex);
	sim.fg.setGeneratorThread(false);
	EXPECT_EQ(sim.verdict().layout, FgLayout::Unknown);

	// The calls come back: generation is assumed again from the first one, until one present per game frame is counted.
	sim.ticks = true;
	sim.frame(2);
	v = sim.verdict();
	EXPECT_EQ(v.layout, FgLayout::Settling);
	p = planFg(v, 0, kAuto);
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_EQ(p.why, FgWhy::Settling);
	sim.frames(kLockFrames, 1);
	v = sim.verdict();
	EXPECT_EQ(v.s, 1u);
	EXPECT_EQ(v.layout, FgLayout::None);
	expectPlainCap(planFg(v, 0, kAuto));

	// A count taken over from the swapchain before and never renewed by a tick: the time runs from the last tick there.
	Sim old;
	old.frames(kLockFrames, 2);
	const uint64_t carriedTick = old.t - old.frameNs;
	Sim next;
	next.t = old.t;
	next.ticks = false;
	next.fg.reset(FgHints(), old.fg.carry(), next.t);
	ASSERT_EQ(next.verdict().s, 2u);
	next.until(carriedTick + FgClassifier::kSeenKeepNs - 2 * next.frameNs, 2);
	EXPECT_EQ(next.verdict().s, 0u);
	EXPECT_EQ(next.verdict().layout, FgLayout::Settling);
	next.frames(4, 2);
	EXPECT_EQ(next.verdict().layout, FgLayout::Unknown);
	expectPlainCap(planFg(next.verdict(), 0, kAuto));
}

TEST(FgClassifier, MoreThanCountedAtTheEndOfAWindow)
{
	// A window that ends unclean keeps "more presents than counted" exactly when it held more than a clean window of
	// the count may: then the next window starts under the same suspicion. With fewer (a hitch flushed presents early
	// and later frames skipped theirs) it is taken back.
	struct Run
	{
		uint32_t frames, presents;
	};
	struct Case
	{
		uint32_t s;
		Run rest[3];   // the window's 15 frames after the one the count was taken in
		uint32_t count;
		bool stays;
	};
	const Case cases[] = {
		{ 2, { { 8, 3 }, { 7, 2 }, { 0, 0 } }, 40, true },    // 2.5 per game frame: fits no count
		{ 2, { { 1, 9 }, { 10, 2 }, { 4, 1 } }, 35, true },   // one more than a clean window of 2 may hold
		{ 2, { { 1, 9 }, { 4, 2 }, { 10, 1 } }, 29, false },
		{ 1, { { 1, 7 }, { 12, 1 }, { 2, 0 } }, 20, true },
		{ 1, { { 1, 6 }, { 12, 1 }, { 2, 0 } }, 19, true },   // one more than a clean window of 1 may hold
		{ 1, { { 1, 7 }, { 5, 1 }, { 9, 0 } }, 13, false },
	};
	for (const Case &c : cases)
	{
		SCOPED_TRACE(testing::Message() << "count of " << c.s << ", " << c.count << " presents in the window");
		Sim sim;
		sim.frames(kLockFrames, c.s);
		uint32_t count = c.s, frames = 1;
		for (const Run &r : c.rest)
		{
			sim.frames(r.frames, r.presents);
			count += r.frames * r.presents;
			frames += r.frames;
		}
		ASSERT_EQ(count, c.count);
		ASSERT_EQ(frames, FgClassifier::kWindowTicks);
		ASSERT_TRUE(sim.verdict().overfull);
		sim.frame(c.s);   // its tick ends the window
		const FgVerdict v = sim.verdict();
		EXPECT_EQ(v.s, c.s);
		EXPECT_EQ(v.overfull, c.stays);
		const FgPlan p = planFg(v, 0, kAuto);
		EXPECT_EQ(p.presentWaitOk, !c.stays);
		EXPECT_EQ(p.why, c.stays ? FgWhy::Settling : FgWhy::None);
	}
}

TEST(FgClassifier, FramesUntilAChangedCountIsTaken)
{
	// The window that ends the old count is the first of the new one's. A change that begins with a window is taken
	// after kLockWindows windows, not one more; the fourth change within kUnstableSpanNs needs kLockWindowsUnstable.
	Sim sim;
	sim.frames(kLockFrames, 1);
	ASSERT_EQ(sim.verdict().s, 1u);
	const auto framesUntil = [&](uint32_t s) {
		uint32_t n = 0;
		for (; n < 20 * FgClassifier::kWindowTicks && sim.verdict().s != s; n++)
			sim.frame(s);
		return n;
	};
	EXPECT_EQ(framesUntil(2), FgClassifier::kLockWindows * FgClassifier::kWindowTicks);
	EXPECT_EQ(framesUntil(1), FgClassifier::kLockWindows * FgClassifier::kWindowTicks);
	EXPECT_EQ(framesUntil(2), FgClassifier::kLockWindows * FgClassifier::kWindowTicks);
	EXPECT_FALSE(sim.verdict().oscillating);
	EXPECT_EQ(framesUntil(1), FgClassifier::kLockWindowsUnstable * FgClassifier::kWindowTicks);
	EXPECT_TRUE(sim.verdict().oscillating);
}

TEST(FgClassifier, TicksFromChangingThreads)
{
	// The Reflex sleep comes from one thread of a pool, another one every frame: counted all the same (a window is not
	// begun anew for it), but never taken for ticks and presents on one thread, whether the presents hop along or not.
	for (const bool presentsHop : { false, true })
	{
		SCOPED_TRACE(presentsHop ? "presents on the tick's thread" : "presents on one thread");
		Sim sim;
		for (uint32_t i = 0; i < kLockFrames; i++)
		{
			sim.tickTid = i % 2 ? kGame : kGame + 1;
			sim.presentTid = presentsHop ? sim.tickTid : kGame;
			sim.frame(2);
		}
		const FgVerdict v = sim.verdict();
		EXPECT_EQ(v.s, 2u);
		EXPECT_FALSE(v.sameThread);
		EXPECT_EQ(v.layout, FgLayout::Multi);
		const FgPlan p = planFg(v, 0, kAuto);
		EXPECT_EQ(p.usedN, 2u);
		EXPECT_FALSE(p.gate);
		EXPECT_FALSE(p.presentWaitOk);
		EXPECT_FALSE(p.holdOk);
	}
}

TEST(FgClassifier, TheGameThreadMovesOnce)
{
	// Ticks and presents move to another thread together, once (a game that recreates its render thread): one window
	// notices, the count and the layout stay.
	Sim sim;
	sim.frames(kLockFrames, 2);
	ASSERT_EQ(sim.verdict().layout, FgLayout::SyncBurst);
	sim.tickTid = sim.presentTid = kGame + 1;
	for (uint32_t i = 0; i < 4 * FgClassifier::kWindowTicks; i++)
	{
		sim.frame(2);
		const FgVerdict v = sim.verdict();
		ASSERT_EQ(v.s, 2u) << i;
		ASSERT_EQ(v.layout, FgLayout::SyncBurst) << i;
		ASSERT_TRUE(v.ticksOnPresentThread) << i;
		const FgPlan p = planFg(v, 0, kAuto);
		ASSERT_TRUE(p.gate) << i;
		ASSERT_TRUE(p.presentWaitOk) << i;
	}
}

TEST(FgClassifier, PresentsMoveToAnotherThread)
{
	// The presents leave the tick thread for good (a generator that switches to a presenter thread of its own): no wait
	// in a present from the first such frame, and the layout follows within a few windows.
	Sim sim;
	sim.frames(kLockFrames, 2);
	ASSERT_TRUE(planFg(sim.verdict(), 0, kAuto).presentWaitOk);
	sim.presentTid = kPresenter;
	sim.frame(2);
	EXPECT_FALSE(sim.verdict().ticksOnPresentThread);
	EXPECT_FALSE(planFg(sim.verdict(), 0, kAuto).presentWaitOk);
	sim.frames(4 * FgClassifier::kWindowTicks, 2);
	const FgVerdict v = sim.verdict();
	EXPECT_EQ(v.s, 2u);
	EXPECT_FALSE(v.sameThread);
	EXPECT_EQ(v.layout, FgLayout::Multi);
	const FgPlan p = planFg(v, 0, kAuto);
	EXPECT_EQ(p.usedN, 2u);
	EXPECT_FALSE(p.gate);
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_FALSE(p.holdOk);
}

// ---- found by the reviews: bursts at the tick, the frame time estimate, the length of settling ----

TEST(FgClassifier, BurstStraddlingTheTickLocks)
{
	// A presenter thread hands a game frame's S presents over back to back, right where the game's Reflex sleep
	// returns: some bursts land before the tick and some after it, so a window of 16 ticks holds up to S presents more
	// or fewer than 16 * S. That is still S per game frame, and never a reason to wait in a present.
	for (uint32_t s = 2; s <= 4; s++)
	{
		for (uint32_t seed = 1; seed <= 20; seed++)
		{
			for (int64_t ampNs : { 20'000, 300'000, 1'000'000 })
			{
				FgClassifier fg;
				fg.reset(FgHints(), 0, 1'000'000'000);
				uint64_t rnd = seed * 0x9E3779B97F4A7C15ull;
				uint64_t tick = 10'000'000'000;
				const uint64_t frameNs = 16'700'000;
				uint32_t waitsAllowedLate = 0;
				uint64_t last = tick;
				// Each game frame's burst sits at its tick plus or minus the noise: in time order that is the bursts
				// that come before the tick, the tick, then the ones after it.
				int64_t next = 0;
				for (uint32_t frame = 0; frame < 400; frame++, tick += frameNs)
				{
					const auto burst = [&](uint64_t at) {
						for (uint32_t i = 0; i < s; i++)
						{
							last = at + i * 20'000;
							fg.onPresent(last, kPresenter);
							if (frame > 200 && planFg(fg.verdict(last), 0, kAuto).presentWaitOk)
								waitsAllowedLate++;
						}
					};
					const int64_t off = next;
					rnd = rnd * 6364136223846793005ull + 1442695040888963407ull;
					next = int64_t((rnd >> 33) % uint64_t(2 * ampNs + 1)) - ampNs;
					if (off < 0)
						burst(tick - uint64_t(-off));
					fg.onTick(tick, kGame);
					if (off >= 0)
						burst(tick + uint64_t(off));
				}
				const FgVerdict v = fg.verdict(last);
				EXPECT_EQ(v.s, s) << "seed " << seed << " noise " << ampNs;
				EXPECT_FALSE(v.sameThread);
				const FgPlan p = planFg(v, 0, kAuto);
				EXPECT_EQ(p.usedN, s) << "seed " << seed << " noise " << ampNs;
				EXPECT_FALSE(p.presentWaitOk);
				EXPECT_EQ(waitsAllowedLate, 0u) << "S " << s << " seed " << seed << " noise " << ampNs;
			}
		}
	}
}

TEST(FgClassifier, WindowsOfTheTickThreadStayStrict)
{
	// The wider tolerance is only for windows with presents from another thread. On the tick's own thread 3 presents
	// more or fewer than 16 * S in a window are not a clean count.
	for (int delta : { -3, 3 })
	{
		Sim sim;
		for (uint32_t i = 0; i < 12 * FgClassifier::kWindowTicks; i++)
		{
			const uint32_t k = i % FgClassifier::kWindowTicks;
			sim.frame(k < 3 ? uint32_t(3 + (delta > 0 ? 1 : -1)) : 3);   // 51 or 45 a window
		}
		EXPECT_EQ(sim.verdict().s, 0u) << delta;
	}
	// From another thread the same windows are a count of 3.
	for (int delta : { -3, 3 })
	{
		Sim sim;
		sim.presentTid = kPresenter;
		for (uint32_t i = 0; i < 4 * FgClassifier::kWindowTicks; i++)
		{
			const uint32_t k = i % FgClassifier::kWindowTicks;
			sim.frame(k < 3 ? uint32_t(3 + (delta > 0 ? 1 : -1)) : 3);
		}
		EXPECT_EQ(sim.verdict().s, 3u) << delta;
	}
	// One game frame's presents is the limit there: 4 off at 3x is not clean.
	Sim sim;
	sim.presentTid = kPresenter;
	for (uint32_t i = 0; i < 12 * FgClassifier::kWindowTicks; i++)
		sim.frame(i % FgClassifier::kWindowTicks < 4 ? 4 : 3);   // 52 a window
	EXPECT_EQ(sim.verdict().s, 0u);
	// At one present per game frame the tolerance from another thread is the same 2 as on the tick's thread, not 1.
	for (int delta : { -2, 2 })
	{
		Sim one;
		one.presentTid = kPresenter;
		for (uint32_t i = 0; i < 6 * FgClassifier::kWindowTicks; i++)
			one.frame(i % FgClassifier::kWindowTicks < 2 ? uint32_t(1 + delta / 2) : 1);   // 14 or 18 a window
		EXPECT_EQ(one.verdict().s, 1u) << delta;
	}
}

TEST(FgClassifier, PresentAtTheTicksTimeOrBeforeIt)
{
	// The layer takes its lock for a tick and for a present: both can carry the same time, in either order.
	for (int order = 0; order < 2; order++)
	{
		FgClassifier fg;
		fg.reset(FgHints(), 0, 1'000'000'000);
		uint64_t t = 10'000'000'000;
		for (uint32_t frame = 0; frame < kLockFrames + 1; frame++, t += 16 * kMs)
		{
			if (order == 0)
				fg.onTick(t, kGame);
			fg.onPresent(t, kGame);
			fg.onPresent(t, kGame);
			if (order == 1)
				fg.onTick(t, kGame);
		}
		const FgVerdict v = fg.verdict(t);
		EXPECT_EQ(v.s, 2u) << order;
		EXPECT_FALSE(v.overfull) << order;
		EXPECT_EQ(v.layout, FgLayout::SyncBurst) << order;
	}
}

TEST(FgClassifier, TicksStopOneShortFrameAmongTheLast)
{
	// The frame time that presents are held against once the ticks stopped is a trimmed mean: one short frame among
	// the last 16 does not shrink it.
	Sim sim;
	sim.frames(kLockFrames - 3, 1);
	sim.frameNs = 2 * kMs;
	sim.frame(1);
	sim.frameNs = 16 * kMs;
	sim.frames(2, 1);
	ASSERT_EQ(sim.verdict().s, 1u);
	sim.ticks = false;
	bool over = false;
	for (int i = 0; i < 25 && !over; i++)
	{
		sim.frame(3);
		over = sim.verdict().overfull;
	}
	EXPECT_TRUE(over) << "3 presents per 16 ms after the ticks stopped, 1 counted";
}

TEST(FgClassifier, TicksStopAfterTheFrameTimeChangedAcrossAPause)
{
	// A loading screen at 100 ms a frame, a pause, then the game at 4 ms: the old frame times are forgotten.
	Sim sim;
	sim.frameNs = 100 * kMs;
	sim.frames(kLockFrames, 1);
	ASSERT_EQ(sim.verdict().s, 1u);
	sim.t += FgClassifier::kTickFreshNs + 100 * kMs;
	sim.frameNs = 4 * kMs;
	sim.frames(4, 1);
	sim.ticks = false;
	bool over = false;
	for (int i = 0; i < 100; i++)
	{
		sim.frame(1);
		over |= sim.verdict().overfull;
	}
	EXPECT_FALSE(over) << "one present per 4 ms game frame is not more than counted";
}

TEST(FgClassifier, SettlingLastsItsWindowsAndEndsWithTheTicks)
{
	// 2.5 presents per game frame fit no count.
	{
		Sim sim;
		int firstSettling = -1, firstAfter = -1;
		for (int i = 1; i <= int(FgClassifier::kWindowTicks) * int(FgClassifier::kSettleWindows + 4); i++)
		{
			sim.frame(i % 2 ? 3 : 2);
			const FgLayout l = sim.verdict().layout;
			if (l == FgLayout::Settling && firstSettling < 0)
				firstSettling = i;
			if (firstSettling >= 0 && l != FgLayout::Settling && firstAfter < 0)
				firstAfter = i;
		}
		EXPECT_GT(firstSettling, 0);
		EXPECT_LE(firstSettling, int(FgClassifier::kOverfullSlack) + 1);
		EXPECT_EQ(firstAfter, 1 + int(FgClassifier::kSettleWindows) * int(FgClassifier::kWindowTicks));
	}
	// Settling says "the game's Reflex calls run": without them it is over, and the plain cap may wait in a present.
	{
		Sim sim;
		sim.frames(FgClassifier::kOverfullSlack + 1, 2);
		ASSERT_EQ(sim.verdict().layout, FgLayout::Settling);
		sim.ticks = false;
		sim.frames(uint32_t(2 * FgClassifier::kTickFreshNs / sim.frameNs), 1);
		EXPECT_EQ(sim.verdict().layout, FgLayout::Unknown);
		EXPECT_TRUE(planFg(sim.verdict(), 0, kAuto).presentWaitOk);
	}
}

TEST(FgClassifier, WindowWithoutPresentsKeepsTheStreakOfUncleanOnes)
{
	Sim sim;
	sim.frames(kLockFrames, 1);
	ASSERT_EQ(sim.verdict().s, 1u);
	// 20 presents a window against 16: more than counted, but within what a window may be ahead mid-way.
	const auto noisy = [&](bool lastEmpty) {
		for (uint32_t i = 0; i < FgClassifier::kWindowTicks; i++)
			sim.frame(lastEmpty && i + 1 == FgClassifier::kWindowTicks ? 0 : i >= 3 && i < 7 ? 2 : 1);
	};
	noisy(false);
	noisy(true);
	sim.frames(FgClassifier::kWindowTicks - 1, 0);   // with the frame before: a window without a present
	ASSERT_EQ(sim.verdict().s, 1u);
	noisy(false);
	noisy(false);
	sim.frame(1);
	EXPECT_EQ(sim.verdict().s, 0u) << "kNoisyDropWindows unclean windows, the empty one between them says nothing";
}

TEST(FgClassifier, CarriedCountOfOneIsNotGenerationSeen)
{
	Sim old;
	old.frames(kLockFrames, 1);
	Sim next;
	next.t = old.t;
	next.ticks = false;
	next.fg.reset(FgHints(), old.fg.carry(), next.t);
	ASSERT_EQ(next.verdict().s, 1u);
	next.frames(uint32_t((FgClassifier::kLockKeepNs + FgClassifier::kTickFreshNs) / next.frameNs) + 10, 1);
	EXPECT_EQ(next.verdict().layout, FgLayout::Unknown);
	EXPECT_TRUE(planFg(next.verdict(), 0, kAuto).presentWaitOk);

	// Nor does it void the Smooth Motion hint (one present per game frame is what a generator below the layer shows);
	// a carried count of 2 does: this layer saw generated frames.
	for (uint32_t s : { 1u, 2u })
	{
		Sim before;
		before.frames(kLockFrames, s);
		Sim after;
		after.t = before.t;
		after.ticks = false;
		after.fg.reset(parseFgHints("1", nullptr), before.fg.carry(), after.t);
		ASSERT_EQ(after.verdict().s, s);
		after.frames(uint32_t((FgClassifier::kLockKeepNs + FgClassifier::kTickFreshNs) / after.frameNs) + 10, 1);
		ASSERT_EQ(after.verdict().s, 0u) << s;
		if (s == 1)
			EXPECT_EQ(after.verdict().layout, FgLayout::Above);
		else
			EXPECT_NE(after.verdict().layout, FgLayout::Above);
	}
}

TEST(FgClassifier, MoreThanCountedExactly)
{
	// A game frame with up to kOverfullSlack presents more than counted says nothing yet, one more does.
	for (uint32_t s : { 1u, 2u, 3u })
	{
		for (uint32_t extra = 0; extra <= FgClassifier::kOverfullSlack + 2; extra++)
		{
			Sim sim;
			sim.frames(kLockFrames, s);
			ASSERT_FALSE(sim.verdict().overfull);
			sim.frame(s + extra);
			EXPECT_EQ(sim.verdict().overfull, extra > FgClassifier::kOverfullSlack) << "S " << s << " extra " << extra;
		}
		// Spread over the game frames of one window it is the same sum: the window may be one game frame ahead.
		Sim sim;
		sim.frames(kLockFrames, s);
		uint32_t firstOver = 0;
		for (uint32_t i = 1; i <= FgClassifier::kWindowTicks - 2 && !firstOver; i++)
		{
			sim.frame(s + 1);
			if (sim.verdict().overfull)
				firstOver = i;
		}
		EXPECT_EQ(firstOver, FgClassifier::kOverfullSlack + 1) << s;
	}
}

TEST(FgPlan, MoreThanCountedWithAMultiplierSetByHand)
{
	Sim sim;
	sim.frames(kLockFrames, 2);
	sim.frame(2 * 2 + FgClassifier::kOverfullSlack + 1);
	ASSERT_TRUE(sim.verdict().overfull);
	for (uint32_t m : { 0u, 2u, 3u })
	{
		const FgPlan p = planFg(sim.verdict(), m, kAuto);
		EXPECT_FALSE(p.presentWaitOk) << m;
		EXPECT_EQ(p.why, FgWhy::Settling) << m;
	}
	// The generator is above the layer by the user's word: more presents than counted change nothing.
	EXPECT_TRUE(planFg(sim.verdict(), 2, layoutOf(CapFgLayout::Above)).presentWaitOk);
}

TEST(FgPlan, MoreThanCountedKeepsTheReasonOfAPlanWithoutPresentWait)
{
	Sim sim;
	sim.presentTid = kPresenter;
	sim.burst = false;
	sim.frames(kLockFrames, 2);
	ASSERT_EQ(sim.verdict().layout, FgLayout::AsyncReflex);
	sim.frame(2 * 2 + FgClassifier::kOverfullSlack + 1);
	ASSERT_TRUE(sim.verdict().overfull);
	const FgPlan p = planFg(sim.verdict(), 0, kAuto);
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_EQ(p.why, FgWhy::None);
}

TEST(FgPlan, WhyTheCapIsNotApplied)
{
	// (the plan's reason, Reflex sleeps seen lately, Reflex use allowed) -> the reason shown.
	struct Row
	{
		FgWhy plan;
		bool reflexSeen, allowReflex;
		FgWhy want;
	};
	const Row rows[] = {
		// Still counting, and the only way to pace then is switched off: that is what the user can change.
		{ FgWhy::Settling, true, false, FgWhy::ReflexOff },
		{ FgWhy::Settling, true, true, FgWhy::Settling },
		{ FgWhy::Settling, false, false, FgWhy::Settling },
		{ FgWhy::Settling, false, true, FgWhy::Settling },
		// The plan's own reason otherwise.
		{ FgWhy::NoTicks, false, true, FgWhy::NoTicks },
		{ FgWhy::NoTicks, false, false, FgWhy::NoTicks },
		{ FgWhy::NoTicks, true, false, FgWhy::NoTicks },
		// No reason from the plan: why the Reflex way did not work.
		{ FgWhy::None, false, true, FgWhy::StaleTicks },
		{ FgWhy::None, false, false, FgWhy::StaleTicks },
		{ FgWhy::None, true, true, FgWhy::ReflexRejected },
		{ FgWhy::None, true, false, FgWhy::ReflexOff },
	};
	for (const Row &r : rows)
		EXPECT_EQ(fgNotAppliedWhy(r.plan, r.reflexSeen, r.allowReflex), r.want)
		    << uint32_t(r.plan) << " " << r.reflexSeen << " " << r.allowReflex;
}

// ---------------------------------------------------------------------------------------
// Gate
// ---------------------------------------------------------------------------------------

TEST(GroupGate, WaitsAfterTheLastPresentOfAFrame)
{
	GroupGate g;
	EXPECT_FALSE(g.shouldWait(2, kGame));   // no tick yet: never
	EXPECT_FALSE(g.shouldWait(2, kGame));
	for (int frame = 0; frame < 3; frame++)
	{
		g.onTick(kGame);
		EXPECT_FALSE(g.shouldWait(2, kGame));
		EXPECT_TRUE(g.shouldWait(2, kGame));
	}
	g.onTick(kGame);
	EXPECT_FALSE(g.shouldWait(3, kGame));
	EXPECT_FALSE(g.shouldWait(3, kGame));
	EXPECT_TRUE(g.shouldWait(3, kGame));
}

TEST(GroupGate, MorePresentsThanCountedStopsTheWaits)
{
	GroupGate g;
	g.onTick(kGame);
	EXPECT_FALSE(g.shouldWait(2, kGame));
	EXPECT_TRUE(g.shouldWait(2, kGame));
	EXPECT_FALSE(g.shouldWait(2, kGame));   // a third present: the count is off
	EXPECT_FALSE(g.shouldWait(2, kGame));
	EXPECT_FALSE(g.shouldWait(2, kGame));
	// No wait until kOverrunClearFrames game frames in a row had exactly the counted presents.
	g.onTick(kGame);
	EXPECT_FALSE(g.shouldWait(2, kGame));
	EXPECT_FALSE(g.shouldWait(2, kGame));
	g.onTick(kGame);
	EXPECT_FALSE(g.shouldWait(2, kGame));
	EXPECT_FALSE(g.shouldWait(2, kGame));
	g.onTick(kGame);
	EXPECT_FALSE(g.shouldWait(2, kGame));
	EXPECT_TRUE(g.shouldWait(2, kGame));

	// Three presents per game frame against a count of two: never a wait, also not after the second of each.
	GroupGate h;
	h.onTick(kGame);
	EXPECT_FALSE(h.shouldWait(2, kGame));
	EXPECT_TRUE(h.shouldWait(2, kGame));    // the first game frame cannot be told
	EXPECT_FALSE(h.shouldWait(2, kGame));
	for (int frame = 0; frame < 20; frame++)
	{
		h.onTick(kGame);
		for (int i = 0; i < 3; i++)
			EXPECT_FALSE(h.shouldWait(2, kGame)) << frame;
	}
	// A frame short of presents does not clear it either.
	h.onTick(kGame);
	EXPECT_FALSE(h.shouldWait(2, kGame));
	h.onTick(kGame);
	EXPECT_FALSE(h.shouldWait(2, kGame));
	EXPECT_FALSE(h.shouldWait(2, kGame));
	h.onTick(kGame);
	EXPECT_FALSE(h.shouldWait(2, kGame));
	EXPECT_FALSE(h.shouldWait(2, kGame));
	h.onTick(kGame);
	EXPECT_FALSE(h.shouldWait(2, kGame));
	EXPECT_TRUE(h.shouldWait(2, kGame));
	// Another count starts clean.
	h.onTick(kGame);
	for (int i = 0; i < 4; i++)
		h.shouldWait(2, kGame);
	h.onTick(kGame);
	EXPECT_FALSE(h.shouldWait(3, kGame));
	EXPECT_FALSE(h.shouldWait(3, kGame));
	EXPECT_TRUE(h.shouldWait(3, kGame));
}

TEST(GroupGate, Unsync)
{
	GroupGate g;
	g.onTick(kGame);
	EXPECT_FALSE(g.shouldWait(2, kGame));
	g.unsync();
	EXPECT_FALSE(g.shouldWait(2, kGame));
	EXPECT_FALSE(g.shouldWait(2, kGame));
	g.onTick(kGame);
	EXPECT_FALSE(g.shouldWait(2, kGame));
	EXPECT_TRUE(g.shouldWait(2, kGame));
}

TEST(GroupGate, OnlyPresentsOfTheTicksThreadAreItsFrame)
{
	// The game's thread starts the frame, another thread presents: never "the game frame's last present".
	GroupGate g;
	for (int frame = 0; frame < 4; frame++)
	{
		g.onTick(kGame);
		EXPECT_FALSE(g.shouldWait(2, kPresenter)) << frame;
		EXPECT_FALSE(g.shouldWait(2, kPresenter)) << frame;
	}
	// One present of another thread among them ends the counting for that game frame, not for the next.
	g.onTick(kGame);
	EXPECT_FALSE(g.shouldWait(2, kGame));
	EXPECT_FALSE(g.shouldWait(2, kPresenter));
	EXPECT_FALSE(g.shouldWait(2, kGame));
	EXPECT_FALSE(g.shouldWait(2, kGame));
	g.onTick(kGame);
	EXPECT_FALSE(g.shouldWait(2, kGame));
	EXPECT_TRUE(g.shouldWait(2, kGame));
	// The game frame's first present from another thread: it is not counted as one of the frame's, so neither a
	// frame of one present nor the tick's thread's present after it is "the last one".
	GroupGate one;
	one.onTick(kGame);
	EXPECT_FALSE(one.shouldWait(1, kPresenter));
	EXPECT_FALSE(one.shouldWait(1, kGame));
	GroupGate first;
	first.onTick(kGame);
	EXPECT_FALSE(first.shouldWait(2, kPresenter));
	EXPECT_FALSE(first.shouldWait(2, kGame));
	EXPECT_FALSE(first.shouldWait(2, kGame));
	// A thread id of 0 is a thread like any other, before the first tick it is not one's.
	GroupGate z;
	EXPECT_FALSE(z.shouldWait(1, 0));
	z.onTick(0);
	EXPECT_TRUE(z.shouldWait(1, 0));
}

TEST(GroupGate, FollowsTheThreadOfEachTick)
{
	// Game frames on a new thread each time (a job system): tick and presents share it, so each frame gets its wait.
	GroupGate hop;
	for (uint32_t frame = 0; frame < 50; frame++)
	{
		const uint32_t tid = 1000 + frame;
		hop.onTick(tid);
		EXPECT_FALSE(hop.shouldWait(2, tid)) << frame;
		EXPECT_TRUE(hop.shouldWait(2, tid)) << frame;
	}
	// The tick alternates between two threads, the presents stay on one: a wait only where both were on that one.
	GroupGate alt;
	uint32_t waits = 0;
	for (uint32_t frame = 0; frame < 50; frame++)
	{
		const bool onPresentThread = frame % 2 == 0;
		alt.onTick(onPresentThread ? kGame : kPresenter);
		EXPECT_FALSE(alt.shouldWait(2, kGame)) << frame;
		const bool wait = alt.shouldWait(2, kGame);
		EXPECT_EQ(wait, onPresentThread) << frame;
		waits += wait;
	}
	EXPECT_EQ(waits, 25u);
}

// ---------------------------------------------------------------------------------------
// Plan
// ---------------------------------------------------------------------------------------

namespace {

FgVerdict counted(uint32_t s, bool sameThread, bool even, bool ticksFresh = true)
{
	FgVerdict v;
	v.s = s;
	v.conf = FgConf::High;
	v.sameThread = sameThread;
	v.even = even;
	v.ticksFresh = ticksFresh;
	v.ticksOnPresentThread = ticksFresh && sameThread;
	v.layout = s == 1 ? FgLayout::None : sameThread ? FgLayout::SyncBurst : even ? FgLayout::AsyncReflex : FgLayout::Multi;
	return v;
}

} // namespace

TEST(FgPlan, WindowAheadOfTheCount)
{
	// More presents in the window in progress than the count allows: the count is about to change.
	FgVerdict v = counted(1, true, true);
	v.overfull = true;
	FgPlan p = planFg(v, 0, kAuto);
	EXPECT_EQ(p.usedN, 1u);
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_FALSE(p.holdOk);
	EXPECT_FALSE(p.earlyOk);
	EXPECT_EQ(p.why, FgWhy::Settling);
	v = counted(2, true, false);
	v.overfull = true;
	p = planFg(v, 0, kAuto);
	EXPECT_EQ(p.usedN, 2u);   // the rate stays until the new count
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_EQ(p.why, FgWhy::Settling);
	p = planFg(v, 0, layoutOf(CapFgLayout::BelowSync));
	EXPECT_FALSE(p.presentWaitOk);
	// Switched off by hand, or the generator said to be below the layer: the user's word counts.
	expectPlainCap(planFg(v, 1, kAuto));
	p = planFg(v, 2, layoutOf(CapFgLayout::Above));
	EXPECT_TRUE(p.presentWaitOk);
	EXPECT_TRUE(p.holdOk);
}

TEST(FgPlan, NothingKnownIsTheCapAsBefore)
{
	expectPlainCap(planFg(FgVerdict(), 0, kAuto));
	expectPlainCap(planFg(counted(1, true, true), 0, kAuto));
	expectPlainCap(planFg(counted(1, false, true), 0, kAuto));
	// Out of range settings count as automatic.
	expectPlainCap(planFg(FgVerdict(), 99, 99));
}

TEST(FgPlan, MultiplierOneSwitchesTheHandlingOff)
{
	for (const FgVerdict &v : {FgVerdict(), counted(1, true, true), counted(2, true, false), counted(3, false, true),
	                           counted(2, false, false)})
	{
		// Whatever layout is stored: "--fg off" is the cap as without any of this.
		for (uint32_t layout : {kAuto, layoutOf(CapFgLayout::Above), layoutOf(CapFgLayout::BelowSync),
		                        layoutOf(CapFgLayout::BelowAsync)})
		{
			const FgPlan p = planFg(v, 1, layout);
			expectPlainCap(p);
			EXPECT_TRUE(p.status.explicitN);
			EXPECT_EQ(p.status.usedN, 1u);
			EXPECT_EQ(p.status.mismatch, v.s >= 2);
			EXPECT_FALSE(p.status.notApplied);
		}
	}
	FgVerdict gen;
	gen.generatorThread = true;
	expectPlainCap(planFg(gen, 1, kAuto));
}

TEST(FgPlan, GeneratorBelowTheLayer)
{
	// One present per game frame and a multiplier set by hand: the cap as before, at cap / N.
	FgPlan p = planFg(counted(1, false, true), 2, kAuto);
	EXPECT_EQ(p.usedN, 2u);
	EXPECT_TRUE(p.presentWaitOk);
	EXPECT_TRUE(p.holdOk);
	EXPECT_TRUE(p.earlyOk);
	EXPECT_FALSE(p.gate);
	EXPECT_EQ(p.status.layout, FgLayout::Above);
	EXPECT_TRUE(p.status.explicitN);
	EXPECT_FALSE(p.status.mismatch);

	// The Smooth Motion hint alone: the multiplier cannot be read.
	FgVerdict hint;
	hint.layout = FgLayout::Above;
	hint.conf = FgConf::Medium;
	hint.source = FgSource::Hint;
	hint.smoothMotionHint = true;
	p = planFg(hint, 0, kAuto);
	expectPlainCap(p);
	EXPECT_TRUE(p.status.smoothMotionHint);
	p = planFg(hint, 3, kAuto);
	EXPECT_EQ(p.usedN, 3u);
	EXPECT_TRUE(p.presentWaitOk);
	EXPECT_TRUE(p.holdOk);

	// By hand, whatever was counted.
	p = planFg(FgVerdict(), 2, layoutOf(CapFgLayout::Above));
	EXPECT_EQ(p.usedN, 2u);
	EXPECT_TRUE(p.presentWaitOk);
	EXPECT_TRUE(p.holdOk);
	EXPECT_EQ(p.status.layout, FgLayout::Above);
	EXPECT_EQ(p.status.source, FgSource::User);
	p = planFg(counted(2, true, false), 2, layoutOf(CapFgLayout::Above));
	EXPECT_TRUE(p.presentWaitOk);
	EXPECT_TRUE(p.status.mismatch);   // the layer counts two presents per frame: the layout looks wrong
}

TEST(FgPlan, BurstOnTheGameThread)
{
	FgPlan p = planFg(counted(2, true, false), 0, kAuto);
	EXPECT_EQ(p.usedN, 2u);
	EXPECT_EQ(p.presentsPerFrame, 2u);
	EXPECT_TRUE(p.gate);
	EXPECT_TRUE(p.presentWaitOk);
	EXPECT_FALSE(p.holdOk);
	EXPECT_FALSE(p.earlyOk);
	EXPECT_FALSE(p.status.explicitN);
	EXPECT_EQ(p.status.usedN, 2u);
	EXPECT_EQ(p.status.seenS, 2u);

	// Another multiplier by hand: it sets the rate, the count places the wait.
	p = planFg(counted(2, true, false), 3, kAuto);
	EXPECT_EQ(p.usedN, 3u);
	EXPECT_EQ(p.presentsPerFrame, 2u);
	EXPECT_TRUE(p.gate);
	EXPECT_TRUE(p.status.mismatch);

	// The ticks stopped: nothing says where a game frame ends.
	p = planFg(counted(2, true, false, false), 0, kAuto);
	EXPECT_EQ(p.usedN, 2u);
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_FALSE(p.holdOk);
	EXPECT_EQ(p.why, FgWhy::StaleTicks);

	// The ticks moved to another thread: Reflex only.
	FgVerdict v = counted(2, true, false);
	v.ticksOnPresentThread = false;
	p = planFg(v, 0, kAuto);
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_EQ(p.why, FgWhy::None);
}

TEST(FgPlan, PresenterThreadWithReflex)
{
	FgPlan p = planFg(counted(2, false, true), 0, kAuto);
	EXPECT_EQ(p.usedN, 2u);
	EXPECT_FALSE(p.gate);
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_FALSE(p.holdOk);
	EXPECT_FALSE(p.earlyOk);
	EXPECT_EQ(p.why, FgWhy::None);   // the layer says whether Reflex took the cap
	p = planFg(counted(2, false, true, false), 0, kAuto);
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_EQ(p.why, FgWhy::StaleTicks);
}

TEST(FgPlan, BurstsFromAnotherThread)
{
	// Handed over in a bunch for the driver to space out (present metering): a generator's pattern like the evenly
	// spaced one. A wait in that thread's present sits between a game frame's presents: the Reflex sleep or nothing.
	FgPlan p = planFg(counted(2, false, false), 0, kAuto);
	EXPECT_EQ(p.usedN, 2u);
	EXPECT_FALSE(p.gate);
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_FALSE(p.holdOk);
	EXPECT_FALSE(p.earlyOk);
	EXPECT_EQ(p.why, FgWhy::None);   // the layer says whether Reflex took the cap
	EXPECT_EQ(p.status.layout, FgLayout::Multi);
	EXPECT_EQ(p.status.usedN, 2u);
	EXPECT_EQ(p.status.seenS, 2u);
	p = planFg(counted(2, false, false, false), 0, kAuto);
	EXPECT_EQ(p.usedN, 2u);
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_EQ(p.why, FgWhy::StaleTicks);
	// Another multiplier by hand sets the rate, as for the evenly spaced presents.
	p = planFg(counted(2, false, false), 3, kAuto);
	EXPECT_EQ(p.usedN, 3u);
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_FALSE(p.holdOk);
	EXPECT_TRUE(p.status.mismatch);
	// Not a generator after all (an application that presents twice per Reflex sleep): "--fg off" is the cap as before.
	expectPlainCap(planFg(counted(2, false, false), 1, kAuto));
}

TEST(FgPlan, Settling)
{
	FgVerdict v;
	v.layout = FgLayout::Settling;
	v.ticksFresh = true;
	FgPlan p = planFg(v, 0, kAuto);
	EXPECT_EQ(p.usedN, 1u);
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_FALSE(p.holdOk);
	EXPECT_FALSE(p.earlyOk);
	EXPECT_EQ(p.why, FgWhy::Settling);
	p = planFg(v, 2, kAuto);
	EXPECT_EQ(p.usedN, 2u);
	EXPECT_FALSE(p.presentWaitOk);
}

TEST(FgPlan, MultiplierWithoutALayout)
{
	// "--fg 2" and nothing to tell where the generator is: no wait that could land between its frames.
	FgPlan p = planFg(FgVerdict(), 2, kAuto);
	EXPECT_EQ(p.usedN, 2u);
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_FALSE(p.holdOk);
	EXPECT_EQ(p.why, FgWhy::NoTicks);
	FgVerdict ticking;
	ticking.ticksFresh = true;
	p = planFg(ticking, 2, kAuto);
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_EQ(p.why, FgWhy::Settling);
}

TEST(FgPlan, GeneratorThread)
{
	// FSR 3's presenter thread and no Reflex: nowhere to wait.
	FgVerdict v;
	v.layout = FgLayout::AsyncNoReflex;
	v.generatorThread = true;
	FgPlan p = planFg(v, 0, kAuto);
	EXPECT_EQ(p.usedN, 1u);   // the name never picks a multiplier
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_FALSE(p.holdOk);
	EXPECT_EQ(p.why, FgWhy::AsyncNoReflex);
	p = planFg(v, 2, kAuto);
	EXPECT_EQ(p.usedN, 2u);
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_EQ(p.why, FgWhy::AsyncNoReflex);

	// The same thread with one present counted per game frame (generation off in the game's settings, the swapchain
	// proxy still there): its present is still no place to wait.
	FgVerdict one = counted(1, false, true);
	one.generatorThread = true;
	p = planFg(one, 0, kAuto);
	EXPECT_EQ(p.usedN, 1u);
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_FALSE(p.holdOk);
	EXPECT_EQ(p.why, FgWhy::None);
}

TEST(FgPlan, LayoutSetByHand)
{
	// below-sync: the count places the wait once there are ticks on the presenting thread.
	FgPlan p = planFg(FgVerdict(), 2, layoutOf(CapFgLayout::BelowSync));
	EXPECT_EQ(p.usedN, 2u);
	EXPECT_EQ(p.presentsPerFrame, 2u);
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_EQ(p.why, FgWhy::NoTicks);
	EXPECT_EQ(p.status.source, FgSource::User);
	FgVerdict ticking;
	ticking.ticksFresh = true;
	ticking.ticksOnPresentThread = true;
	p = planFg(ticking, 2, layoutOf(CapFgLayout::BelowSync));
	EXPECT_TRUE(p.presentWaitOk);
	EXPECT_TRUE(p.gate);
	EXPECT_FALSE(p.holdOk);
	EXPECT_EQ(p.status.layout, FgLayout::SyncBurst);
	// No multiplier and nothing counted: wait for the count.
	p = planFg(ticking, 0, layoutOf(CapFgLayout::BelowSync));
	EXPECT_EQ(p.usedN, 1u);
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_EQ(p.why, FgWhy::Settling);
	// Counted: the count wins over the multiplier for the gate.
	p = planFg(counted(3, true, false), 2, layoutOf(CapFgLayout::BelowSync));
	EXPECT_EQ(p.usedN, 2u);
	EXPECT_EQ(p.presentsPerFrame, 3u);
	EXPECT_TRUE(p.gate);
	EXPECT_TRUE(p.status.mismatch);

	// below-async: Reflex or nothing.
	p = planFg(FgVerdict(), 2, layoutOf(CapFgLayout::BelowAsync));
	EXPECT_EQ(p.usedN, 2u);
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_FALSE(p.holdOk);
	EXPECT_EQ(p.why, FgWhy::AsyncNoReflex);
	EXPECT_EQ(p.status.layout, FgLayout::AsyncNoReflex);
	p = planFg(counted(2, false, true), 0, layoutOf(CapFgLayout::BelowAsync));
	EXPECT_EQ(p.usedN, 2u);
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_EQ(p.why, FgWhy::None);
	EXPECT_EQ(p.status.layout, FgLayout::AsyncReflex);
	// Even a burst counted on the game's thread: the user says the presents are not the game's.
	p = planFg(counted(2, true, false), 0, layoutOf(CapFgLayout::BelowAsync));
	EXPECT_FALSE(p.presentWaitOk);
	EXPECT_FALSE(p.gate);
}

// ---------------------------------------------------------------------------------------
// Intervals
// ---------------------------------------------------------------------------------------

TEST(FgInterval, OneIsTheCapItself)
{
	for (double fps : {1.0, 23.976, 59.94, 60.0, 100.0, 141.0, 237.5, 1000.0, 10000.0})
		for (uint32_t n : {0u, 1u})
		{
			bool clamped = true;
			EXPECT_EQ(fgIntervalUs(fps, n), capIntervalUs(fps)) << fps;
			EXPECT_EQ(fgIntervalNs(fps, n, &clamped), uint64_t(std::llround(1e9 / fps))) << fps;
			EXPECT_FALSE(clamped);
		}
	EXPECT_EQ(fgIntervalUs(0.0, 2), 0u);
	EXPECT_EQ(fgIntervalNs(0.0, 2, nullptr), 0u);
}

TEST(FgInterval, GameFramesAtCapOverN)
{
	bool clamped = false;
	EXPECT_EQ(fgIntervalNs(120.0, 2, &clamped), 16'666'667u);
	EXPECT_FALSE(clamped);
	EXPECT_EQ(fgIntervalUs(120.0, 2), 16'667u);
	// Whole intervals stay whole: no extra microsecond from dividing twice.
	EXPECT_EQ(fgIntervalUs(100.0, 3), 30'000u);
	EXPECT_EQ(fgIntervalUs(240.0, 3), 12'500u);
	EXPECT_EQ(fgIntervalNs(240.0, 3, nullptr), 12'500'000u);
	EXPECT_EQ(fgIntervalUs(141.0, 6), 42'554u);   // 42553.19: never shorter than asked
}

TEST(FgInterval, NeverUnderOneFrameASecond)
{
	bool clamped = false;
	EXPECT_EQ(fgIntervalNs(4.0, 6, &clamped), 1'000'000'000u);
	EXPECT_TRUE(clamped);
	EXPECT_EQ(fgIntervalUs(4.0, 6), 1'000'000u);
	EXPECT_EQ(fgIntervalNs(6.0, 6, &clamped), 1'000'000'000u);
	EXPECT_FALSE(clamped);
}

// ---------------------------------------------------------------------------------------
// What the driver's Reflex interval spaces: the game's frames, or every present (FgPaceProbe)
// ---------------------------------------------------------------------------------------

namespace {

constexpr uint32_t kCap60Us = 16'667;   // 1 / 60
constexpr uint64_t kCap60Ns = uint64_t(kCap60Us) * 1000;

// Presents on a fake clock.
struct PaceGame
{
	FgPaceProbe probe;
	uint64_t t = 1000 * kMs;

	// Presents gapNs apart for forNs, with the driver holding intervalUs and s presents counted per game frame.
	void run(uint64_t gapNs, uint64_t forNs, uint32_t intervalUs, uint32_t s)
	{
		for (const uint64_t end = t + forNs; t < end; t += gapNs)
			probe.onPresent(t, intervalUs, s);
	}
	// Out-of-band present markers of `frames` game frames with s presents each, the ids going on from firstId.
	void markers(uint64_t firstId, uint32_t frames, uint32_t s)
	{
		for (uint32_t f = 0; f < frames; f++)
			for (uint32_t i = 0; i < s; i++)
				probe.onOobPresent(firstId + f);
	}
};

// The windows the probe judges are half a second: the first one after a change is not judged, the next three are.
constexpr uint64_t kNotYet = 1900 * kMs;
constexpr uint64_t kByNow = 400 * kMs;   // ... after kNotYet

} // namespace

TEST(FgPaceProbe, FramesUntilSomethingSaysOtherwise)
{
	FgPaceProbe p;
	EXPECT_EQ(p.pacing(), FgPacing::Frames);
	EXPECT_FALSE(p.groupedPresents());
}

TEST(FgPaceProbe, PresentsMarkedAsOneGameFramesSayPresents)
{
	// vkd3d-proton with DLSS frame generation: every present between out-of-band markers with the game frame's id.
	for (uint32_t s : {2u, 3u, 4u, 6u})
	{
		PaceGame g;
		g.markers(10, 16, s);
		EXPECT_TRUE(g.probe.groupedPresents()) << s;
		EXPECT_EQ(g.probe.pacing(), FgPacing::Presents) << s;
	}
	// The fourth repeat decides: 3x has two per game frame.
	PaceGame g;
	g.markers(10, 1, 3);
	g.probe.onOobPresent(11);
	g.probe.onOobPresent(11);
	EXPECT_EQ(g.probe.pacing(), FgPacing::Frames);
	g.probe.onOobPresent(11);
	EXPECT_EQ(g.probe.pacing(), FgPacing::Presents);
}

TEST(FgPaceProbe, OneMarkedPresentPerGameFrameSaysNothing)
{
	// Without a generator: one out-of-band pair per id. An id of zero is no id.
	PaceGame g;
	g.markers(10, 200, 1);
	EXPECT_FALSE(g.probe.groupedPresents());
	EXPECT_EQ(g.probe.pacing(), FgPacing::Frames);
	for (int i = 0; i < 200; i++)
		g.probe.onOobPresent(0);
	EXPECT_FALSE(g.probe.groupedPresents());
	EXPECT_EQ(g.probe.pacing(), FgPacing::Frames);
	// A frame presented twice now and then (three in 16 markers) is not a generator.
	for (uint64_t id = 1000, i = 0; i < 20; i++)
	{
		g.markers(id, 3, 2);
		id += 3;
		g.markers(id, 10, 1);
		id += 10;
	}
	EXPECT_FALSE(g.probe.groupedPresents());
	EXPECT_EQ(g.probe.pacing(), FgPacing::Frames);
}

TEST(FgPaceProbe, GenerationSwitchedOffAndOn)
{
	PaceGame g;
	g.markers(10, 16, 2);
	EXPECT_TRUE(g.probe.groupedPresents());
	g.markers(100, 2 * FgPaceProbe::kOobWindow, 1);
	EXPECT_FALSE(g.probe.groupedPresents());
	g.markers(200, 16, 3);
	EXPECT_TRUE(g.probe.groupedPresents());
	EXPECT_EQ(g.probe.pacing(), FgPacing::Presents);
}

TEST(FgPaceProbe, PresentsFasterThanTheIntervalRefuteTheMarkers)
{
	// The markers say Presents, the interval is 1 / cap, and the driver spaces the game's frames by it after all: the
	// presents come at twice the cap. Frames again, and the same markers are not believed a second time.
	PaceGame g;
	g.markers(10, 16, 2);
	ASSERT_EQ(g.probe.pacing(), FgPacing::Presents);
	g.run(kCap60Ns / 2, kNotYet, kCap60Us, 2);
	EXPECT_EQ(g.probe.pacing(), FgPacing::Presents);
	g.run(kCap60Ns / 2, kByNow, kCap60Us, 2);
	EXPECT_EQ(g.probe.pacing(), FgPacing::Frames);
	g.markers(100, 2 * FgPaceProbe::kOobWindow, 1);
	g.markers(200, 64, 2);
	EXPECT_TRUE(g.probe.groupedPresents());
	EXPECT_EQ(g.probe.pacing(), FgPacing::Frames);
	// With the interval back at 2 / cap the presents come 1 / cap apart, half the interval: that is Frames.
	g.run(kCap60Ns, 5000 * kMs, 2 * kCap60Us, 2);
	EXPECT_EQ(g.probe.pacing(), FgPacing::Frames);
}

TEST(FgPaceProbe, PresentsOneIntervalApartSayPresents)
{
	// No markers, the interval is N / cap, and the presents come exactly one interval apart (the driver ran 0.4 % fast
	// in the measurement): it spaces the presents.
	for (double ratio : {0.975, 0.996, 1.0, 1.025})
	{
		PaceGame g;
		const uint32_t intervalUs = 2 * kCap60Us;
		const uint64_t gap = uint64_t(double(intervalUs) * 1000.0 * ratio);
		g.run(gap, kNotYet, intervalUs, 2);
		EXPECT_EQ(g.probe.pacing(), FgPacing::Frames) << ratio;
		g.run(gap, kByNow, intervalUs, 2);
		EXPECT_EQ(g.probe.pacing(), FgPacing::Presents) << ratio;
		EXPECT_FALSE(g.probe.groupedPresents());
		// And stays there with the interval at 1 / cap, where the presents are again one interval apart.
		g.run(uint64_t(double(kCap60Ns) * ratio), 5000 * kMs, kCap60Us, 2);
		EXPECT_EQ(g.probe.pacing(), FgPacing::Presents) << ratio;
	}
}

TEST(FgPaceProbe, FewPresentsASecondTakeEightPerWindow)
{
	// 4x at a cap of 24: the interval is a sixth of a second, and a window is its 8 presents (7 gaps), not half a second.
	PaceGame g;
	const uint32_t intervalUs = 166'667;
	const uint64_t gap = uint64_t(intervalUs) * 1000;
	g.run(gap, 4 * 7 * gap, intervalUs, 4);
	EXPECT_EQ(g.probe.pacing(), FgPacing::Frames);
	g.run(gap, 2 * gap, intervalUs, 4);
	EXPECT_EQ(g.probe.pacing(), FgPacing::Presents);
}

TEST(FgPaceProbe, AGameAtThatRateAnywayIsNotSpacedByTheDriver)
{
	// No markers, the interval is 2 / cap, and the game presents one interval apart for a reason of its own (30 game
	// frames a second from its own limiter under a cap of 120, or V-Sync at the cap / 2). That looks like a driver
	// that spaces the presents ...
	PaceGame g;
	const uint32_t intervalUs = 2 * kCap60Us;
	const uint64_t gap = 2 * kCap60Ns;
	g.run(gap, kNotYet + kByNow, intervalUs, 2);
	ASSERT_EQ(g.probe.pacing(), FgPacing::Presents);
	// ... until the interval is 1 / cap and the presents are as far apart as before.
	g.run(gap, kNotYet, kCap60Us, 2);
	EXPECT_EQ(g.probe.pacing(), FgPacing::Presents);
	g.run(gap, kByNow, kCap60Us, 2);
	EXPECT_EQ(g.probe.pacing(), FgPacing::Frames);
	// Not tried again under that interval, however long it lasts, nor on the swapchain that replaces this one ...
	g.run(gap, 10'000 * kMs, intervalUs, 2);
	EXPECT_EQ(g.probe.pacing(), FgPacing::Frames);
	PaceGame next;
	next.probe.reset(&g.probe);
	next.run(gap, 10'000 * kMs, intervalUs, 2);
	EXPECT_EQ(next.probe.pacing(), FgPacing::Frames);
	// ... but under another one (another cap or multiplier), where the presents are pinned again.
	const uint32_t otherUs = 3 * kCap60Us;
	g.run(3 * kCap60Ns, kNotYet + kByNow, otherUs, 3);
	EXPECT_EQ(g.probe.pacing(), FgPacing::Presents);
}

TEST(FgPaceProbe, ProbationEndsWhenThePresentsFollowTheInterval)
{
	// Presents pinned to 2 / cap, then to 1 / cap: the driver spaces them. A game that later runs slower than the cap,
	// at the old rate even, is just slow.
	PaceGame g;
	g.run(2 * kCap60Ns, kNotYet + kByNow, 2 * kCap60Us, 2);
	ASSERT_EQ(g.probe.pacing(), FgPacing::Presents);
	g.run(kCap60Ns, 3000 * kMs, kCap60Us, 2);
	g.run(2 * kCap60Ns, 10'000 * kMs, kCap60Us, 2);
	EXPECT_EQ(g.probe.pacing(), FgPacing::Presents);
	// A slower game in between: the presents moved, if not all the way.
	PaceGame h;
	h.run(2 * kCap60Ns, kNotYet + kByNow, 2 * kCap60Us, 2);
	h.run(kCap60Ns * 3 / 2, 10'000 * kMs, kCap60Us, 2);
	EXPECT_EQ(h.probe.pacing(), FgPacing::Presents);
}

TEST(FgPaceProbe, AWrongPresentsLetsLittleThrough)
{
	// Presents assumed from the timing, wrongly, and the game speeds up at once: more than 1 / kFastRatio of the cap
	// (5 % over) is noticed.
	for (double over : {1.07, 1.5, 2.0})
	{
		PaceGame g;
		g.run(2 * kCap60Ns, kNotYet + kByNow, 2 * kCap60Us, 2);
		ASSERT_EQ(g.probe.pacing(), FgPacing::Presents);
		g.run(uint64_t(double(kCap60Ns) / over), kNotYet + kByNow, kCap60Us, 2);
		EXPECT_EQ(g.probe.pacing(), FgPacing::Frames) << over;
	}
}

TEST(FgPaceProbe, FramesStay)
{
	// The driver spaces the game's frames: S presents per interval, evenly or in a burst, or fewer when the game is slow.
	for (uint32_t s : {2u, 3u, 4u})
		for (double ratio : {1.0 / s, 1.07 / s, 0.9, 0.96, 1.04, 1.5, 3.0})
		{
			PaceGame g;
			const uint32_t intervalUs = s * kCap60Us;
			g.run(uint64_t(double(intervalUs) * 1000.0 * ratio), 6000 * kMs, intervalUs, s);
			EXPECT_EQ(g.probe.pacing(), FgPacing::Frames) << s << " " << ratio;
		}
	// A burst: two presents 1 ms apart every interval.
	PaceGame g;
	for (int i = 0; i < 400; i++)
	{
		g.probe.onPresent(g.t, 2 * kCap60Us, 2);
		g.probe.onPresent(g.t + kMs, 2 * kCap60Us, 2);
		g.t += 2 * kCap60Ns;
	}
	EXPECT_EQ(g.probe.pacing(), FgPacing::Frames);
}

TEST(FgPaceProbe, PresentsStay)
{
	// The driver spaces the presents: one interval apart, or more when the game is slower than the cap.
	for (double ratio : {0.96, 0.996, 1.0, 1.3, 2.0, 5.0})
	{
		PaceGame g;
		g.markers(10, 16, 3);
		g.run(uint64_t(double(kCap60Ns) * ratio), 6000 * kMs, kCap60Us, 3);
		EXPECT_EQ(g.probe.pacing(), FgPacing::Presents) << ratio;
	}
}

TEST(FgPaceProbe, ThreeWindowsInARow)
{
	// Fast presents for 0.4 s, which is two windows at most (a window with more than 26 ms of them counts as fast),
	// then paced ones for three: over and over, no switch.
	PaceGame g;
	g.markers(10, 16, 2);
	g.run(kCap60Ns, 600 * kMs, kCap60Us, 2);   // the window after the change, not judged
	for (int i = 0; i < 12; i++)
	{
		g.run(kCap60Ns / 2, 400 * kMs, kCap60Us, 2);
		g.run(kCap60Ns, 1500 * kMs, kCap60Us, 2);
		ASSERT_EQ(g.probe.pacing(), FgPacing::Presents) << i;
	}
	g.run(kCap60Ns / 2, 2200 * kMs, kCap60Us, 2);
	EXPECT_EQ(g.probe.pacing(), FgPacing::Frames);
}

TEST(FgPaceProbe, AnotherIntervalStartsOver)
{
	// What was seen under one interval says nothing about the next, and its first window is not judged: the presents
	// queued under the old interval are in it.
	PaceGame g;
	g.markers(10, 16, 2);
	for (int i = 0; i < 10; i++)
	{
		g.run(kCap60Ns / 2, 1500 * kMs, kCap60Us, 2);
		g.run(kCap60Ns / 2, 1500 * kMs, kCap60Us + 100, 2);
		ASSERT_EQ(g.probe.pacing(), FgPacing::Presents) << i;
	}
}

TEST(FgPaceProbe, NothingToJudgeWithoutAnIntervalOrAGenerator)
{
	// No Reflex interval of the cap in force, or one present per game frame: the spacing of the presents says nothing.
	PaceGame g;
	g.markers(10, 16, 2);
	g.run(kCap60Ns / 4, 5000 * kMs, 0, 2);
	g.run(kCap60Ns / 4, 5000 * kMs, kCap60Us, 1);
	g.run(kCap60Ns / 4, 5000 * kMs, kCap60Us, 0);
	EXPECT_EQ(g.probe.pacing(), FgPacing::Presents);
	PaceGame f;
	f.run(2 * kCap60Ns, 5000 * kMs, 0, 2);
	f.run(kCap60Ns, 5000 * kMs, kCap60Us, 1);
	EXPECT_EQ(f.probe.pacing(), FgPacing::Frames);
	// Bits of each, never a whole window: nothing either.
	for (int i = 0; i < 40; i++)
	{
		g.run(kCap60Ns / 4, 300 * kMs, kCap60Us, 2);
		g.run(kCap60Ns / 4, 50 * kMs, kCap60Us, 1);
	}
	EXPECT_EQ(g.probe.pacing(), FgPacing::Presents);
}

TEST(FgPaceProbe, APauseIsNotPacing)
{
	// 17 presents at twice the interval's rate, then a pause of 300 ms: one interval apart on average, cycle after
	// cycle (16 gaps of 1 / 60 s and one of 18 / 60 s are 17 gaps of 2 / 60 s). Each pause starts the window again and
	// no run is half a second long, so nothing is judged.
	PaceGame g;
	const uint32_t intervalUs = 2 * kCap60Us;
	for (int i = 0; i < 60; i++)
	{
		for (int k = 0; k < 17; k++, g.t += kCap60Ns)
			g.probe.onPresent(g.t, intervalUs, 2);
		g.t += 17 * kCap60Ns;
	}
	EXPECT_EQ(g.probe.pacing(), FgPacing::Frames);
	// A clock that steps back starts the window again and no more.
	g.t -= 5000 * kMs;
	g.run(2 * kCap60Ns, kNotYet, intervalUs, 2);
	EXPECT_EQ(g.probe.pacing(), FgPacing::Frames);
	g.run(2 * kCap60Ns, kByNow + 600 * kMs, intervalUs, 2);
	EXPECT_EQ(g.probe.pacing(), FgPacing::Presents);
}

TEST(FgPaceProbe, ANewSwapchainKeepsWhatWasFound)
{
	PaceGame g;
	g.markers(10, 16, 2);
	g.run(kCap60Ns / 2, 3000 * kMs, kCap60Us, 2);
	ASSERT_EQ(g.probe.pacing(), FgPacing::Frames);   // refuted
	PaceGame next;
	next.probe.reset(&g.probe);
	EXPECT_EQ(next.probe.pacing(), FgPacing::Frames);
	EXPECT_TRUE(next.probe.groupedPresents());
	// Generation off and on again on the new swapchain: the markers stay refuted.
	next.markers(500, 2 * FgPaceProbe::kOobWindow, 1);
	ASSERT_FALSE(next.probe.groupedPresents());
	next.markers(600, 64, 2);
	EXPECT_TRUE(next.probe.groupedPresents());
	EXPECT_EQ(next.probe.pacing(), FgPacing::Frames) << "the markers stay refuted";

	// Presents, from the markers or from the timing alone.
	PaceGame b;
	b.markers(10, 16, 3);
	FgPaceProbe nextB;
	nextB.reset(&b.probe);
	EXPECT_EQ(nextB.pacing(), FgPacing::Presents);
	EXPECT_TRUE(nextB.groupedPresents());
	PaceGame c;
	c.run(2 * kCap60Ns, kNotYet + kByNow, 2 * kCap60Us, 2);
	ASSERT_EQ(c.probe.pacing(), FgPacing::Presents);
	nextB.reset(&c.probe);
	EXPECT_EQ(nextB.pacing(), FgPacing::Presents);
	EXPECT_FALSE(nextB.groupedPresents());
	// Nothing to take over: as new.
	nextB.reset();
	EXPECT_EQ(nextB.pacing(), FgPacing::Frames);
	EXPECT_FALSE(nextB.groupedPresents());
}

// ---------------------------------------------------------------------------------------
// The pieces together: a burst of S presents per game frame, paced by the limiter behind the gate
// ---------------------------------------------------------------------------------------

namespace {

class FakeClock final : public WaitClock
{
public:
	uint64_t t = 1'000'000'000;
	uint64_t now() override { return t; }
	bool sleepUntil(uint64_t deadline) override
	{
		if (deadline > t)
			t = deadline;
		return true;
	}
	void relax() override { t += 200; }
};

} // namespace

TEST(FgPacing, WaitOnlyAfterAGameFramesLastPresent)
{
	for (uint32_t s = 2; s <= 4; s++)
	{
		FakeClock clock;
		FrameLimiter limiter(clock);
		FgClassifier fg;
		GroupGate gate;
		fg.reset(FgHints(), 0, clock.t);
		const double cap = 120.0;
		std::vector<uint64_t> presentAt;
		std::vector<uint64_t> waited;
		uint64_t waitsBetween = 0;
		for (uint32_t frame = 0; frame < 400; frame++)
		{
			fg.onTick(clock.t, kGame);
			gate.onTick(kGame);
			clock.t += 2 * kMs;   // the game's work for the frame: far less than the cap allows
			for (uint32_t i = 0; i < s; i++)
			{
				fg.onPresent(clock.t, kGame);
				const FgPlan plan = planFg(fg.verdict(clock.t), 0, kAuto);
				presentAt.push_back(clock.t);
				clock.t += 50'000;   // the present call itself
				uint64_t w = 0;
				if (plan.presentWaitOk)
				{
					limiter.setInterval(fgIntervalNs(cap, plan.usedN, nullptr));
					if (!plan.gate || gate.shouldWait(plan.presentsPerFrame, kGame))
						w = limiter.wait();
				}
				else
					limiter.setInterval(0);
				waited.push_back(w);
				if (plan.gate && i + 1 < s && w != 0)
					waitsBetween++;
			}
		}
		const FgVerdict v = fg.verdict(clock.t);
		ASSERT_EQ(v.layout, FgLayout::SyncBurst) << s;
		// Never a wait between the presents of one game frame once the count is taken.
		EXPECT_EQ(waitsBetween, 0u) << s;
		// The last 100 game frames: one every s / cap, the presents of each back to back.
		const size_t n = presentAt.size();
		const uint64_t want = fgIntervalNs(cap, s, nullptr);
		for (size_t k = n - 100 * s; k + s < n; k += s)
		{
			EXPECT_NEAR(double(presentAt[k + s] - presentAt[k]), double(want), 1000.0) << s;
			for (uint32_t i = 1; i < s; i++)
				EXPECT_EQ(presentAt[k + i] - presentAt[k + i - 1], 50'000u) << s;
		}
	}
}

TEST(FgPacing, NoWaitWhileTheCountIsOpen)
{
	// From the first frame that shows more presents than game frames until the count is taken, nothing waits in a
	// present: a wait there would sit between a real frame and its generated one.
	FgClassifier fg;
	fg.reset(FgHints(), 0, 1);
	uint64_t t = 1'000'000'000;
	uint32_t waitsAllowed = 0;
	uint32_t frame = 0;
	for (; frame < 200; frame++)
	{
		fg.onTick(t, kGame);
		for (uint32_t i = 0; i < 2; i++)
		{
			fg.onPresent(t + 14 * kMs + i * 100'000, kGame);
			const FgPlan plan = planFg(fg.verdict(t + 14 * kMs + i * 100'000), 0, kAuto);
			if (plan.gate)
				break;
			// The first game frames cannot be told from a game without a generator that hands over queued frames.
			if (plan.presentWaitOk && frame > FgClassifier::kOverfullSlack)
				waitsAllowed++;
		}
		if (planFg(fg.verdict(t + 15 * kMs), 0, kAuto).gate)
			break;
		t += 16 * kMs;
	}
	EXPECT_EQ(waitsAllowed, 0u);
	EXPECT_LE(frame, kLockFrames);
}
