// SPDX-License-Identifier: MIT
// FrameLimiter and the cap policy (frame_limiter.hpp), on a fake clock.
#include "frame_limiter.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <vector>

using namespace pml::layer;

namespace {

// Fake time: sleeping lands `wakeLateNs` after the requested time, a spin step costs `spinNs`.
class FakeClock final : public WaitClock
{
public:
	uint64_t t = 1'000'000'000;
	uint64_t wakeLateNs = 50'000;
	uint64_t spinNs = 200;
	uint64_t sleeps = 0;
	bool failSleeps = false;   // a sandbox that refuses every sleep
	uint64_t now() override { return t; }
	bool sleepUntil(uint64_t deadline) override
	{
		sleeps++;
		if (failSleeps)
			return false;
		if (deadline > t)
			t = deadline;
		t += wakeLateNs;
		return true;
	}
	void relax() override { t += spinNs; }
	void work(uint64_t ns) { t += ns; }
};

constexpr uint64_t ms(double v) { return uint64_t(v * 1'000'000.0); }

// Runs `frames` frames of `workNs` app work each and returns the release times.
std::vector<uint64_t> run(FrameLimiter &lim, FakeClock &clock, size_t frames, uint64_t workNs)
{
	std::vector<uint64_t> releases;
	for (size_t i = 0; i < frames; i++)
	{
		clock.work(workNs);
		lim.wait();
		releases.push_back(clock.t);
	}
	return releases;
}

} // namespace

TEST(FrameLimiter, HoldsAnExactRateOnAGrid)
{
	FakeClock clock;
	FrameLimiter lim(clock);
	lim.setInterval(ms(10));
	const auto r = run(lim, clock, 1001, ms(2));
	// After the first frame every release is within the spin step of its deadline, and the long-run rate is
	// exact (no drift from wake-up lateness).
	for (size_t i = 2; i < r.size(); i++)
	{
		const int64_t d = int64_t(r[i] - r[i - 1]) - int64_t(ms(10));
		EXPECT_LE(std::llabs(d), 400) << i;
	}
	const double avg = double(r.back() - r[1]) / double(r.size() - 2);
	EXPECT_NEAR(avg, double(ms(10)), 1.0);
	const LimiterStats s = lim.stats();
	EXPECT_EQ(s.reanchors, 0u);
	EXPECT_GE(s.waits, 999u);
	EXPECT_NEAR(s.meanWaitNs, double(ms(8)), double(ms(0.1)));
	EXPECT_LE(s.releaseP99Ns, 400u);
}

