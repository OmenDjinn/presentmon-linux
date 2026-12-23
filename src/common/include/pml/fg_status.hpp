// SPDX-License-Identifier: MIT
//
// Frame generation state of the frame cap: what the layer found out about frame generation in the game and what the cap
// does about it. The layer packs it into one word (SegmentHeader::fgStatus); the CLI, the GUI and the overlay decode it
// and print it with the functions below, so all three say the same thing.
//
// Two numbers that are easy to mix up:
//   N (usedN): presented frames per rendered frame, the multiplier the cap divides by. The cap is the presented rate,
//              rendered frames are paced at cap / N. (Not where the driver spaces the presents themselves by the
//              game's Reflex interval, presentPaced: the interval is then 1 / cap and N plays no part.)
//   S (seenS): presents the layer sees per game frame. 1 when the generator sits below the layer (the layer sees only
//              real frames), N when it sits above (the layer sees the generated frames too).
#pragma once

#include <cstdint>
#include <string>

namespace pml {

// How the game's presents reach the layer.
enum class FgLayout : uint32_t
{
	Unknown = 0,        // nothing to tell from (no Reflex calls, no hint)
	None = 1,           // one present per game frame
	Above = 2,          // one present per game frame and a multiplier above 1: the generator is below the layer
	SyncBurst = 3,      // S presents per game frame from the thread that starts the game frame
	AsyncReflex = 4,    // S evenly spaced presents per game frame from a thread of its own; the game calls Reflex
	Settling = 5,       // presents per game frame are changing (generation toggled, or not counted yet)
	Multi = 6,          // as AsyncReflex with the S presents in bursts (handed over at once)
	AsyncNoReflex = 7,  // a presenter thread of a frame generator and no Reflex calls
};

enum class FgConf : uint32_t
{
	None = 0,
	Medium = 1,         // from a hint (environment, thread name)
	High = 2,           // counted: presents per Reflex sleep, three windows of 16 game frames in a row
};

// Where the layout comes from.
enum class FgSource : uint32_t
{
	Observed = 0,
	Hint = 1,
	User = 2,           // CapControl::fgLayout
	Carried = 3,        // counted on the previous swapchain of this device
};

// Why the cap does not wait where it normally would, or is not applied at all (FgStatus::notApplied).
enum class FgWhy : uint32_t
{
	None = 0,
	NoTicks = 1,        // no Reflex calls to count presents per game frame with, and no layout set that needs none
	AsyncNoReflex = 2,  // generator presents from its own thread and the game has no Reflex: nowhere safe to wait
	ReflexOff = 3,      // only Reflex could carry the cap and its use is turned off (CapFlag kCapNoReflex)
	ReflexRejected = 4, // ... and the driver did not take the Reflex interval
	StaleTicks = 5,     // generation was counted and the game's Reflex calls stopped
	Settling = 6,       // presents per game frame not settled and no Reflex interval in force
};

struct FgStatus
{
	bool valid = false;         // false: cap off, or a layer without this field
	uint32_t usedN = 1;         // multiplier in use (1..6)
	uint32_t seenS = 0;         // presents per game frame counted at the layer (0 = not counted)
	FgConf conf = FgConf::None;
	FgLayout layout = FgLayout::Unknown;
	FgSource source = FgSource::Observed;
	FgWhy why = FgWhy::None;
	bool explicitN = false;     // multiplier set by the user (CapControl::fgMultiplier != 0)
	bool notApplied = false;    // the cap is not in force (see why)
	bool mismatch = false;      // the user's multiplier or layout disagrees with what the layer counted
	bool clamped = false;       // cap / N is below 1 fps: paced at 1 fps
	bool oscillating = false;   // the count changed more than 3 times in 10 s
	bool earlyForcedLate = false; // front edge or predictive placement is not possible here (several presents per
	                              // game frame, or nothing counted yet): async is used
	bool smoothMotionHint = false; // NVPRESENT_ENABLE_SMOOTH_MOTION=1 in the game's environment
	bool reflex = false;        // the interval is enforced through the game's Reflex sleep
	bool presentPaced = false;  // ... and the driver spaces every present by it, generated ones too (DLSS frame
	                            // generation): the interval is 1 / cap, whatever the multiplier

