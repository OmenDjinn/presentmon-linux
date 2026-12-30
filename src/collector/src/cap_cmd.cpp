// SPDX-License-Identifier: MIT
// `presentmon cap <fps>|auto|off|status`: writes the CapControl area of live segments (src/layer/frame_limiter.hpp).
#include "commands.hpp"

#include "options.hpp"

#include <pml/clock.hpp>
#include <pml/fg_status.hpp>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <strings.h>
#include <unistd.h>

namespace pml::cli {

namespace {

void usage(FILE *out)
{
	std::fputs("usage: presentmon cap <fps>|auto|off|status [--process_name N] [--process_id P]\n"
	           "                      [--placement async|back|front|predictive] [--max F] [--reflex|--no-reflex]\n"
	           "                      [--compositor-gap US]\n"
	           "                      [--fg auto|off|1..6] [--fg-layer auto|above|below-sync|below-async]\n"
	           "  <fps>        cap at this frame rate (e.g. 141 or 59.94)\n"
	           "  auto         just under the VRR maximum of the output with VRR on (224 at 240 Hz); no cap while\n"
	           "               VRR is off. --max F also caps it at F\n"
	           "  off          no cap\n"
	           "  status       print the setting and what is in force\n"
	           "  --placement  where the cap waits (RivaTuner's names; late = async, early = front):\n"
	           "               async (default): after the driver's present, or, when the game has a frame-pacing\n"
	           "                 thread (DXVK, VKD3D), on that thread, as their own limiters do. Frames start evenly:\n"
	           "                 lowest latency, but uneven work per frame shows in the frame times. After a hitch\n"
	           "                 the cadence carries on from the late frame\n"
	           "               back (back edge sync): as async, on a fixed clock: after a hitch the next frame\n"
	           "                 waits for the clock's next tick (frames keep one phase; up to a frame more after\n"
	           "                 each hitch)\n"
	           "               front (front edge sync): before the present. Frames are presented evenly (the flattest\n"
	           "                 frame times, 1% and 0.1% lows closest to the average), about a frame more latency\n"
	           "               predictive: front edge sync, and each frame starts only as early as the slowest\n"
	           "                 frame of the last second needs: as even as front, latency close to async when the\n"
	           "                 game's work per frame is steady\n"
	           "               front and predictive never go through Reflex or Anti-Lag (they pace only frame starts),\n"
	           "               but for a Reflex game's first 16 frames. They need one present per game frame:\n"
	           "               where a frame generator presents several, async is used and the status says so\n"
	           "  --no-reflex  never use the game's Reflex (NV_low_latency2) interval or AMD Anti-Lag maxFPS with async\n"
	           "               or back; --reflex allows them again\n"
	           "  --compositor-gap US  (experimental) after each capped present, hold the game's next GPU work for\n"
	           "               US microseconds (0-3000, 0 = off) so the compositor gets the GPU for the frame just\n"
	           "               presented first: steadier screen times under VRR\n"
	           "  --fg         frame generation: presented frames per rendered frame (auto, off = 1, or 1..6; 2x\n"
	           "               works too). The cap is the presented rate: the game renders at cap / multiplier.\n"
	           "               auto (default) counts them from the game's Reflex calls\n"
	           "  --fg-layer   where this layer sits relative to the frame generator; auto (default) detects it\n"
	           "               above:       before the generator (NVIDIA Smooth Motion, lsfg-vk loaded after this\n"
	           "                            layer): the layer sees one present per game frame\n"
	           "               below-sync:  after a generator that presents its frames back to back on the game's\n"
	           "                            thread\n"
	           "               below-async: after a generator that presents from its own thread (FSR 3 frame\n"
	           "                            generation)\n"
	           "  Options not given keep their stored value. The status line 'cap not applied' means the layer found\n"
	           "  no place to wait that adds no latency and keeps the generated frames in order: use the game's own\n"
	           "  limiter at cap / multiplier.\n"
	           "  Without --process_name/--process_id every live layer-enabled process is addressed.\n",
	           out);
}

const char *methodName(uint32_t m)
{
	switch (pml::CapMethod(m))
	{
	case pml::CapMethod::None: return "none";
	case pml::CapMethod::PresentLate: return "wait after the present";
	case pml::CapMethod::PresentEarly: return "front edge sync (wait before the present)";
	case pml::CapMethod::Reflex: return "Reflex interval";
	case pml::CapMethod::FrameThread: return "hold on the game's frame-pacing thread";
	case pml::CapMethod::Predictive: return "predictive edge sync (frame start delayed after the present)";
	case pml::CapMethod::PredictiveFrameThread:
		return "predictive edge sync (frame start delayed on the game's frame-pacing thread)";
	case pml::CapMethod::AntiLag: return "AMD Anti-Lag maxFPS";
	}
	return "?";
}

// Placement names: RivaTuner's (async, back/front edge sync), the older late/early, and predictive; any case.
bool parsePlacement(const char *text, uint32_t *placement)
{
	if (!strcasecmp(text, "async") || !strcasecmp(text, "late"))
		*placement = uint32_t(pml::CapPlacement::Late);
	else if (!strcasecmp(text, "back"))
		*placement = uint32_t(pml::CapPlacement::Back);
	else if (!strcasecmp(text, "front") || !strcasecmp(text, "early"))
		*placement = uint32_t(pml::CapPlacement::Early);
	else if (!strcasecmp(text, "predictive"))
		*placement = uint32_t(pml::CapPlacement::Predictive);
	else
		return false;
	return true;
}

} // namespace

// pending: the setting was just written and the layer has not applied it yet (no present since).
std::string describeCap(const pml::CapControl &c, bool pending)
{
	if (!c.available)
		return "not available (the process runs an older layer: restart it)";
	char setting[96];
	switch (pml::CapMode(c.mode))
	{
	case pml::CapMode::Fixed:
		std::snprintf(setting, sizeof(setting), "%.3f fps", double(c.fpsMilli) / 1000.0);
		break;
	case pml::CapMode::Auto:
		if (c.fpsMilli)
			std::snprintf(setting, sizeof(setting), "auto (VRR), at most %.3f fps", double(c.fpsMilli) / 1000.0);
		else
			std::snprintf(setting, sizeof(setting), "auto (VRR)");
		break;
	default:
		std::snprintf(setting, sizeof(setting), "off");
		break;
	}
	std::string out = setting;
	if (c.mode != uint32_t(pml::CapMode::Off))
	{
		out += c.placement == uint32_t(pml::CapPlacement::Early)        ? ", front edge sync"
		       : c.placement == uint32_t(pml::CapPlacement::Predictive) ? ", predictive edge sync"
		       : c.placement == uint32_t(pml::CapPlacement::Back)       ? ", back edge sync"
		                                                                 : ", async";
		if (c.flags & pml::kCapNoReflex)
			out += ", no Reflex";
		if (c.compositorGapUs)
			out += ", compositor gap " + std::to_string(c.compositorGapUs) + " us";
		if (c.fgMultiplier == 1)
			out += ", fg off";
		else if (c.fgMultiplier > 1)
			out += ", fg " + std::to_string(c.fgMultiplier) + "x";
		switch (pml::CapFgLayout(c.fgLayout))
		{
		case pml::CapFgLayout::Above: out += ", fg layer above"; break;
		case pml::CapFgLayout::BelowSync: out += ", fg layer below-sync"; break;
		case pml::CapFgLayout::BelowAsync: out += ", fg layer below-async"; break;
		default: break;
		}
	}
	char state[192];
	if (pending)
		out += "; not applied yet (the game has not presented a frame since)";
	else if (c.effectiveMilli)
	{
		int n = std::snprintf(state, sizeof(state), "; in force: %.3f fps via %s", double(c.effectiveMilli) / 1000.0,
		                      methodName(c.method));
		if (c.method != uint32_t(pml::CapMethod::None) && c.method != uint32_t(pml::CapMethod::Reflex))
			std::snprintf(state + n, sizeof(state) - size_t(n), ", mean wait %.2f ms, release p99 %u us",
			              double(c.meanWaitUs) / 1000.0, c.lateP99Us);
		out += state;
	}
	else if (c.mode != uint32_t(pml::CapMode::Off))
	{
		out += "; in force: nothing";
		if (c.mode == uint32_t(pml::CapMode::Auto))
			out += c.vrr == 2 ? " (VRR is off on the game's screen)" : c.vrr == 0 ? " (VRR state unknown)" : "";
	}
	if (c.mode == uint32_t(pml::CapMode::Auto) && c.refreshMilli)
	{
		char hz[48];
		std::snprintf(hz, sizeof(hz), " (VRR output %.2f Hz)", double(c.refreshMilli) / 1000.0);
		out += hz;
	}
	return out;
}

namespace {

// auto, off, 1..6, with an optional "x" (2x): the multiplier for CapControl::fgMultiplier (0 = auto, 1 = off).
bool parseFgMultiplier(const std::string &v, uint32_t *out)
{
	if (strcasecmp(v.c_str(), "auto") == 0)
	{
		*out = 0;
		return true;
	}
	if (strcasecmp(v.c_str(), "off") == 0)
	{
		*out = 1;
		return true;
	}
	if (v.empty() || v[0] < '1' || v[0] > '9')
		return false;
	char *end = nullptr;
	const long n = std::strtol(v.c_str(), &end, 10);
	if (end == v.c_str() || (*end != '\0' && !((*end == 'x' || *end == 'X') && end[1] == '\0')) ||
	    n < 1 || n > long(pml::kCapMaxFgMultiplier))
		return false;
	*out = uint32_t(n);
	return true;
}

bool parseFgLayout(const std::string &v, uint32_t *out)
{
	static const struct { const char *name; pml::CapFgLayout layout; } kLayouts[] = {
		{ "auto", pml::CapFgLayout::Auto },
		{ "above", pml::CapFgLayout::Above },
		{ "below-sync", pml::CapFgLayout::BelowSync },
		{ "below-async", pml::CapFgLayout::BelowAsync },
	};
	for (const auto &l : kLayouts)
		if (strcasecmp(v.c_str(), l.name) == 0)
		{
			*out = uint32_t(l.layout);
			return true;
		}
	return false;
}

} // namespace

int runCap(const std::vector<std::string> &args)
{
	if (args.empty())
	{
		usage(stderr);
		return 1;
	}
	if (args[0] == "help" || matchArg(args[0], "help") || matchArg(args[0], "h") || matchArg(args[0], "?"))
	{
		usage(stdout);
		return 0;
	}
	const std::string &action = args[0];
	const bool status = action == "status";
	uint32_t mode = 0, fpsMilli = 0;
	if (!status)
	{
		if (strcasecmp(action.c_str(), "off") == 0)
			mode = uint32_t(pml::CapMode::Off);
		else if (strcasecmp(action.c_str(), "auto") == 0)
			mode = uint32_t(pml::CapMode::Auto);
		else
		{
			char *end = nullptr;
			const double fps = std::strtod(action.c_str(), &end);
			if (end == action.c_str() || *end != '\0' || !(fps >= 1.0 && fps <= 10000.0))
			{
				std::fprintf(stderr, "error: '%s' is not a frame rate (1-10000), 'auto', 'off' or 'status'.\n", action.c_str());
				usage(stderr);
				return 1;
			}
			mode = uint32_t(pml::CapMode::Fixed);
			fpsMilli = uint32_t(std::lround(fps * 1000.0));
		}
	}

	SegmentFilter filter;
	bool havePlacement = false, haveReflex = false, haveMax = false, haveGap = false, haveFg = false,
	     haveFgLayout = false;
	uint32_t gapUs = 0;
	uint32_t placement = 0, maxMilli = 0, fgMultiplier = 0, fgLayout = 0;
	bool reflex = true;
	for (size_t i = 1; i < args.size(); ++i)
	{
		std::string error;
		int r = filter.parse(args, i, &error);
		if (r < 0)
		{
			std::fprintf(stderr, "%s\n", error.c_str());
			return 1;
		}
		if (r > 0)
			continue;
		if (matchArg(args[i], "placement"))
		{
			if (i + 1 >= args.size() || !parsePlacement(args[i + 1].c_str(), &placement))
			{
				std::fputs("error: --placement expects async, back, front or predictive (or late, early).\n", stderr);
				return 1;
			}
			++i;
			havePlacement = true;
		}
		else if (matchArg(args[i], "compositor-gap"))
		{
			char *end = nullptr;
			const long v = i + 1 < args.size() ? std::strtol(args[i + 1].c_str(), &end, 10) : -1;
			if (i + 1 >= args.size() || end == args[i + 1].c_str() || *end != '\0' || v < 0 || v > 3000)
			{
				std::fputs("error: --compositor-gap expects microseconds (0-3000).\n", stderr);
				return 1;
			}
			++i;
			gapUs = uint32_t(v);
			haveGap = true;
		}
		else if (matchArg(args[i], "max"))
		{
			char *end = nullptr;
			const double f = i + 1 < args.size() ? std::strtod(args[i + 1].c_str(), &end) : 0.0;
			if (i + 1 >= args.size() || end == args[i + 1].c_str() || *end != '\0' || !(f >= 1.0 && f <= 10000.0))
			{
				std::fputs("error: --max expects a frame rate (1-10000).\n", stderr);
				return 1;
			}
			++i;
			maxMilli = uint32_t(std::lround(f * 1000.0));
			haveMax = true;
		}
		else if (matchArg(args[i], "fg"))
		{
			if (i + 1 >= args.size() || !parseFgMultiplier(args[i + 1], &fgMultiplier))
			{
				std::fputs("error: --fg takes auto, off or 1..6\n", stderr);
				return 1;
			}
			++i;
			haveFg = true;
		}
		else if (matchArg(args[i], "fg-layer"))
		{
			if (i + 1 >= args.size() || !parseFgLayout(args[i + 1], &fgLayout))
			{
				std::fputs("error: --fg-layer takes auto, above, below-sync or below-async\n", stderr);
				return 1;
			}
			++i;
			haveFgLayout = true;
		}
		else if (matchArg(args[i], "reflex") || matchArg(args[i], "no-reflex"))
		{
			reflex = matchArg(args[i], "reflex");
			haveReflex = true;
		}
		else
		{
			std::fprintf(stderr, "error: unrecognized option '%s'.\n", args[i].c_str());
			return 1;
		}
	}
	if (status && (havePlacement || haveReflex || haveMax || haveGap || haveFg || haveFgLayout))
	{
		std::fputs("error: options cannot be used with 'status'.\n", stderr);
		return 1;
	}
	if (haveMax && mode != uint32_t(pml::CapMode::Auto))
	{
		std::fputs("error: --max only applies to 'auto'.\n", stderr);
		return 1;
	}

	size_t unreadable = 0, hiddenStale = 0;
	auto found = findSegments(filter, &unreadable, &hiddenStale);
	size_t matched = 0;
	for (auto &f : found)
	{
		if (!f.alive)
			continue;
		pml::Segment &seg = *f.segment;
		const auto &h = seg.header();
		++matched;
		pml::CapControl ctl = pml::readCapControl(seg);
		bool pending = false;
		if (!status)
		{
			ctl.mode = mode;
			ctl.fpsMilli = mode == uint32_t(pml::CapMode::Auto) ? (haveMax ? maxMilli : 0) : fpsMilli;
			if (havePlacement)
				ctl.placement = placement;
			if (haveFg)
				ctl.fgMultiplier = fgMultiplier;
			if (haveFgLayout)
				ctl.fgLayout = fgLayout;
			if (haveGap)
				ctl.compositorGapUs = gapUs;
			if (haveReflex)
				ctl.flags = reflex ? (ctl.flags & ~uint32_t(pml::kCapNoReflex)) : (ctl.flags | pml::kCapNoReflex);
			const uint32_t written = pml::writeCapControl(seg, ctl);
			// The layer applies it on its next present and echoes the generation with its status: print that
			// status, not the one from before the change (a game that is not presenting applies it later).
			const uint64_t until = pml::monotonicNs() + 500'000'000ull;
			for (;;)
			{
				ctl = pml::readCapControl(seg);
				pending = ctl.available && int32_t(ctl.appliedGeneration - written) < 0;
				if (!pending || pml::monotonicNs() >= until)
					break;
				::usleep(10'000);
			}
		}
		std::printf("%s[%d]: cap %s\n", pml::headerString(h.processName).c_str(), int(h.pid),
		            describeCap(ctl, pending).c_str());
		// After the wait: the layer writes the frame generation status just before it acknowledges a generation.
		// Not acknowledged (the game is not presenting): the status is the one of the settings before, say nothing.
		const pml::FgStatus fg = pending ? pml::FgStatus() : pml::decodeFgStatus(pml::readFgStatus(seg));
		if (pml::fgStatusNotable(fg))
		{
			std::printf("frame generation: %s\n", pml::describeFgStatus(fg).c_str());
			const std::string why = pml::fgNotAppliedReason(fg);
			if (!why.empty())
				std::printf("cap not applied: %s\n", why.c_str());
		}
		if (!status && !ctl.available)
			std::fprintf(stderr, "warning: %s[%d] runs a layer without frame caps; the setting is stored but has no effect.\n",
			             pml::headerString(h.processName).c_str(), int(h.pid));
	}

	if (matched == 0)
	{
		const bool filtered = filter.pid != 0 || !filter.processNames.empty();
		if (filtered || !status)
		{
			std::fputs("no matching live layer-enabled process\n", stderr);
			return 1;
		}
		std::puts("no layer-enabled processes (start a game with PRESENTMON_LAYER=1)");
	}
	return 0;
}

} // namespace pml::cli