TEST(FrameLimiter, MarginAdaptsToLateWakeUps)
{
	// Wake-ups 300 us late (a busy machine, default timer slack): the first sleeps overshoot the initial
	// 200 us margin; the margin grows to 1.5 x 300 + 20 = 470 us and releases are on time again.
	FakeClock clock;
	clock.wakeLateNs = 300'000;
	FrameLimiter lim(clock);
	lim.setInterval(ms(10));
	run(lim, clock, 40, ms(2));
	EXPECT_EQ(lim.stats().marginNs, 470'000u);
	const auto r = run(lim, clock, 200, ms(2));
	for (size_t i = 1; i < r.size(); i++)
		EXPECT_LE(std::llabs(int64_t(r[i] - r[i - 1]) - int64_t(ms(10))), 400) << i;
}

TEST(FrameLimiter, MarginStaysWithinBounds)
{
	FakeClock clock;
	clock.wakeLateNs = 0;   // perfect wake-ups: the margin shrinks to the 30 us floor
	FrameLimiter lim(clock);
	lim.setInterval(ms(10));
	run(lim, clock, 100, ms(1));
	EXPECT_EQ(lim.stats().marginNs, uint32_t(FrameLimiter::kMinMarginNs));
	clock.wakeLateNs = ms(5);   // terrible wake-ups: capped at min(1 ms, T/4)
	run(lim, clock, 100, ms(1));
	EXPECT_EQ(lim.stats().marginNs, uint32_t(FrameLimiter::kMaxMarginNs));
	FrameLimiter fast(clock);
	fast.setInterval(ms(2));      // 500 fps: T/4 = 500 us
	run(fast, clock, 100, ms(0.2));
	EXPECT_EQ(fast.stats().marginNs, 500'000u);
}

TEST(FrameLimiter, ALateFrameMovesTheGridInsteadOfCatchingUp)
{
	// One 15 ms frame at a 10 ms cap: the next frame gets a full interval, not a 5 ms catch-up frame (a short
	// frame is a refresh-rate jump under VRR).
	FakeClock clock;
	FrameLimiter lim(clock);
	lim.setInterval(ms(10));
	auto r = run(lim, clock, 20, ms(2));
	clock.work(ms(15));
	lim.wait();
	const uint64_t lateRelease = clock.t;
	r = run(lim, clock, 5, ms(2));
	EXPECT_GE(r[0] - lateRelease, ms(10) - 400);
	EXPECT_LE(r[0] - lateRelease, ms(10) + 400);
	EXPECT_EQ(lim.stats().reanchors, 1u);
}

TEST(FrameLimiter, ClockSyncWaitsForTheNextTickAfterAHitch)
{
	// Back edge sync: one 25 ms frame at a 10 ms cap. Async (the default) lets the next frame start right after it
	// and carries on from there; clock sync makes it wait for the clock's next tick (two ticks missed, skipped), so
	// frames keep starting on the same phase.
	for (const bool clockSync : {false, true})
	{
		FakeClock clock;
		clock.wakeLateNs = 0;
		FrameLimiter lim(clock);
		lim.setInterval(ms(10));
		lim.setClockSync(clockSync);
		const auto before = run(lim, clock, 20, ms(2));
		const uint64_t phase = before.back() % ms(10);
		clock.work(ms(25));
		const uint64_t lateAt = clock.t;
		const uint64_t waited = lim.wait();
		const uint64_t released = clock.t;
		const auto after = run(lim, clock, 10, ms(2));
		if (!clockSync)
		{
			EXPECT_EQ(waited, 0u) << "async: the late frame's successor starts at once";
			EXPECT_EQ(lim.stats().reanchors, 1u);
			EXPECT_NEAR(double(after[0] - lateAt), double(ms(10)), 1000.0) << "then a whole interval from it";
		}
		else
		{
			EXPECT_NEAR(double(released - lateAt), double(ms(5)), 1000.0) << "waits for the next tick";
			EXPECT_EQ(lim.stats().skippedTicks, 2u);
			EXPECT_EQ(lim.stats().reanchors, 0u);
			for (uint64_t r : after)
				EXPECT_NEAR(double(r % ms(10)), double(phase), 1000.0) << "same phase as before the hitch";
		}
		for (size_t i = 1; i < after.size(); i++)
			EXPECT_NEAR(double(after[i] - after[i - 1]), double(ms(10)), 1000.0) << i;
	}
}

TEST(FrameLimiter, ClockSyncKeepsTheGridForWakeUpNoise)
{
	// Late by less than the tolerance: both stay on the grid (no tick skipped, no re-anchor).
	FakeClock clock;
	clock.wakeLateNs = 0;
	clock.spinNs = 100'000;
	FrameLimiter lim(clock);
	lim.setInterval(ms(10));
	lim.setClockSync(true);
	const auto r = run(lim, clock, 501, ms(3));
	EXPECT_EQ(lim.stats().skippedTicks, 0u);
	EXPECT_NEAR(double(r.back() - r[1]) / double(r.size() - 2), double(ms(10)), 200.0);
}

TEST(FrameLimiter, WakeUpNoiseStaysOnTheGrid)
{
	// Late by less than the tolerance (min(500 us, T/8)): no re-anchor, the rate stays exact.
	FakeClock clock;
	clock.wakeLateNs = 0;
	clock.spinNs = 100'000;   // coarse spin: releases up to 100 us late
	FrameLimiter lim(clock);
	lim.setInterval(ms(10));
	const auto r = run(lim, clock, 501, ms(3));
	EXPECT_EQ(lim.stats().reanchors, 0u);
	EXPECT_NEAR(double(r.back() - r[1]) / double(r.size() - 2), double(ms(10)), 200.0);
}

TEST(FrameLimiter, SlowerThanTheCapNeverWaits)
{
	FakeClock clock;
	FrameLimiter lim(clock);
	lim.setInterval(ms(10));
	run(lim, clock, 50, ms(12));
	const LimiterStats s = lim.stats();
	EXPECT_EQ(s.waits, 0u);
	EXPECT_EQ(clock.sleeps, 0u);
	EXPECT_LT(s.meanWaitNs, 1.0);
}

TEST(FrameLimiter, IntervalChangesReAnchorAndZeroIsOff)
{
	FakeClock clock;
	FrameLimiter lim(clock);
	EXPECT_EQ(lim.wait(), 0u) << "no cap";
	lim.setInterval(ms(10));
	run(lim, clock, 10, ms(1));
	lim.setInterval(ms(5));
	clock.work(ms(1));
	EXPECT_EQ(lim.wait(), 0u) << "the first frame after a change passes";
	const auto r = run(lim, clock, 10, ms(1));
	for (size_t i = 1; i < r.size(); i++)
		EXPECT_LE(std::llabs(int64_t(r[i] - r[i - 1]) - int64_t(ms(5))), 400);
	lim.setInterval(0);
	clock.work(ms(1));
	EXPECT_EQ(lim.wait(), 0u);
}

TEST(CapPolicy, VrrAutoCap)
{
	EXPECT_EQ(vrrAutoCap(240.0), 224.0);
	EXPECT_EQ(vrrAutoCap(239.991), 223.0);
	EXPECT_EQ(vrrAutoCap(144.0), 138.0);
	EXPECT_EQ(vrrAutoCap(120.0), 116.0);
	EXPECT_EQ(vrrAutoCap(165.0), 157.0);
	EXPECT_EQ(vrrAutoCap(20.0), 0.0);
	EXPECT_EQ(vrrAutoCap(std::nan("")), 0.0);
}

TEST(FrameLimiter, ARefusedSleepSpinsAndKeepsTheMargin)
{
	// clock_nanosleep and nanosleep both refused: the limiter still holds the rate (spinning), counts the failures,
	// and does not read the failed sleeps as perfect wake-ups (the margin stays where it was).
	FakeClock clock;
	clock.failSleeps = true;
	FrameLimiter lim(clock);
	lim.setInterval(ms(10));
	const auto r = run(lim, clock, 101, ms(2));
	for (size_t i = 2; i < r.size(); i++)
		EXPECT_NEAR(double(r[i] - r[i - 1]), double(ms(10)), 1000.0) << i;
	EXPECT_EQ(lim.stats().sleepFailures, 100u);
	EXPECT_EQ(lim.stats().marginNs, uint32_t(FrameLimiter::kInitialMarginNs));
}

TEST(FrameLimiter, IntervalIsBounded)
{
	FakeClock clock;
	FrameLimiter lim(clock);
	lim.setInterval(100'000'000'000ull);   // 0.01 fps from a corrupt control block
	EXPECT_EQ(lim.interval(), FrameLimiter::kMaxIntervalNs);
	clock.work(ms(1));
	lim.wait();
	const uint64_t t0 = clock.t;
	lim.wait();
	EXPECT_LE(clock.t - t0, FrameLimiter::kMaxIntervalNs + ms(1)) << "never holds a present longer than 1 s";
}

TEST(CapPolicy, EffectiveCap)
{
	AutoCapInfo on{1, 240.0, 48.0};
	AutoCapInfo off{2, 240.0, 48.0};
	EXPECT_EQ(effectiveCapFps(0, 144, on), 0.0) << "off";
	EXPECT_EQ(effectiveCapFps(1, 144, off), 144.0) << "fixed ignores VRR";
	EXPECT_EQ(effectiveCapFps(2, 0, on), 224.0);
	EXPECT_EQ(effectiveCapFps(2, 165, on), 165.0) << "auto with a lower user bound";
	EXPECT_EQ(effectiveCapFps(2, 300, on), 224.0);
	EXPECT_EQ(effectiveCapFps(2, 0, off), 0.0) << "auto: nothing without VRR";
	EXPECT_EQ(effectiveCapFps(2, 0, AutoCapInfo{}), 0.0);
	EXPECT_EQ(effectiveCapFps(1, -5, on), 0.0);
	// Outside 1..10000 fps (only a foreign writer of the control block can store that): no cap / no bound.
	EXPECT_EQ(effectiveCapFps(1, 0.01, on), 0.0);
	EXPECT_EQ(effectiveCapFps(1, 20000, on), 0.0);
	EXPECT_EQ(effectiveCapFps(1, std::nan(""), on), 0.0);
	EXPECT_EQ(effectiveCapFps(2, 0.5, on), 224.0) << "an invalid Auto bound is no bound";
	EXPECT_EQ(effectiveCapFps(1, 1.0, on), 1.0);
	EXPECT_EQ(effectiveCapFps(1, 10000.0, on), 10000.0);
}

TEST(CapPolicy, ReflexInterval)
{
	EXPECT_EQ(capIntervalUs(224.0), 4465u) << "ceil: never faster than the cap";
	EXPECT_EQ(capIntervalUs(100.0), 10000u);
	EXPECT_EQ(capIntervalUs(0.0), 0u);
	EXPECT_EQ(mergedIntervalUs(0, 4465), 4465u);
	EXPECT_EQ(mergedIntervalUs(16667, 4465), 16667u) << "the game's own lower cap stays";
}

// ---- Predictive edge sync -------------------------------------------------------------------

TEST(EdgePredictor, StartsWithoutDelayThenReleasesByTheSmallestSlack)
{
	EdgePredictor p;
	const uint64_t T = ms(10);
	EXPECT_EQ(p.lead(T), int64_t(T)) << "nothing seen: no delay";
	p.add(int64_t(ms(6)), T);
	EXPECT_EQ(p.lead(T), int64_t(T)) << "a whole interval: no delay before a window has passed";
	// 100 fps: windows of 100 presents. Slack 6-8 ms: the lead shrinks by half of 6 ms - margin (500 us + 2 ms / 8).
	for (int i = 1; i < 100; i++)
		p.add(int64_t(ms(i % 2 ? 8 : 6)), T);
	EXPECT_EQ(p.windowsDone(), 1u);
	const int64_t goal = int64_t(T) - (int64_t(ms(6)) - int64_t(ms(0.75)) + 1) / 2;
	// Slewed: at most T/64 (156 us) per present.
	int64_t before = p.lead(T);
	for (int i = 0; i < 30; i++)
	{
		p.add(int64_t(ms(5)), T);
		EXPECT_LE(before - p.lead(T), int64_t(T / 64)) << i;
		before = p.lead(T);
	}
	EXPECT_EQ(p.lead(T), goal);
	// A window whose smallest slack is the margin keeps the lead.
	for (int i = 30; i < 100; i++)
		p.add(int64_t(ms(0.75)) + (i % 2 ? int64_t(ms(2)) : 0), T);
	EXPECT_EQ(p.windowsDone(), 2u);
	p.add(int64_t(ms(1)), T);
	EXPECT_EQ(p.lead(T), goal);
}

TEST(EdgePredictor, ALatePresentRaisesTheLeadAtOnceAndOnlyOnce)
{
	EdgePredictor p;
	const uint64_t T = ms(10);
	for (int i = 0; i < 130; i++)
		p.add(int64_t(ms(i < 100 ? 6 : 3)), T);
	const int64_t lead = p.lead(T);   // 7.375 ms, slewed there
	p.add(-int64_t(ms(1)), T);       // 1 ms late
	EXPECT_EQ(p.lead(T), lead + int64_t(ms(1)) + EdgePredictor::kBaseMarginNs);
	// The next frame, still released under the old lead, is late too: no second raise on top.
	const int64_t raised = p.lead(T);
	p.add(-int64_t(ms(0.9)), T);
	EXPECT_EQ(p.lead(T), raised);
	// A game slower than the cap: the lead runs to two intervals (no delay) and stays there.
	for (int i = 0; i < 50; i++)
		p.add(-int64_t(ms(2)), T);
	EXPECT_EQ(p.lead(T), int64_t(2 * T));
	// A changed interval starts over.
	EXPECT_EQ(p.lead(ms(5)), int64_t(ms(5))) << "another interval: no delay";
	p.add(int64_t(ms(3)), ms(5));
	EXPECT_EQ(p.lead(ms(5)), int64_t(ms(5)));
}

TEST(EdgePredictor, DelayUntilSleepsOnlyToANearFutureTarget)
{
	FakeClock clock;
	clock.wakeLateNs = 0;
	EXPECT_EQ(delayUntil(clock, clock.t - 1, ms(10)), 0u) << "past";
	EXPECT_EQ(delayUntil(clock, clock.t + ms(11), ms(10)), 0u) << "too far away: stale";
	EXPECT_EQ(clock.sleeps, 0u);
	const uint64_t t0 = clock.t;
	EXPECT_EQ(delayUntil(clock, t0 + ms(4), ms(10)), ms(4));
	EXPECT_EQ(clock.t, t0 + ms(4));
	clock.failSleeps = true;
	EXPECT_EQ(delayUntil(clock, clock.t + ms(4), ms(10)), 0u) << "a refused sleep delays nothing (never spins)";
}

namespace {

enum class Edge { Back, Front, Predictive };

struct EdgeRun
{
	std::vector<double> startStepsMs;  // between frame starts (the game's own frame step)
	std::vector<double> intervalsMs;   // between the driver's present calls
	std::vector<double> latencyMs;     // frame start to its driver present
	uint64_t delayedNs = 0;            // predictive: total delay of frame starts
};

// One thread, as a native Vulkan game: the frame's work, the present call (front edge wait, the driver's present,
// back edge wait or the predictive delay), the next frame. Work per frame from `work`.
EdgeRun simulateEdge(Edge edge, const std::vector<uint64_t> &work, uint64_t T)
{
	FakeClock clock;
	clock.wakeLateNs = 5'000;
	FrameLimiter lim(clock);
	lim.setInterval(T);
	EdgePredictor pred;
	EdgeRun out;
	uint64_t lastPresent = 0, lastStart = 0;
	for (uint64_t w : work)
	{
		const uint64_t start = clock.t;
		if (lastStart)
			out.startStepsMs.push_back(double(start - lastStart) / 1e6);
		lastStart = start;
		clock.work(w);
		if (edge == Edge::Predictive && lim.nextDeadline())
			pred.add(int64_t(lim.nextDeadline()) - int64_t(clock.t), T);
		if (edge != Edge::Back)
			lim.wait();
		if (lastPresent)
			out.intervalsMs.push_back(double(clock.t - lastPresent) / 1e6);
		lastPresent = clock.t;
		out.latencyMs.push_back(double(clock.t - start) / 1e6);
		clock.work(50'000);   // the driver's present
		if (edge == Edge::Back)
			lim.wait();
		if (edge == Edge::Predictive && lim.nextDeadline())
		{
			const int64_t target = int64_t(lim.nextDeadline()) - pred.lead(T);
			if (target > 0)
				out.delayedNs += delayUntil(clock, uint64_t(target), 2 * T);
		}
	}
	return out;
}

// DXVK with V-Sync off: the game thread hands each frame to a submit thread (which presents it, after the front edge
// wait) and its Present(n) returns once the frame thread has released frame n-1, after that frame's present (and,
// predictive, after a delay to the release target published by that present). So the frame a release starts is
// presented two slots later. Front edge or predictive only.
EdgeRun simulateDxvk(Edge edge, const std::vector<uint64_t> &work, uint64_t T)
{
	FakeClock clock;   // the submit thread
	clock.wakeLateNs = 5'000;
	FrameLimiter lim(clock);
	lim.setInterval(T);
	EdgePredictor pred;
	EdgeRun out;
	const uint64_t t0 = clock.t;
	uint64_t signalPrev2 = t0, signalPrev1 = t0, lastCall = t0, lastPresent = 0;
	for (uint64_t w : work)
	{
		const uint64_t start = std::max(signalPrev2, lastCall);   // Present(n-1) returned
		const uint64_t call = start + w;
		lastCall = call;
		if (call > clock.t)
			clock.t = call;   // the submit thread takes the frame
		if (edge == Edge::Predictive && lim.nextDeadline())
			pred.add(int64_t(lim.nextDeadline()) - int64_t(clock.t), T);
		lim.wait();
		if (lastPresent)
			out.intervalsMs.push_back(double(clock.t - lastPresent) / 1e6);
		lastPresent = clock.t;
		out.latencyMs.push_back(double(clock.t - start) / 1e6);
		clock.work(50'000);
		uint64_t signal = std::max(clock.t, signalPrev1);   // the frame thread, after the present
		if (edge == Edge::Predictive && lim.nextDeadline())
		{
			const int64_t target = int64_t(lim.nextDeadline()) - pred.lead(T);
			if (target > int64_t(signal) && uint64_t(target) - signal <= 2 * T)
			{
				out.delayedNs += uint64_t(target) - signal;
				signal = uint64_t(target);
			}
		}
		signalPrev2 = signalPrev1;
		signalPrev1 = signal;
	}
	return out;
}

// Uniform work in [lo, hi] ms, deterministic.
std::vector<uint64_t> jitteryWork(size_t n, double lo, double hi)
{
	std::vector<uint64_t> w;
	uint64_t x = 0x9E3779B97F4A7C15ull;
	for (size_t i = 0; i < n; i++)
	{
		x = x * 6364136223846793005ull + 1442695040888963407ull;
		w.push_back(ms(lo + (hi - lo) * double(x >> 11) / double(1ull << 53)));
	}
	return w;
}

double spread(std::vector<double> v, size_t skip)
{
	v.erase(v.begin(), v.begin() + std::ptrdiff_t(std::min(skip, v.size())));
	std::sort(v.begin(), v.end());
	return v.back() - v.front();
}

double mean(const std::vector<double> &v, size_t skip)
{
	double s = 0;
	for (size_t i = skip; i < v.size(); i++)
		s += v[i];
	return s / double(v.size() - skip);
}

} // namespace

TEST(EdgeSync, PredictiveIsAsEvenAsFrontEdgeWithLessLatency)
{
	// 100 fps cap, work 2-4 ms per frame: back edge passes the work's variation to the present intervals; front edge
	// and predictive keep them on the grid; predictive starts frames just in time once its windows (100 presents
	// each, half steps) have converged: frame start to present ~ the longest work + margin (500 us + 2 ms / 8).
	const auto work = jitteryWork(1500, 2.0, 4.0);
	const EdgeRun back = simulateEdge(Edge::Back, work, ms(10));
	const EdgeRun front = simulateEdge(Edge::Front, work, ms(10));
	const EdgeRun pred = simulateEdge(Edge::Predictive, work, ms(10));
	EXPECT_GT(spread(back.intervalsMs, 2), 1.5) << "back edge: intervals follow the work";
	EXPECT_LT(spread(front.intervalsMs, 2), 0.02);
	EXPECT_LT(spread(pred.intervalsMs, 2), 0.02) << "predictive: no frame misses its deadline";
	EXPECT_NEAR(mean(front.latencyMs, 2), 10.0, 0.1) << "front edge: a frame starts a whole interval before its present";
	EXPECT_NEAR(mean(pred.latencyMs, 1000), 4.0 + 0.05 + 0.5 + 0.25, 0.3);
	EXPECT_LT(mean(pred.latencyMs, 1000), mean(back.latencyMs, 2) + 2.0);
	EXPECT_NEAR(mean(pred.intervalsMs, 2), 10.0, 0.01) << "the rate is the cap";
	// The game's own frame step (start to start) changes by at most the slew while the lead converges: no single
	// long simulation step (animation error).
	for (size_t i = 2; i < pred.startStepsMs.size(); i++)
		EXPECT_NEAR(pred.startStepsMs[i], 10.0, 10.0 / 64 + 0.02) << i;
}

TEST(EdgeSync, PredictiveFindsTheReleaseUnderDxvksTwoSlotPipeline)
{
	// Front edge on DXVK's submit thread: a frame starts two intervals before its present. Predictive, with the
	// hold on the frame thread as its delay, converges to frames that start just in time all the same.
	const auto work = jitteryWork(2000, 2.0, 4.0);
	const EdgeRun front = simulateDxvk(Edge::Front, work, ms(10));
	const EdgeRun pred = simulateDxvk(Edge::Predictive, work, ms(10));
	EXPECT_NEAR(mean(front.latencyMs, 10), 20.0, 0.2);
	EXPECT_LT(spread(pred.intervalsMs, 1500), 0.02);
	EXPECT_LT(mean(pred.latencyMs, 1500), 5.5);
	EXPECT_NEAR(mean(pred.intervalsMs, 1500), 10.0, 0.01);
}

TEST(EdgeSync, PredictiveNeverSlowsAGameBelowTheCap)
{
	// 12 ms of work at a 10 ms cap: every frame is late, nothing may delay the next one.
	const EdgeRun pred = simulateEdge(Edge::Predictive, std::vector<uint64_t>(300, ms(12)), ms(10));
	EXPECT_EQ(pred.delayedNs, 0u);
	EXPECT_NEAR(mean(pred.intervalsMs, 2), 12.05, 0.01);
}

TEST(EdgeSync, ASpikeFallsBackToFrontEdgeForAWindow)
{
	// One 25 ms frame among 3 ms ones at 100 fps: it misses (as with any limiter); the frames after it stay on the
	// grid (front edge until a window has passed), then frames start just in time again (half steps: a few windows).
	std::vector<uint64_t> work(1600, ms(3));
	work[800] = ms(25);
	const EdgeRun pred = simulateEdge(Edge::Predictive, work, ms(10));
	EXPECT_LT(pred.latencyMs[790], 4.0) << "just in time before the spike";
	for (size_t i = 802; i < pred.intervalsMs.size(); i++)
		EXPECT_NEAR(pred.intervalsMs[i], 10.0, 0.02) << i;
	EXPECT_GT(pred.latencyMs[850], 9.0) << "after the spike: front edge";
	EXPECT_LT(pred.latencyMs[1590], 4.0) << "windows later: just in time again";
}

TEST(CapPolicy, AntiLagMaxFps)
{
	EXPECT_EQ(antiLagFps(224.0), 224u);
	EXPECT_EQ(antiLagFps(141.0005), 141u) << "a cap set in milli-fps rounds to the whole rate";
	EXPECT_EQ(antiLagFps(59.94), 0u) << "maxFPS is whole: a fractional cap stays at the present";
	EXPECT_EQ(antiLagFps(0.0), 0u);
	EXPECT_EQ(antiLagFps(0.5), 0u);
	EXPECT_EQ(mergedAntiLagFps(0, 141), 141u);
	EXPECT_EQ(mergedAntiLagFps(60, 141), 60u) << "the game's own lower cap stays";
	EXPECT_EQ(mergedAntiLagFps(200, 141), 141u);
	EXPECT_EQ(mergedAntiLagFps(60, 0), 60u) << "no layer cap: the app's own";
}

// ---- HoldBlockProbe: does the hold on DXVK's timing poll block its presents? ----

namespace {

struct PollHoldRun
{
	int decidedAt = -1;              // the frame at which the probe found the presents blocked
	std::vector<double> latencyMs;   // frame start to present
};

// DXVK with V-Sync off and the cap's hold in its frame thread's timing poll. A frame's work starts once frame
// n - depth is released (2: IDXGIDevice1's maximum latency 1; 1: a game that waits for its own last frame), the
// submit thread submits it and presents, the frame thread then polls and is held until the cap's deadline.
// locked: a present takes the mutex the poll is held under (DXVK 3.2), so it starts only once the hold is over.
PollHoldRun simulatePollHold(bool locked, const std::vector<uint64_t> &work, uint64_t T, size_t depth = 2)
{
	constexpr uint64_t us = 1000;
	HoldBlockProbe probe;
	PollHoldRun out;
	const uint64_t t0 = ms(1000);
	uint64_t deadline = 0, call = t0, submitFree = t0;
	uint64_t holdStart[2] = {}, holdEnd[2] = {};   // of frame n-1, n-2
	uint64_t released[2] = {t0, t0};               // ... and when they released the game
	for (size_t n = 0; n < work.size(); n++)
	{
		const uint64_t start = std::max(released[depth - 1], call);
		call = start + work[n];
		const uint64_t submitted = std::max(call, submitFree) + 20 * us;
		uint64_t arrival = submitted + 10 * us;
		if (locked && submitted >= holdStart[0] && submitted < holdEnd[0])
			arrival = holdEnd[0] + 30 * us;
		// The last hold as the layer sees it when this present arrives: running ones have no end yet.
		const size_t last = holdStart[0] && holdStart[0] <= arrival ? 0 : 1;
		const uint64_t seenEnd = holdEnd[last] <= arrival ? holdEnd[last] : holdStart[last] - 1;
		if (probe.onPresent(arrival, submitted, holdStart[last], holdStart[last] ? seenEnd : 0, T) && out.decidedAt < 0)
			out.decidedAt = int(n);
		out.latencyMs.push_back(double(arrival - start) / 1e6);
		submitFree = arrival + 50 * us;
		const uint64_t poll = std::max(submitFree, released[0]) + 5 * us;
		deadline = deadline && poll <= deadline + T ? deadline + T : poll;
		holdStart[1] = holdStart[0];
		holdEnd[1] = holdEnd[0];
		released[1] = released[0];
		holdStart[0] = poll;
		holdEnd[0] = std::max(poll, deadline);
		released[0] = holdEnd[0] + 5 * us;
	}
	return out;
}

} // namespace

TEST(HoldBlockProbe, FindsAHoldThatBlocksThePresents)
{
	const PollHoldRun run = simulatePollHold(true, jitteryWork(200, 1.0, 5.0), ms(10));
	EXPECT_GT(mean(run.latencyMs, 20), 9.0) << "the model shows the cost: a finished frame waits out the hold";
	EXPECT_GE(run.decidedAt, int(HoldBlockProbe::kBlockedInARow) - 1);
	EXPECT_LT(run.decidedAt, 20);
	// Also at a high cap, where a hold is short.
	const PollHoldRun fast = simulatePollHold(true, jitteryWork(200, 0.2, 0.6), ms(2));
	EXPECT_GE(fast.decidedAt, 0);
	EXPECT_LT(fast.decidedAt, 40);
}

TEST(HoldBlockProbe, KeepsAHoldThatBlocksNothing)
{
	// Presents that don't take the poll's mutex (DXVK 3.1), from almost no work per frame to nearly the interval.
	for (const auto &[lo, hi] : {std::pair{0.02, 0.05}, {0.3, 0.3}, {1.0, 1.0}, {1.0, 5.0}, {0.05, 9.9}, {9.0, 9.9}, {5.0, 14.0}})
	{
		const PollHoldRun run = simulatePollHold(false, jitteryWork(3000, lo, hi), ms(10));
		EXPECT_EQ(run.decidedAt, -1) << lo << "-" << hi << " ms";
		EXPECT_LT(mean(run.latencyMs, 20), (lo + hi) / 2 + 0.5) << lo << "-" << hi << " ms";
	}
}

TEST(HoldBlockProbe, KeepsAHoldThePresentsNeverMeet)
{
	// A game that waits for its own last frame presents between holds: the mutex costs it nothing.
	for (const auto &[lo, hi] : {std::pair{0.02, 0.05}, {1.0, 5.0}, {9.0, 9.9}})
	{
		const PollHoldRun run = simulatePollHold(true, jitteryWork(3000, lo, hi), ms(10), 1);
		EXPECT_EQ(run.decidedAt, -1) << lo << "-" << hi << " ms";
		EXPECT_LT(mean(run.latencyMs, 20), (lo + hi) / 2 + 0.5) << lo << "-" << hi << " ms";
	}
}

TEST(HoldBlockProbe, OnlyBlockedPresentsInARowCount)
{
	HoldBlockProbe probe;
	uint64_t t = ms(1000);
	// A 10 ms hold that ends at t; its present was submitted 8 ms before and starts 50 us after.
	const auto blockedPresent = [&] {
		t += ms(10);
		return probe.onPresent(t + 50'000, t - ms(8), t - ms(10), t, ms(10));
	};
	for (uint32_t i = 0; i + 1 < HoldBlockProbe::kBlockedInARow; i++)
		EXPECT_FALSE(blockedPresent());
	// One that arrives 3 ms into a running hold: the hold does not keep presents out.
	t += ms(10);
	EXPECT_FALSE(probe.onPresent(t, t - 20'000, t - ms(3), t - ms(4), ms(10)));
	for (uint32_t i = 0; i + 1 < HoldBlockProbe::kBlockedInARow; i++)
		EXPECT_FALSE(blockedPresent());
	EXPECT_FALSE(probe.blocks());
	// Neither a blocked present nor one inside a hold: no change.
	t += ms(10);
	EXPECT_FALSE(probe.onPresent(t, t - 20'000, t - ms(9), t - ms(5), ms(10))) << "submitted after the hold";
	EXPECT_FALSE(probe.onPresent(t + ms(1), 0, t - ms(9), t + ms(1), ms(10))) << "submits on another thread";
	EXPECT_FALSE(probe.onPresent(t + ms(2), t - ms(1), t - ms(9), t + ms(2), ms(10))) << "an earlier present's submit";
	t += ms(10);
	EXPECT_TRUE(blockedPresent()) << "said once";
	EXPECT_TRUE(probe.blocks());
	EXPECT_FALSE(blockedPresent());
}
