// SPDX-License-Identifier: MIT
#include "fg_detect.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string_view>

namespace pml::layer {

namespace {

// Carry word: bits 0-3 S, 4 same thread, 5 even, 8-63 the time a tick last confirmed it (ns >> 8).
constexpr uint64_t kCarrySMask = 0xf;
constexpr uint64_t kCarrySame = 1u << 4;
constexpr uint64_t kCarryEven = 1u << 5;

bool within(uint64_t nowNs, uint64_t thenNs, uint64_t spanNs)
{
	// Times of two threads: `then` may be a little after `now`.
	return thenNs != 0 && (nowNs <= thenNs || nowNs - thenNs <= spanNs);
}

} // namespace

FgHints parseFgHints(const char *smoothMotion, const char *instanceLayers)
{
	FgHints h;
	h.smoothMotionEnv = smoothMotion && std::strcmp(smoothMotion, "1") == 0;
	if (!h.smoothMotionEnv)
		return h;
	h.smoothMotionBelow = true;
	if (!instanceLayers)
		return h;
	// Top first, separated by ':' (the loader also takes ','). NVIDIA's layer named before this one: above it.
	std::string_view rest(instanceLayers);
	bool nvSeen = false;
	while (!rest.empty())
	{
		const size_t cut = rest.find_first_of(":,");
		const std::string_view name = rest.substr(0, cut);
		rest = cut == std::string_view::npos ? std::string_view() : rest.substr(cut + 1);
		if (name.find("NV_present") != std::string_view::npos)
			nvSeen = true;
		else if (name.find("presentmon") != std::string_view::npos)
		{
			if (nvSeen)
				h.smoothMotionBelow = false;
			break;
		}
	}
	return h;
}

FgHints fgHintsFromEnvironment()
{
	return parseFgHints(std::getenv("NVPRESENT_ENABLE_SMOOTH_MOTION"), std::getenv("VK_INSTANCE_LAYERS"));
}

bool fgIsGeneratorThreadName(const char *name)
{
	static constexpr char kFsrPresenter[] = "AMD FSR Present";   // "AMD FSR Presenter Thread", 15 characters kept
	return name && std::strncmp(name, kFsrPresenter, sizeof(kFsrPresenter) - 1) == 0;
}

uint64_t packFgCarry(uint32_t s, bool sameThread, bool even, uint64_t freshNs)
{
	if (s == 0 || s > FgClassifier::kMaxS)
		return 0;
	return uint64_t(s) | (sameThread ? kCarrySame : 0) | (even ? kCarryEven : 0) | (freshNs >> 8) << 8;
}

void FgClassifier::reset(const FgHints &hints, uint64_t carry, uint64_t nowNs)
{
	*this = FgClassifier();
	hints_ = hints;
	const uint32_t s = uint32_t(carry & kCarrySMask);
	const uint64_t freshNs = carry & ~uint64_t(0xff);
	if (s == 0 || s > kMaxS || !within(nowNs, freshNs, kLockKeepNs))
		return;
	lockedS_ = s;
	carried_ = true;
	sameVotes_ = carry & kCarrySame ? 4 : 0;
	evenVotes_ = carry & kCarryEven ? 4 : 0;
	// The age stays: a swapchain recreated again and again without a tick (a window being resized while the game's
	// Reflex calls have stopped) must not keep S alive for ever.
	lockFreshNs_ = std::min(freshNs, nowNs);
	hintVoid_ = s >= 2;
	generationSeen_ = s >= 2;
	cand_ = s;
}

bool FgClassifier::ticksFresh(uint64_t nowNs) const
{
	return within(nowNs, lastTickNs_, kTickFreshNs);
}

void FgClassifier::openWindow()
{
	winOpen_ = true;
	winTicks_ = 0;
	winPresents_ = 0;
	winOtherThread_ = 0;
	gapCount_ = 0;
}

uint64_t FgClassifier::tickGapNs() const
{
	const uint32_t n = std::min(tickGapCount_, kWindowTicks);
	if (n == 0)
		return 0;
	// The mean of the middle half: a hitch or one short frame does not move it, and frame times that alternate between
	// two values give the time between them.
	uint32_t gaps[kWindowTicks];
	for (uint32_t i = 0; i < n; i++)
	{
		// Sorted by insertion: 16 values at most.
		uint32_t j = i;
		for (; j > 0 && gaps[j - 1] > tickGapsUs_[i]; j--)
			gaps[j] = gaps[j - 1];
		gaps[j] = tickGapsUs_[i];
	}
	const uint32_t cut = n / 4;
	uint64_t sumUs = 0;
	for (uint32_t i = cut; i < n - cut; i++)
		sumUs += gaps[i];
	return std::max<uint64_t>(sumUs * 1000 / (n - 2 * cut), 1);
}

void FgClassifier::onTick(uint64_t nowNs, uint32_t tid)
{
	// A pause in the ticks: what was counted so far does not belong to one window.
	const bool restart = !winOpen_ || !ticksFresh(nowNs);
	if (restart)
	{
		// Nor does the window before the pause say what this one holds, or how long the game's frames are now.
		overfull_ = false;
		tickGapCount_ = 0;
		tickGapPos_ = 0;
		untried_ = true;
		openWindow();
	}
	else
	{
		tickGapsUs_[tickGapPos_] = nowNs > lastTickNs_ ? uint32_t((nowNs - lastTickNs_) / 1000) : 0;   // <= kTickFreshNs
		tickGapPos_ = (tickGapPos_ + 1) % kWindowTicks;
		tickGapCount_ = std::min(tickGapCount_ + 1, kWindowTicks);
		// Another thread calling (a game whose frames start on changing threads) does not end the window: S is counted
		// all the same. The window is then not one of presents on the thread that starts the game frame, so no wait
		// goes after "the game frame's last present" because of it.
		if (tid != tickTid_)
			winOtherThread_++;
	}
	lastTickNs_ = nowNs;
	tickTid_ = tid;
	if (lockedS_)
		lockFreshNs_ = nowNs;
	if (!restart && ++winTicks_ >= kWindowTicks)
	{
		evaluate(nowNs);
		openWindow();   // this tick opens the next window
	}
}

bool FgClassifier::onPresent(uint64_t nowNs, uint32_t tid)
{
	const bool changed = tid != presentTid_;
	presentTid_ = tid;
	// The ticks stopped: S stays for kLockKeepNs (a loading screen, a menu), then it is not known any more.
	// generationSeen_ stays: see verdict().
	if (lockedS_ && !within(nowNs, lockFreshNs_, kLockKeepNs))
	{
		lockedS_ = 0;
		carried_ = false;
		cand_ = 0;
		candStreak_ = 0;
		settling_ = false;
		settleSpent_ = false;
		overfull_ = false;
		winOpen_ = false;
	}
	if (winOpen_ && ticksFresh(nowNs))
	{
		if (winPresents_ > 0 && gapCount_ < kMaxGaps && nowNs >= lastPresentNs_)
			gapsUs_[gapCount_++] = uint32_t(std::min<uint64_t>((nowNs - lastPresentNs_) / 1000, UINT32_MAX));
		winPresents_++;
		if (tid != tickTid_)
			winOtherThread_++;
		// More presents than the counted S allows for the game frames of this window so far (the one in progress
		// included): the window cannot end clean at S any more. Its end is up to 16 game frames away, and until then
		// a wait placed by the old S would sit between a game frame's presents.
		// Without a counted S the same holds against one present per game frame: something generates, how much is
		// open.
		const uint64_t perFrame = std::max<uint32_t>(lockedS_, 1);
		if (winPresents_ > perFrame * (winTicks_ + 1) + kOverfullSlack)
		{
			// Game frames that began since the last tick without one count too, at the recent time between ticks: a
			// game that stops its Reflex calls and goes on presenting does not present more per game frame.
			const uint64_t gapNs = tickGapNs();
			const uint64_t untold = gapNs && nowNs > lastTickNs_ ? (nowNs - lastTickNs_) / gapNs : 0;
			if (winPresents_ > perFrame * (winTicks_ + 1 + untold) + kOverfullSlack)
			{
				if (lockedS_)
					overfull_ = true;
				else
					startSettling();
			}
		}
	}
	lastPresentNs_ = nowNs;
	return changed;
}

void FgClassifier::startSettling()
{
	if (settling_ || settleSpent_)
		return;
	settling_ = true;
	settleWindows_ = 0;
}

void FgClassifier::noteChange(uint64_t nowNs)
{
	for (size_t i = std::size(changeNs_) - 1; i > 0; i--)
		changeNs_[i] = changeNs_[i - 1];
	changeNs_[0] = nowNs ? nowNs : 1;
}

bool FgClassifier::unstable(uint64_t nowNs) const
{
	// More than 3 changes within kUnstableSpanNs: the 4th-last one is that recent.
	return within(nowNs, changeNs_[std::size(changeNs_) - 1], kUnstableSpanNs);
}

void FgClassifier::evaluate(uint64_t nowNs)
{
	const uint32_t count = winPresents_;
	if (count != 0)
		untried_ = false;
	const uint32_t s = std::clamp<uint32_t>((count + kWindowTicks / 2) / kWindowTicks, 1, kMaxS);
	const uint32_t expected = s * kWindowTicks;
	const bool same = winOtherThread_ == 0;
	// Presents from the tick's own thread come in order with the ticks. Presents from another thread do not: a game
	// frame's presents that land on a tick fall into either window, all S of them when they come back to back. Such a
	// window may be off by one game frame's presents.
	auto slackFor = [same](uint32_t perFrame) { return same ? kCleanSlack : std::max(kCleanSlack, perFrame); };
	const bool clean = count != 0 && (count > expected ? count - expected : expected - count) <= slackFor(s);
	// Evenly spaced: few gaps much shorter than the average one. A burst (real and generated frames presented back
	// to back) has every second gap near zero.
	bool even = true;
	if (gapCount_ >= 4)
	{
		uint64_t sum = 0;
		for (uint32_t i = 0; i < gapCount_; i++)
			sum += gapsUs_[i];
		const uint64_t shortBelow = sum * 2 / (uint64_t(gapCount_) * 5);   // 0.4 of the mean
		uint32_t shortGaps = 0;
		for (uint32_t i = 0; i < gapCount_; i++)
			if (gapsUs_[i] < shortBelow)
				shortGaps++;
		even = shortGaps * 4 <= gapCount_;
	}
	auto vote = [](uint32_t &votes, bool yes) {
		if (yes && votes < 4)
			votes++;
		else if (!yes && votes > 0)
			votes--;
	};
	if (lockedS_)
	{
		if (clean && s == lockedS_)
		{
			noisyStreak_ = 0;
			overfull_ = false;
			carried_ = false;   // counted on this swapchain now
			vote(sameVotes_, same);
			vote(evenVotes_, even);
			return;
		}
		// Unclean windows end a counted S only several in a row, and only when they show more presents than counted or
		// a number that rounds to another S. Fewer presents that still round to the counted S are frames that were
		// skipped (by the game, or generated ones left out in a hitch): they say nothing about the generator. A window
		// without any present (a minimized game that keeps calling its Reflex sleep) says nothing either way.
		if (!clean)
		{
			// Ahead of the count at some point and not at the end: presents that came in a bunch (after a hitch).
			if (count <= lockedS_ * kWindowTicks + slackFor(lockedS_))
				overfull_ = false;
			if (count == 0)
				return;
			if (s != lockedS_ || count > expected)
				noisyStreak_++;
			else
				noisyStreak_ = 0;
			if (noisyStreak_ < kNoisyDropWindows)
				return;
		}
		// The count changed (generation switched on or off, another multiplier): nothing is counted until it holds
		// again, and until then nothing may wait in a present.
		lockedS_ = 0;
		carried_ = false;
		noisyStreak_ = 0;
		overfull_ = false;
		settleSpent_ = false;
		startSettling();
		noteChange(nowNs);
		cand_ = clean ? s : 0;
		candStreak_ = clean ? 1 : 0;
		return;
	}
	// Not counted. A window that shows several presents per game frame keeps the waits out of the present, as the
	// change of a count does; a game whose presents and Reflex calls never fit a whole number gets its cap back.
	// Windows without any present (a minimized game) are not windows the count was tried in.
	if (clean && s >= 2)
		startSettling();
	if (settling_ && count != 0 && ++settleWindows_ >= kSettleWindows)
	{
		settling_ = false;
		settleSpent_ = true;
	}
	if (!clean)
	{
		if (candStreak_ > 0)
			candStreak_--;
		return;
	}
	if (s == cand_)
		candStreak_++;
	else
	{
		cand_ = s;
		candStreak_ = 1;
	}
	if (candStreak_ < (unstable(nowNs) ? kLockWindowsUnstable : kLockWindows))
		return;
	lockedS_ = s;
	carried_ = false;
	lockFreshNs_ = nowNs;
	noisyStreak_ = 0;
	settling_ = false;
	settleSpent_ = false;
	overfull_ = false;
	generationSeen_ = s >= 2;
	sameVotes_ = same ? 4 : 0;
	evenVotes_ = even ? 4 : 0;
	if (s >= 2)
		hintVoid_ = true;
}

FgVerdict FgClassifier::verdict(uint64_t nowNs) const
{
	FgVerdict v;
	v.ticksFresh = ticksFresh(nowNs);
	v.ticksOnPresentThread = v.ticksFresh && tickTid_ == presentTid_;
	v.generatorThread = generatorThread_;
	v.oscillating = unstable(nowNs);
	v.smoothMotionHint = hints_.smoothMotionEnv;
	if (lockedS_)
	{
		v.s = lockedS_;
		v.overfull = overfull_ && v.ticksFresh;   // without ticks the window does not end: it says nothing any more
		v.conf = pml::FgConf::High;
		v.source = carried_ ? pml::FgSource::Carried : pml::FgSource::Observed;
		v.sameThread = sameVotes_ >= 2;
		v.even = evenVotes_ >= 2;
		if (lockedS_ == 1)
			v.layout = pml::FgLayout::None;
		else if (v.sameThread)
			v.layout = pml::FgLayout::SyncBurst;
		else
			v.layout = v.even ? pml::FgLayout::AsyncReflex : pml::FgLayout::Multi;
		return v;
	}
	// Not counted. Something generates and how much is open:
	//   * generation was counted (three clean windows) and one present per game frame was not counted since. This
	//     outlives the ticks: a game that stops its Reflex calls while its generator keeps presenting must not get the
	//     waits back that would sit between generated frames. It ends with a count of 1, with the swapchain, or
	//     kSeenKeepNs after the last tick: a game whose generation and Reflex were both switched off gets its cap back.
	//     The flag itself stays, so ticks that come back start from "something generates" again.
	//   * the count just changed, or more presents came than game frames (startSettling). Only with fresh ticks and
	//     for kSettleWindows windows: a game without frame generation whose presents and Reflex calls do not come one
	//     to one keeps its cap at the present.
	//   * the first window of the game's Reflex calls has not ended (untried_): the wait would reach a generator's
	//     presents before the count can notice them.
	// Carried over and no tick on this swapchain yet: the last tick is the one of the swapchain before.
	const uint64_t lastTickNs = lastTickNs_ ? lastTickNs_ : lockFreshNs_;
	if ((generationSeen_ && within(nowNs, lastTickNs, kSeenKeepNs)) || (v.ticksFresh && (settling_ || untried_)))
		v.layout = pml::FgLayout::Settling;
	else if (generatorThread_ && !v.ticksFresh)
	{
		v.layout = pml::FgLayout::AsyncNoReflex;
		v.conf = pml::FgConf::Medium;
		v.source = pml::FgSource::Hint;
	}
	else if (hints_.smoothMotionEnv && hints_.smoothMotionBelow && !hintVoid_)
	{
		v.layout = pml::FgLayout::Above;
		v.conf = pml::FgConf::Medium;
		v.source = pml::FgSource::Hint;
	}
	return v;
}

uint64_t FgClassifier::carry() const
{
	return lockedS_ ? packFgCarry(lockedS_, sameVotes_ >= 2, evenVotes_ >= 2, lockFreshNs_) : 0;
}

void FgPaceProbe::reset(const FgPaceProbe *from)
{
	const FgPacing pacing = from ? from->pacing_ : FgPacing::Frames;
	const bool grouped = from && from->grouped_;
	const bool refuted = from && from->refuted_;
	const uint32_t pinnedRefutedUs = from ? from->pinnedRefutedUs_ : 0;
	*this = FgPaceProbe();
	pacing_ = pacing;
	grouped_ = grouped;
	refuted_ = refuted;
	pinnedRefutedUs_ = pinnedRefutedUs;
}

void FgPaceProbe::onOobPresent(uint64_t presentId)
{
	// A generator gives the presents of one game frame that frame's id: the same id as the marker before. Without a
	// generator every present has an id of its own (vkd3d-proton: one out-of-band pair per id).
	if (presentId != 0 && presentId == oobLastId_)
		oobRepeats_++;
	oobLastId_ = presentId;
	oobCount_++;
	if (!grouped_ && oobRepeats_ >= kOobGrouped)
	{
		grouped_ = true;
		if (!refuted_ && pacing_ != FgPacing::Presents)
		{
			pacing_ = FgPacing::Presents;
			pinnedAtUs_ = 0;
			restart(true);
		}
	}
	if (oobCount_ >= kOobWindow)
	{
		if (oobRepeats_ == 0)
			grouped_ = false;   // generation switched off; what the interval spaces is asked again when it is back
		oobCount_ = 0;
		oobRepeats_ = 0;
	}
}

void FgPaceProbe::restart(bool settle)
{
	winStartNs_ = 0;
	winPresents_ = 0;
	fastStreak_ = 0;
	pinnedStreak_ = 0;
	unmovedStreak_ = 0;
	settle_ = settle;
}

void FgPaceProbe::onPresent(uint64_t nowNs, uint32_t intervalUs, uint32_t s)
{
	const uint64_t lastNs = lastNs_;
	lastNs_ = nowNs;
	if (intervalUs == 0 || s < 2)
	{
		// Nothing to judge: the interval is not the cap's, or the layer sees one present per game frame.
		intervalUs_ = 0;
		restart(false);
		return;
	}
	if (intervalUs != intervalUs_)
	{
		// Another interval: the presents queued under the old one say nothing about it. The probation is for the one
		// interval that follows the switch.
		if (intervalUs_ != pinnedAtUs_)
			pinnedAtUs_ = 0;
		intervalUs_ = intervalUs;
		restart(true);
	}
	const uint64_t intervalNs = uint64_t(intervalUs) * 1000;
	if (winStartNs_ == 0 || nowNs - lastNs > std::max<uint64_t>(kPauseNs, 4 * intervalNs))
	{
		// The first present of a window, or a pause: the count starts here (a clock that steps back gives a huge
		// unsigned gap, a pause as well). The streaks stay: a hitch does not undo what the windows before it showed.
		winStartNs_ = nowNs;
		winPresents_ = 1;
		return;
	}
	winPresents_++;
	if (winPresents_ >= kWindowPresents && nowNs - winStartNs_ >= kWindowNs)
		closeWindow();
}

void FgPaceProbe::closeWindow()
{
	const double meanNs = double(lastNs_ - winStartNs_) / double(winPresents_ - 1);
	const double ratio = meanNs / (double(intervalUs_) * 1000.0);
	// The next window starts at this one's last present.
	winStartNs_ = lastNs_;
	winPresents_ = 1;
	if (settle_)
	{
		settle_ = false;
		return;
	}
	if (pacing_ == FgPacing::Presents)
	{
		fastStreak_ = ratio < kFastRatio ? fastStreak_ + 1 : 0;
		if (fastStreak_ >= kSwitchWindows)
		{
			pacing_ = FgPacing::Frames;
			refuted_ = true;
			pinnedAtUs_ = 0;
			restart(true);
			return;
		}
		if (pinnedAtUs_ != 0 && pinnedAtUs_ != intervalUs_)
		{
			// On probation, under the interval that followed the switch: did the presents follow it?
			if (std::abs(meanNs / (double(pinnedAtUs_) * 1000.0) - 1.0) > kPinnedBand)
			{
				pinnedAtUs_ = 0;   // they moved
				return;
			}
			if (++unmovedStreak_ >= kSwitchWindows)
			{
				pacing_ = FgPacing::Frames;
				pinnedRefutedUs_ = pinnedAtUs_;
				pinnedAtUs_ = 0;
				restart(true);
			}
		}
	}
	else
	{
		const bool pinned = intervalUs_ != pinnedRefutedUs_ && std::abs(ratio - 1.0) <= kPinnedBand;
		pinnedStreak_ = pinned ? pinnedStreak_ + 1 : 0;
		if (pinnedStreak_ >= kSwitchWindows)
		{
			pacing_ = FgPacing::Presents;
			pinnedAtUs_ = intervalUs_;
			restart(true);
		}
	}
}

uint32_t fgIntervalUs(double capFps, uint32_t n)
{
	if (!(capFps > 0.0) || !std::isfinite(capFps))
		return 0;
	// One division: a whole number of microseconds stays whole (cap 100, n 3: 30000, not 30001).
	const double us = std::ceil(1.0e6 * double(std::max<uint32_t>(n, 1)) / capFps);
	return n > 1 ? uint32_t(std::min(us, 1.0e6)) : (us >= 4.0e9 ? 0xffffffffu : uint32_t(us));
}

uint64_t fgIntervalNs(double capFps, uint32_t n, bool *clamped)
{
	if (clamped)
		*clamped = false;
	if (!(capFps > 0.0) || !std::isfinite(capFps))
		return 0;
	const double ns = 1.0e9 * double(std::max<uint32_t>(n, 1)) / capFps;
	if (n > 1 && ns > 1.0e9)
	{
		if (clamped)
			*clamped = true;
		return 1'000'000'000;
	}
	return uint64_t(std::llround(ns));
}

FgPlan planFg(const FgVerdict &v, uint32_t fgMultiplier, uint32_t fgLayout)
{
	using pml::FgLayout;
	using pml::FgWhy;
	const uint32_t m = fgMultiplier <= pml::kCapMaxFgMultiplier ? fgMultiplier : 0;   // 0: automatic
	const pml::CapFgLayout override =
	    fgLayout <= pml::kCapMaxFgLayout ? pml::CapFgLayout(fgLayout) : pml::CapFgLayout::Auto;
	FgPlan p;
	pml::FgStatus &st = p.status;
	st.seenS = v.s;
	st.conf = v.conf;
	st.layout = v.layout;
	st.source = v.source;
	st.explicitN = m != 0;
	st.oscillating = v.oscillating;
	st.smoothMotionHint = v.smoothMotionHint;
	st.mismatch = m != 0 && v.s >= 2 && m != v.s;

	// No wait at the present, no hold: only the game's Reflex sleep may carry the cap.
	auto reflexOnly = [&](FgWhy why) {
		p.presentWaitOk = false;
		p.holdOk = false;
		p.earlyOk = false;
		p.why = why;
	};
	// S presents per game frame from the thread that starts the game frame: wait after the last one.
	auto burst = [&](uint32_t s) {
		p.presentsPerFrame = s;
		p.gate = s >= 2;
		p.holdOk = false;
		p.earlyOk = false;
		if (!v.ticksOnPresentThread)
		{
			// No tick on this thread to count the presents from. Fresh ticks elsewhere: Reflex may still carry
			// the cap, and the layer names the reason if it does not.
			p.presentWaitOk = false;
			p.why = v.ticksFresh ? FgWhy::None : (v.s ? FgWhy::StaleTicks : FgWhy::NoTicks);
		}
	};

	// Frame generation handling switched off: the cap as without it, whatever was counted and whatever layout is set.
	if (m == 1)
		return p;

	switch (override)
	{
	case pml::CapFgLayout::Above:
		// The user says the generator is below the layer: every present here is a game frame.
		p.usedN = m ? m : 1;
		st.layout = FgLayout::Above;
		st.source = pml::FgSource::User;
		st.conf = pml::FgConf::High;
		st.mismatch = st.mismatch || v.s >= 2;
		break;
	case pml::CapFgLayout::BelowSync:
	{
		const uint32_t s = v.s ? v.s : m;   // counted, else what the user set (N = S when the layer sees them all)
		p.usedN = m ? m : (v.s ? v.s : 1);
		st.source = pml::FgSource::User;
		if (s == 0)
		{
			st.layout = FgLayout::Settling;   // nothing counted yet and no multiplier set
			reflexOnly(v.ticksFresh ? FgWhy::Settling : FgWhy::NoTicks);
			break;
		}
		st.layout = s >= 2 ? FgLayout::SyncBurst : FgLayout::None;
		st.conf = pml::FgConf::High;
		if (s >= 2)
			burst(s);
		break;
	}
	case pml::CapFgLayout::BelowAsync:
		p.usedN = m ? m : (v.s >= 2 ? v.s : 1);
		st.source = pml::FgSource::User;
		st.conf = pml::FgConf::High;
		st.layout = v.ticksFresh ? FgLayout::AsyncReflex : FgLayout::AsyncNoReflex;
		reflexOnly(v.ticksFresh ? FgWhy::None : FgWhy::AsyncNoReflex);
		break;
	case pml::CapFgLayout::Auto:
		switch (v.layout)
		{
		case FgLayout::None:
			// One present per game frame. A multiplier set by the user: its generator is below the layer.
			p.usedN = m ? m : 1;
			if (p.usedN > 1)
				st.layout = FgLayout::Above;
			break;
		case FgLayout::Above:
			p.usedN = m ? m : 1;   // Smooth Motion's multiplier cannot be read
			break;
		case FgLayout::SyncBurst:
			p.usedN = m ? m : v.s;
			burst(v.s);
			break;
		case FgLayout::AsyncReflex:
		case FgLayout::Multi:
			// S presents per game frame from another thread than the one that starts the game frame: evenly spaced
			// (the generator paces them itself), or in a bunch (a generator may hand them over at once for the driver
			// to space out, VK_NV_present_metering; not observed in a game, docs/FINDINGS.md 6). A wait in that
			// thread's present sits between them either way.
			p.usedN = m ? m : v.s;
			reflexOnly(v.ticksFresh ? FgWhy::None : FgWhy::StaleTicks);
			break;
		case FgLayout::Settling:
			p.usedN = m ? m : 1;
			reflexOnly(v.ticksFresh ? FgWhy::Settling : FgWhy::StaleTicks);
			break;
		case FgLayout::AsyncNoReflex:
			p.usedN = m ? m : 1;
			reflexOnly(FgWhy::AsyncNoReflex);
			break;
		case FgLayout::Unknown:
			// Nothing to tell the layout from. A multiplier alone does not say where the generator is: no wait
			// that could land between its frames.
			if (m > 1)
			{
				p.usedN = m;
				reflexOnly(v.ticksFresh ? FgWhy::Settling : FgWhy::NoTicks);
			}
			break;
		}
		// A frame generator's presenter thread: a wait in its present holds generated frames, whatever was counted.
		// (The name can only take waits away; it never picks a multiplier.)
		if (v.generatorThread && p.presentWaitOk && !p.gate)
			reflexOnly(v.ticksFresh ? FgWhy::None : FgWhy::AsyncNoReflex);
		break;
	}
	// The window in progress already holds more presents than the counted S allows: the count is about to change
	// (generation switched on, a higher multiplier). The multiplier in use stays until it has; a wait in the present
	// does not, it would sit between a game frame's presents. (overfull comes with fresh ticks only.)
	if (v.overfull && override != pml::CapFgLayout::Above && p.presentWaitOk)
		reflexOnly(FgWhy::Settling);
	st.usedN = p.usedN;
	return p;
}

pml::FgWhy fgNotAppliedWhy(pml::FgWhy planWhy, bool reflexSeen, bool allowReflex)
{
	using pml::FgWhy;
	// An open count with the game's Reflex calls running and their use switched off: the switch is what keeps the cap
	// away (and what the user can change), however the count ends.
	if (planWhy == FgWhy::Settling && reflexSeen && !allowReflex)
		return FgWhy::ReflexOff;
	if (planWhy != FgWhy::None)
		return planWhy;
	return !reflexSeen ? FgWhy::StaleTicks : allowReflex ? FgWhy::ReflexRejected : FgWhy::ReflexOff;
}

} // namespace pml::layer