	bool operator==(const FgStatus &) const = default;
};

// Bits: 0-3 usedN, 4-7 seenS, 8-9 conf, 10-12 layout, 13-17 why, 18 explicitN, 19 notApplied, 20 mismatch,
// 21-22 source, 23 clamped, 24 oscillating, 25 earlyForcedLate, 26 smoothMotionHint, 27 reflex, 28 presentPaced,
// 63 valid.
// The rest is zero and reserved.
inline uint64_t encodeFgStatus(const FgStatus &s)
{
	if (!s.valid)
		return 0;
	return uint64_t(s.usedN & 0xfu) | uint64_t(s.seenS & 0xfu) << 4 | uint64_t(uint32_t(s.conf) & 0x3u) << 8 |
	       uint64_t(uint32_t(s.layout) & 0x7u) << 10 | uint64_t(uint32_t(s.why) & 0x1fu) << 13 |
	       uint64_t(s.explicitN) << 18 | uint64_t(s.notApplied) << 19 | uint64_t(s.mismatch) << 20 |
	       uint64_t(uint32_t(s.source) & 0x3u) << 21 | uint64_t(s.clamped) << 23 | uint64_t(s.oscillating) << 24 |
	       uint64_t(s.earlyForcedLate) << 25 | uint64_t(s.smoothMotionHint) << 26 | uint64_t(s.reflex) << 27 |
	       uint64_t(s.presentPaced) << 28 | uint64_t(1) << 63;
}

inline FgStatus decodeFgStatus(uint64_t w)
{
	FgStatus s;
	if (!(w >> 63))
		return s;
	s.valid = true;
	s.usedN = uint32_t(w) & 0xfu;
	if (s.usedN == 0)
		s.usedN = 1;
	s.seenS = uint32_t(w >> 4) & 0xfu;
	s.conf = FgConf(uint32_t(w >> 8) & 0x3u);
	s.layout = FgLayout(uint32_t(w >> 10) & 0x7u);
	s.why = FgWhy(uint32_t(w >> 13) & 0x1fu);
	s.explicitN = (w >> 18) & 1u;
	s.notApplied = (w >> 19) & 1u;
	s.mismatch = (w >> 20) & 1u;
	s.source = FgSource(uint32_t(w >> 21) & 0x3u);
	s.clamped = (w >> 23) & 1u;
	s.oscillating = (w >> 24) & 1u;
	s.earlyForcedLate = (w >> 25) & 1u;
	s.smoothMotionHint = (w >> 26) & 1u;
	s.reflex = (w >> 27) & 1u;
	s.presentPaced = (w >> 28) & 1u;
	return s;
}

// Why the cap is not applied, as a sentence fragment after "cap not applied: ". Empty when it is applied.
inline std::string fgNotAppliedReason(const FgStatus &s)
{
	if (!s.valid || !s.notApplied)
		return {};
	switch (s.why)
	{
	case FgWhy::NoTicks:
		// A layout set by hand that needs the game's Reflex calls (below-sync: they mark where a game frame starts).
		if (s.source == FgSource::User)
			return "the layout set by hand needs the game's Reflex calls to tell a game frame's last present, and "
			       "there are none; use the game's own limiter at cap / multiplier";
		// With a multiplier set, the layout is what is missing; without one, both.
		return s.explicitN ? "presents per game frame cannot be counted without the game's Reflex calls, so where the "
		                     "generator sits is not known (for one below the layer set that layout by hand)"
		                   : "presents per game frame cannot be counted without the game's Reflex calls (for a "
		                     "generator below the layer set the multiplier and that layout by hand)";
	case FgWhy::AsyncNoReflex:
		return "the frame generator presents from its own thread and the game has no Reflex; use the game's own "
		       "limiter at cap / multiplier";
	case FgWhy::ReflexOff:
		return "no safe place to wait at the present, and Reflex use is turned off";
	case FgWhy::ReflexRejected:
		return "no safe place to wait at the present, and the driver did not take the Reflex interval";
	case FgWhy::StaleTicks:
		return "the game's Reflex calls stopped (frame generation off now? set the multiplier to off)";
	case FgWhy::Settling:
		return "presents per game frame not settled yet";
	case FgWhy::None:
		break;
	}
	return "no safe place to wait";
}

// One line for the CLI and the GUI, after "fg: ". Empty when there is nothing to say (invalid status).
inline std::string describeFgStatus(const FgStatus &s)
{
	if (!s.valid)
		return {};
	const std::string n = std::to_string(s.usedN) + "x";
	const std::string seen = std::to_string(s.seenS) + "x";
	std::string out;
	if (s.explicitN && s.usedN == 1)
	{
		// Switched off by hand: the cap as without frame generation, whatever is counted or set.
		out = "off (set by hand)";
		if (s.seenS >= 2)
			out += ", " + seen + " seen at the layer";
	}
	else if (s.layout == FgLayout::Settling)
	{
		// The count is under way, or there is nothing to count with (then the cap is not applied and `why` says so).
		out = s.why == FgWhy::NoTicks      ? "not counted (no Reflex calls)"
		      : s.why == FgWhy::StaleTicks ? "not counted (the game's Reflex calls stopped)"
		                                   : "settling (counting presents per game frame)";
		out += ", using " + n + ", waits in the present suppressed";
	}
	else if (s.explicitN)
	{
		out = "set " + n;
		if (s.mismatch && s.seenS >= 2 && s.seenS != s.usedN)
			out += ", " + seen + " seen at the layer";
		switch (s.layout)
		{
		case FgLayout::Above:
			out += s.source == FgSource::User  ? " (generator below the layer, set by hand)"
			     : s.source == FgSource::Hint ? " (generator below the layer, from the Smooth Motion setting)"
			                                  : " (generator below the layer)";
			break;
		case FgLayout::SyncBurst:
			out += " (generated frames presented on the game's thread)";
			break;
		case FgLayout::AsyncReflex:
		case FgLayout::Multi:
			out += " (presents from another thread, paced through Reflex only)";
			break;
		case FgLayout::AsyncNoReflex:
			out += " (presenter thread, no Reflex)";
			break;
		case FgLayout::Unknown:
			if (s.usedN > 1)
				out += " (layout unknown)";
			break;
		default:
			break;
		}
		if (s.mismatch && s.layout == FgLayout::Above && s.seenS >= 2)
			out += "; the layer counts " + seen + ": the layout set by hand looks wrong";
	}
	else
	{
		switch (s.layout)
		{
		case FgLayout::SyncBurst:
		case FgLayout::AsyncReflex:
		case FgLayout::Multi:
			if (s.seenS >= 2)
			{
				out = "detected " + seen;
				if (s.layout == FgLayout::Multi)
					out += " in bursts from another thread";
				out += s.source == FgSource::Carried ? " (carried over)" : " (Reflex calls)";
				if (s.source == FgSource::User)
					out += ", layout set by hand";
				out += ", using " + n;
			}
			else
			{
				// A generator on its own thread, set by hand, and its frames are not counted (yet).
				out = s.source == FgSource::User ? "generator on its own thread (set by hand)"
				                                 : "presents from another thread";
				out += s.seenS == 1 ? ", one present per game frame counted" : ", presents per game frame not counted yet";
				out += ", using " + n;
			}
			break;
		case FgLayout::None:
		case FgLayout::Above:
			if (s.layout == FgLayout::Above && s.source == FgSource::User)
			{
				out = "generator below the layer (set by hand), multiplier not set, using 1x";
				if (s.mismatch && s.seenS >= 2)
					out += "; the layer counts " + seen + ": the layout set by hand looks wrong";
			}
			else if (s.smoothMotionHint)
				out = "Smooth Motion is on but its multiplier cannot be read, using 1x (set the multiplier)";
			else
				out = "none detected, using 1x";
			break;
		case FgLayout::AsyncNoReflex:
			if (s.source == FgSource::User)
				out = "generator on its own thread (set by hand), no Reflex calls, " +
				      (s.seenS >= 2 ? "using " + n : std::string("multiplier unknown"));
			else
				out = "presenter thread of a frame generator, multiplier unknown";
			break;
		default:
			out = s.smoothMotionHint ? "Smooth Motion is on, layer order unknown, using 1x"
			                         : "unknown (no Reflex calls), using 1x";
			break;
		}
	}
	// The multiplier is then not what paces: a number set by hand that differs from the count does no harm.
	if (s.presentPaced)
		out += "; the driver spaces the presented frames, Reflex interval at the cap itself";
	if (s.earlyForcedLate)
		out += "; front edge and predictive placement not possible, async used";
	if (s.clamped)
		out += "; cap / multiplier below 1 fps, paced at 1 fps";
	if (s.oscillating)
		out += "; count unstable";
	return out;
}

// Whether frame generation changes what the cap does, or the user has to do something about it (a layout set by hand
// counts: it decides where the cap may wait). Without it the CLI and the layer's log say nothing about frame generation
// (the common case: no frame generation at all).
inline bool fgStatusNotable(const FgStatus &s)
{
	if (!s.valid)
		return false;
	// Switched off by hand: the cap as without frame generation, so an open count, a generator's thread or Smooth
	// Motion's unreadable multiplier changes nothing. What still shows then (a generator counted all the same) is in
	// the other terms; the cap itself is always applied with the handling off (planFg returns the plain plan).
	const bool off = s.explicitN && s.usedN == 1;
	return s.notApplied || s.usedN > 1 || s.mismatch || s.earlyForcedLate || s.clamped ||
	       (!off && (s.smoothMotionHint || s.layout == FgLayout::Settling || s.layout == FgLayout::AsyncNoReflex)) ||
	       s.source == FgSource::User;
}

// Short form for the overlay's cap line, starting with ", ". Empty when frame generation plays no part.
// settingShown: the text before it already names a multiplier set by hand ("fg 3x", "fg off": `presentmon list`), so
// only what the layer adds to that is returned.
inline std::string describeFgShort(const FgStatus &s, bool settingShown = false)
{
	if (!s.valid)
		return {};
	if (s.notApplied)
		return ", fg: cap not applied";
	const std::string n = std::to_string(s.usedN) + "x";
	const std::string seen = std::to_string(s.seenS) + "x seen";
	// Switched off by hand comes before the layout: the cap is then as without frame generation, whatever is counted.
	if (s.explicitN && s.usedN == 1)
		return s.seenS < 2 ? std::string() : settingShown ? ", " + seen : ", fg off / " + seen;
	if (s.layout == FgLayout::Settling)
		return ", fg settling";
	if (s.explicitN)
	{
		// Another number counted than set, or any generated frames counted under the layout "above" (which says
		// the layer sees none, so the same number is a contradiction too).
		if (s.mismatch && s.seenS >= 2 && (s.seenS != s.usedN || s.layout == FgLayout::Above))
			return settingShown ? ", " + seen : ", fg " + n + " set / " + seen;
		return settingShown ? std::string() : ", fg " + n;
	}
	if (s.layout == FgLayout::Above && s.source == FgSource::User && s.mismatch && s.seenS >= 2)
		return ", fg 1x / " + seen;
	if (s.usedN > 1)
		return ", fg auto (" + n + ")";
	// Smooth Motion's frames are added below the layer and its multiplier cannot be read: the cap counts game frames
	// until one is set (the same cases as the long form's "set the multiplier").
	if (s.smoothMotionHint && (s.layout == FgLayout::None || s.layout == FgLayout::Above))
		return ", fg: set multiplier";
	return {};
}

} // namespace pml
