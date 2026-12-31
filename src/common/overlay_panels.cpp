// SPDX-License-Identifier: MIT
#include <pml/overlay_panels.hpp>

#include <cctype>

namespace pml {

namespace {

// `gpu`, `cpu` and `ram` are the hardware readings, the names people look for; the time each frame spends on the CPU
// and the GPU is cpu-time / gpu-time.
constexpr struct
{
	const char *name;
	uint32_t bit;
} kPanels[] = {
	{"fps", kPanelFps},           {"graph", kPanelFrameTimeGraph}, {"gpu", kPanelGpuHw},
	{"cpu", kPanelCpuHw},         {"ram", kPanelRam},              {"cpu-time", kPanelCpu},
	{"gpu-time", kPanelGpu},      {"latency", kPanelLatency},      {"vrr", kPanelVrr},
	{"cap", kPanelCap},           {"dropped", kPanelDropped},      {"swapchain", kPanelSwapchain},
};

uint32_t bitsOf(const std::string &name)
{
	if (name == "default")
		return kDefaultPanels;
	if (name == "all")
		return kAllPanels;
	if (name == "hw")
		return kHardwarePanels;
	for (const auto &p : kPanels)
		if (name == p.name)
			return p.bit;
	return 0;
}

} // namespace

bool parseOverlayPanels(std::string_view text, uint32_t current, uint32_t *panels, std::string *error)
{
	uint32_t set = 0;
	bool first = true;
	while (true)
	{
		const size_t comma = text.find(',');
		std::string item;
		for (char c : text.substr(0, comma))
			if (!std::isspace(static_cast<unsigned char>(c)))
				item += char(std::tolower(static_cast<unsigned char>(c)));
		const char sign = item.empty() ? 0 : item[0];
		if (sign == '+' || sign == '-')
			item.erase(0, 1);
		if (first && (sign == '+' || sign == '-'))
			set = current & kAllPanels ? current & kAllPanels : kDefaultPanels;
		first = false;
		const uint32_t bits = bitsOf(item);
		if (!bits)
		{
			if (error)
				*error = "unknown panel '" + item + "' (expected " + overlayPanelNames() + ", default, all or hw)";
			return false;
		}
		set = sign == '-' ? set & ~bits : set | bits;
		if (comma == std::string_view::npos)
			break;
		text.remove_prefix(comma + 1);
	}
	if (!set)
	{
		if (error)
			*error = "no panel left (use `presentmon overlay hide` to hide the overlay)";
		return false;
	}
	*panels = set == kDefaultPanels ? 0 : set;
	return true;
}

std::string describeOverlayPanels(uint32_t panels)
{
	panels &= kAllPanels;
	if (!panels || panels == kDefaultPanels)
		return "default";
	const bool onDefault = (panels & kDefaultPanels) == kDefaultPanels;
	std::string out = onDefault ? "default" : "";
	for (const auto &p : kPanels)
	{
		if (!(panels & p.bit) || (onDefault && (kDefaultPanels & p.bit)))
			continue;
		if (!out.empty())
			out += ',';
		if (onDefault)
			out += '+';
		out += p.name;
	}
	return out;
}

std::string overlayPanelNames()
{
	std::string out;
	for (const auto &p : kPanels)
		out += (out.empty() ? "" : ", ") + std::string(p.name);
	return out;
}

} // namespace pml
