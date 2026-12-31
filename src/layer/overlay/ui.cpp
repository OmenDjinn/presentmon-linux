// SPDX-License-Identifier: MIT
#include "ui.hpp"

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace pml::layer::overlay {

namespace {

// Text: white values, everything around them quieter, so the eye finds the numbers first.
constexpr ImU32 kValue = IM_COL32(255, 255, 255, 255);
constexpr ImU32 kLabel = IM_COL32(200, 206, 216, 255);     // row names
constexpr ImU32 kQuiet = IM_COL32(176, 184, 196, 255);     // captions, units, details
constexpr ImU32 kNaCol = IM_COL32(128, 135, 148, 255);
// States (never the only sign: a word or the number stands next to them).
constexpr ImU32 kGood = IM_COL32(10, 172, 35, 255);
constexpr ImU32 kWarn = IM_COL32(251, 179, 21, 255);
constexpr ImU32 kBad = IM_COL32(220, 60, 61, 255);
// Marks. The two graph lines are far apart for every kind of colour vision on this background (OKLab distance x 100:
// 27 or more for protan, deutan and tritan eyes); the meters are never compared with them.
constexpr ImU32 kGraphPresent = IM_COL32(51, 140, 237, 255);
constexpr ImU32 kGraphDisplay = IM_COL32(231, 102, 36, 255);
constexpr ImU32 kMeter = IM_COL32(0, 168, 136, 255);
// Solid, not translucent white: that would come out much brighter where the swapchain blends in linear light.
constexpr ImU32 kTrack = IM_COL32(56, 61, 73, 255);
constexpr ImU32 kHairline = IM_COL32(46, 50, 61, 255);
constexpr ImU32 kPlot = IM_COL32(23, 26, 35, 255);
// The panel lets a little of the game through. Blending in linear light (an _SRGB or scRGB swapchain) lets far more of a
// bright picture through than blending encoded values, so it needs a higher opacity for the same look. Over white the
// quietest text keeps a contrast of 6:1 or more either way (WCAG 2 asks for 4.5:1).
const ImVec4 kPanelColor = ImVec4(0.055f, 0.063f, 0.086f, 1.0f);
constexpr float kPanelAlphaEncoded = 0.86f;
constexpr float kPanelAlphaLinear = 0.97f;

// Layout at scale 1.
constexpr float kContentWidth = 368.0f;
constexpr float kPadX = 12.0f, kPadY = 10.0f;
constexpr float kLabelWidth = 70.0f;
constexpr float kRowHeight = 21.0f;
constexpr float kSmallRowHeight = 16.0f;
constexpr float kGroupGap = 13.0f;      // with a hairline in the middle
constexpr float kGraphHeight = 48.0f;

// Memory this full is close to spilling (VRAM into system memory, RAM into swap), which shows as stutter. Design
// choices, not measured limits. A GPU or CPU at 100 % is no problem and keeps its colour.
constexpr double kVramWarnPct = 95.0;
constexpr double kRamWarnPct = 90.0;

// A number and its unit in one string each, both fixed at the call.
struct Num
{
	char text[24];
	bool na;
};

Num num(double v, const char *fmt)
{
	Num n;
	n.na = isNA(v);
	std::snprintf(n.text, sizeof(n.text), n.na ? "NA" : fmt, v);
	return n;
}

// Milliseconds with two decimals, fewer when large, so that a long frame does not run into its caption.
Num ms(double v)
{
	return num(v, v < 100.0 ? "%.2f" : v < 1000.0 ? "%.1f" : "%.0f");
}

// Draws rows of text from the top down. Everything is placed by hand on a baseline: the overlay mixes four text
// sizes in a row and keeps numbers right-aligned in fixed columns so that they do not move while they change.
class Panel
{
public:
	Panel(float scale) : dl(ImGui::GetWindowDrawList()), font_(ImGui::GetFont()), k_(scale)
	{
		const ImVec2 at = ImGui::GetCursorScreenPos();
		left = at.x;
		right = at.x + px(kContentWidth);
		top_ = y = at.y;
	}
	// Reserves the drawn area, so that the window gets its size.
	~Panel() { ImGui::Dummy(ImVec2(right - left, y - top_)); }

	float px(float v) const { return v * k_; }
	float x(float v) const { return left + v * k_; }

	float width(float size, const char *s) const { return font_->CalcTextSizeA(fontSize(size), FLT_MAX, 0.0f, s).x; }

	// Text from x to the right; returns where it ends.
	float text(float at, float baseline, float size, ImU32 col, const char *s)
	{
		const float f = fontSize(size);
		const ImFontBaked *baked = font_->GetFontBaked(f);
		dl->AddText(font_, f, ImVec2(std::round(at), std::round(baseline - (baked ? baked->Ascent : f * 0.8f))), col, s);
		return at + width(size, s);
	}
	// Text that ends at x; returns where it starts.
	float textRight(float at, float baseline, float size, ImU32 col, const char *s)
	{
		const float start = at - width(size, s);
		text(start, baseline, size, col, s);
		return start;
	}
	// "2805 MHz" ending at x, the unit small. NA stands where the number would, without a unit.
	float valueRight(float at, float baseline, const Num &n, const char *unit = "", ImU32 col = kValue)
	{
		const float edge = at - (*unit ? width(kSmallFontPx, unit) + px(3.0f) : 0.0f);
		if (*unit && !n.na)
			text(edge + px(3.0f), baseline, kSmallFontPx, kQuiet, unit);
		return textRight(edge, baseline, kBaseFontPx, n.na ? kNaCol : col, n.text);
	}

	// Starts a row: returns its baseline and moves on to the next one.
	float row(const char *name, float height = kRowHeight)
	{
		const float baseline = y + px(height) - px(6.0f);
		if (name)
			text(left, baseline, kLabelFontPx, kLabel, name);
		y += px(height);
		used_ = true;
		return baseline;
	}
	float smallRow() { return row(nullptr, kSmallRowHeight) + px(2.0f); }

	// Space and a hairline before a new group, when something is above it.
	void group()
	{
		if (!used_)
			return;
		const float at = std::round(y + px(kGroupGap) * 0.5f);
		dl->AddRectFilled(ImVec2(left, at), ImVec2(right, at + std::max(1.0f, std::floor(k_))), kHairline);
		y += px(kGroupGap);
		used_ = false;
	}
	void used() { used_ = true; }

	// A row of up to three captioned times: "CPU time   busy 4.12   wait 1.02   ms".
	struct Cell
	{
		const char *caption;
		double value;
	};
	void times(const char *name, std::initializer_list<Cell> cells)
	{
		const float b = row(name);
		const float unit = width(kSmallFontPx, "ms") + px(3.0f);
		const float w = (right - unit - x(kLabelWidth)) / 3.0f;
		float cell = x(kLabelWidth);
		bool any = false;
		for (const Cell &c : cells)
		{
			text(cell + px(8.0f), b, kSmallFontPx, kQuiet, c.caption);
			const Num n = ms(c.value);
			textRight(cell + w, b, kBaseFontPx, n.na ? kNaCol : kValue, n.text);
			any = any || !n.na;
			cell += w;
		}
		if (any)
			text(cell + px(3.0f), b, kSmallFontPx, kQuiet, "ms");
	}

	// "GPU   97 %  [=====    ]": the row's percentage and its meter. Returns the baseline for the rest of the row.
	float meter(const char *name, double pct, bool warn)
	{
		const float b = row(name);
		valueRight(x(kLabelWidth + 42.0f), b, num(pct, "%.0f"), "%");
		const float x0 = x(kLabelWidth + 50.0f), x1 = x(kLabelWidth + 104.0f);
		const float h = px(6.0f), y1 = std::round(b - px(2.5f)), y0 = y1 - h;
		dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), kTrack, h * 0.5f);
		if (!isNA(pct) && pct > 0.0)
		{
			const float fill = std::max(h, (x1 - x0) * std::min(1.0f, float(pct) / 100.0f));
			dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + fill, y1), warn ? kWarn : kMeter, h * 0.5f);
		}
		return b;
	}

	// "8.2 / 15.9 GB" ending at x.
	void usedOfTotal(float at, float baseline, double used, double total)
	{
		constexpr double kGib = 1.0 / (1024.0 * 1024.0 * 1024.0);
		const Num t = num(total * kGib, total * kGib < 100.0 ? "%.1f" : "%.0f");
		const Num u = num(used * kGib, total * kGib < 100.0 ? "%.1f" : "%.0f");
		if (t.na || u.na)
		{
			valueRight(at, baseline, num(kNA, ""), "GB");
			return;
		}
		char rest[32];
		std::snprintf(rest, sizeof(rest), " / %s GB", t.text);
		const float start = textRight(at, baseline, kSmallFontPx, kQuiet, rest);
		textRight(start, baseline, kBaseFontPx, kValue, u.text);
	}

	// Small text from x on, broken at spaces where it would leave the panel.
	void details(float at, float baseline, const std::string &s)
	{
		size_t begin = 0;
		while (begin < s.size())
		{
			size_t end = s.size();
			while (end > begin && at + width(kSmallFontPx, s.substr(begin, end - begin).c_str()) > right)
			{
				const size_t space = s.rfind(' ', end - 1);
				if (space == std::string::npos || space <= begin)
					break;   // one long word: let it run out
				end = space;
			}
			text(at, baseline, kSmallFontPx, kQuiet, s.substr(begin, end - begin).c_str());
			begin = end;
			while (begin < s.size() && s[begin] == ' ')
				begin++;
			if (begin < s.size())
			{
				at = x(kLabelWidth + 8.0f);
				baseline = smallRow();
			}
		}
	}

	ImDrawList *dl;
	float left, right, y;

private:
	float fontSize(float size) const { return std::round(size * k_); }

	ImFont *font_;
	float k_;
	float top_;
	bool used_ = false;
};

void drawFps(Panel &p, const UiParams &u, const Snapshot &s, bool have)
{
	const double shown = !have ? kNA : u.displayTiming ? s.displayFps : s.presentFps;
	const float top = p.y;
	const float baseline = top + p.px(33.0f);
	const Num hero = num(shown, shown < 99.95 ? "%.1f" : "%.0f");
	const float end = p.text(p.left, baseline, kHeroFontPx, hero.na ? kNaCol : kValue, hero.text) + p.px(6.0f);
	p.text(end, baseline, kLabelFontPx, kLabel, "FPS");
	p.text(end, baseline - p.px(15.0f), kSmallFontPx, s.idle ? kWarn : kQuiet,
	       s.idle ? "idle" : u.displayTiming ? "on screen" : "presented");

	struct Stat
	{
		const char *caption;
		double value;
	};
	// Read from the right: the lows, then what the game presents when that differs from what reaches the screen.
	const Stat stats[] = {{"0.1% low", s.low01Fps}, {"1% low", s.low1Fps}, {"presented", s.presentFps}};
	float right = p.right;
	for (const Stat &st : stats)
	{
		if (st.caption[0] == 'p' && !u.displayTiming)
			continue;   // already the big number
		p.textRight(right, baseline - p.px(19.0f), kSmallFontPx, kQuiet, st.caption);
		const Num n = num(have ? st.value : kNA, "%.1f");
		p.textRight(right, baseline, kBaseFontPx, n.na ? kNaCol : kValue, n.text);
		right -= p.px(68.0f);
	}
	p.y = top + p.px(40.0f);
	p.used();

	// The frame times behind the rates. GQI: Gaming Quality Index, 1% low^2 / (60 * average fps); >= 1 means 1% lows
	// at 60 fps or more, steady.
	const float b = p.row("Frame");
	const float w = (p.right - p.x(kLabelWidth)) / 3.0f;
	const float x = p.x(kLabelWidth);
	p.text(x + p.px(8.0f), b, kSmallFontPx, kQuiet, "avg");
	p.valueRight(x + w, b, ms(have ? s.avgMs : kNA), "ms");
	p.text(x + w + p.px(12.0f), b, kSmallFontPx, kQuiet, "p99");
	p.valueRight(x + 2.0f * w + p.px(4.0f), b, ms(have ? s.p99Ms : kNA), "ms");
	p.text(x + 2.0f * w + p.px(26.0f), b, kSmallFontPx, kQuiet, "GQI");
	p.valueRight(p.right, b, num(have ? s.gqi : kNA, "%.2f"));
}

void drawGraph(Panel &p, const UiParams &u, const Snapshot &s, bool have)
{
	const bool plotted = have && s.graphCount > 1;
	// Vertical scale: the worst frame in view, but never below 2x the average so that a steady stream stays flat and
	// a hitch is obvious.
	double top = std::max<double>(s.graphMaxMs * 1.1, isNA(s.avgMs) ? 4.0 : s.avgMs * 2.0);
	top = std::clamp(top, 4.0, 250.0);

	// The key: which line is which, and what the top edge stands for.
	const float b = p.smallRow();
	float x = p.left;
	auto key = [&](ImU32 col, const char *name) {
		const float mid = std::round(b - p.px(4.0f));
		p.dl->AddRectFilled(ImVec2(x, mid - p.px(1.0f)), ImVec2(x + p.px(12.0f), mid + p.px(1.0f)), col);
		x = p.text(x + p.px(16.0f), b, kSmallFontPx, kQuiet, name) + p.px(12.0f);
	};
	key(kGraphPresent, u.displayTiming ? "presented" : "frame time");
	if (u.displayTiming)
		key(kGraphDisplay, "on screen");
	if (plotted)
	{
		char scale[24];
		std::snprintf(scale, sizeof(scale), "%.0f ms", top);
		p.textRight(p.right, b, kSmallFontPx, kQuiet, scale);
	}

	const float h = p.px(kGraphHeight), w = p.right - p.left;
	const ImVec2 o(p.left, p.y + p.px(1.0f));
	p.y += h + p.px(3.0f);
	const float hair = std::max(1.0f, std::floor(p.px(1.0f)));
	p.dl->AddRectFilled(o, ImVec2(o.x + w, o.y + h), kPlot);
	const float half = std::round(o.y + h * 0.5f);
	p.dl->AddRectFilled(ImVec2(o.x, half), ImVec2(o.x + w, half + hair), kHairline);
	if (!plotted)
	{
		p.text(o.x + p.px(6.0f), o.y + h * 0.5f - p.px(5.0f), kSmallFontPx, kNaCol, "collecting frame times...");
		return;
	}
	auto plot = [&](const float *vals, ImU32 col) {
		ImVec2 pts[kGraphPoints];
		int n = 0;
		for (int i = 0; i < kGraphPoints; i++)
			if (vals[i] > 0.0f)
				pts[n++] = ImVec2(o.x + w * float(i) / float(kGraphPoints - 1),
				                  o.y + h - h * std::min(1.0f, float(vals[i] / top)));
		if (n > 1)
			p.dl->AddPolyline(pts, n, col, std::max(1.5f, p.px(1.5f)), ImDrawFlags_None);
	};
	if (u.displayTiming)
		plot(s.graphDisplay, kGraphDisplay);
	plot(s.graphPresent, kGraphPresent);
}

void drawHardware(Panel &p, uint32_t panels, const HwReading &h)
{
	auto percent = [](double used, double total) { return total > 0.0 ? 100.0 * used / total : kNA; };
	const float clock = p.x(kLabelWidth + 172.0f), temperature = p.x(kLabelWidth + 222.0f);
	auto celsius = [&](float b, double v) { p.valueRight(temperature, b, num(v, "%.0f"), "\xC2\xB0" "C"); };
	if (panels & pml::kPanelGpuHw)
	{
		float b = p.meter("GPU", h.gpuUsagePct, false);
		p.valueRight(clock, b, num(h.gpuClockMhz, "%.0f"), "MHz");
		celsius(b, h.gpuTempC);
		p.valueRight(p.right, b, num(h.gpuPowerW, "%.0f"), "W");

		const double pct = percent(h.vramUsedBytes, h.vramTotalBytes);
		b = p.meter("VRAM", pct, pct >= kVramWarnPct);
		p.usedOfTotal(p.x(kLabelWidth + 208.0f), b, h.vramUsedBytes, h.vramTotalBytes);
		p.valueRight(p.right, b, num(h.vramClockMhz, "%.0f"), "MHz");
	}
	if (panels & pml::kPanelCpuHw)
	{
		const float b = p.meter("CPU", h.cpuUsagePct, false);
		p.valueRight(clock, b, num(h.cpuClockMhz, "%.0f"), "MHz");
		celsius(b, h.cpuTempC);
		// The busiest core, below the total's eye line: one full core caps many games at a low total.
		const float x = p.valueRight(p.right, b, num(h.cpuBusiestPct, "%.0f"), "%");
		p.textRight(x - p.px(4.0f), b, kSmallFontPx, kQuiet, "max");
	}
	if (panels & pml::kPanelRam)
	{
		const double pct = percent(h.ramUsedBytes, h.ramTotalBytes);
		const float b = p.meter("RAM", pct, pct >= kRamWarnPct);
		p.usedOfTotal(p.x(kLabelWidth + 208.0f), b, h.ramUsedBytes, h.ramTotalBytes);
		p.valueRight(p.right, b, num(h.ramSpeedMts, "%.0f"), "MT/s");
	}
}

// Like a monitor's refresh-rate OSD: "VRR  141 Hz  ±3  * stable" (the rate over the last 250 ms, its swing and the
// verdict over the last 2 s), the cause below when jittery or unstable; "VRR  off  fixed 120 Hz". The driver's VRR
// state comes from DRM (CapRuntime::vrrInfo). Without it (DRM unreadable in the game's container): "VRR?" when the
// data cannot tell (no known refresh, or the game itself on the refresh grid), "off" when the screen visibly snaps to
// a fixed grid.
void drawVrr(Panel &p, const Snapshot &s, bool have)
{
	using pml::metrics::VrrState;
	const pml::metrics::VrrReadout &v = s.vrr;
	const float b = p.row(v.state == VrrState::Unknown && have && s.hasDisplayInfo ? "VRR?" : "VRR");
	const float x = p.x(kLabelWidth + 8.0f);
	char buf[48];
	if (!have || !s.hasDisplayInfo || v.state == VrrState::NoData || isNA(v.hz))
	{
		const float end = p.text(x, b, kBaseFontPx, kNaCol, "NA");
		if (have && !s.hasDisplayInfo)
			p.text(end + p.px(8.0f), b, kSmallFontPx, kQuiet, "needs display times");
		return;
	}
	const float dot = p.px(4.0f);
	auto state = [&](float at, ImU32 col, const char *word) {
		p.dl->AddCircleFilled(ImVec2(at + dot, b - p.px(5.0f)), dot, col);
		return p.text(at + 2.0f * dot + p.px(6.0f), b, kBaseFontPx, kValue, word);
	};
	if (v.state == VrrState::Off)
	{
		const float end = state(x, kWarn, "off");
		if (!isNA(v.refreshHz))
		{
			std::snprintf(buf, sizeof(buf), "fixed %.0f Hz", v.refreshHz);
			p.text(end + p.px(10.0f), b, kSmallFontPx, kQuiet, buf);
		}
		return;
	}
	const int severity = pml::metrics::vrrStabilitySeverity(v.stability);
	p.valueRight(p.x(kLabelWidth + 60.0f), b, num(v.hz, "%.0f"), "Hz");
	std::snprintf(buf, sizeof(buf), "\xC2\xB1%.0f", std::min(v.swingHz, 9999.0));   // "±3"
	p.text(p.x(kLabelWidth + 72.0f), b, kBaseFontPx, kValue, buf);
	state(p.x(kLabelWidth + 118.0f), severity >= 2 ? kBad : severity == 1 ? kWarn : kGood,
	      pml::metrics::vrrStabilityLabel(v.stability));
	if (v.cause != pml::metrics::VrrCause::None)
		p.text(p.x(kLabelWidth + 118.0f) + 2.0f * dot + p.px(6.0f), p.smallRow(), kSmallFontPx, kQuiet,
		       pml::metrics::vrrCauseLabel(v.cause));
}

} // namespace

std::string snapshotSummary(const Snapshot &s, bool displayTiming)
{
	auto f = [](double v, const char *fmt) {
		char buf[32];
		if (isNA(v))
			return std::string("NA");
		std::snprintf(buf, sizeof(buf), fmt, v);
		return std::string(buf);
	};
	const bool d = displayTiming && s.hasDisplayInfo;
	std::string vrr = pml::metrics::vrrStabilityLabel(s.vrr.stability);
	std::replace(vrr.begin(), vrr.end(), ' ', '_');   // "at max" -> "at_max": one token per value
	std::string out = "present_fps=" + f(s.presentFps, "%.1f") + " shown_fps=" + f(d ? s.displayFps : kNA, "%.1f") +
	                  " avg_ms=" + f(s.avgMs, "%.2f") + " p99_ms=" + f(s.p99Ms, "%.2f") +
	                  " low1_fps=" + f(s.low1Fps, "%.1f") + " low01_fps=" + f(s.low01Fps, "%.1f") + " gqi=" + f(s.gqi, "%.2f") +
	                  " cpu_busy_ms=" + f(s.cpuBusyMs, "%.2f") + " cpu_wait_ms=" + f(s.cpuWaitMs, "%.2f") +
	                  " gpu_busy_ms=" + f(s.gpuBusyMs, "%.2f") + " gpu_wait_ms=" + f(s.gpuWaitMs, "%.2f") +
	                  " gpu_latency_ms=" + f(s.gpuLatencyMs, "%.2f") +
	                  " display_latency_ms=" + f(d ? s.displayLatencyMs : kNA, "%.2f") +
	                  " until_displayed_ms=" + f(d ? s.untilDisplayedMs : kNA, "%.2f") +
	                  " ready_to_screen_ms=" + f(d ? s.readyToScreenMs : kNA, "%.2f") +
	                  " dropped_pct=" + f(d ? s.droppedPct : kNA, "%.1f") +
	                  " vrr_state=" + pml::metrics::vrrStateLabel(s.vrr.state) + " vrr_hz=" + f(s.vrr.hz, "%.1f") +
	                  " vrr_swing_hz=" + f(s.vrr.swingHz, "%.1f") + " vrr=" + (vrr.empty() ? std::string("NA") : vrr) +
	                  " rows=" + std::to_string(s.rowsTotal);
	return out;
}

float autoOverlayScale(uint32_t width, uint32_t height)
{
	return std::clamp(float(std::min(width, height)) / 1440.0f, 0.75f, 3.0f);
}

std::string asciiOnly(const std::string &text)
{
	std::string out = text;
	for (char &c : out)
		if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) > 0x7e)
			c = '?';
	return out;
}

const char *glyphWarmupText()
{
	return " !\"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_`abcdefghijklmnopqrstuvwxyz{|}~";
}

void bakeOverlayGlyphs(ImFont *font, float scale)
{
	for (float size : {kHeroFontPx, kBaseFontPx, kLabelFontPx, kSmallFontPx})
	{
		ImFontBaked *baked = font->GetFontBaked(std::round(size * scale));
		if (!baked)
			continue;
		// The big number is digits only.
		for (const char *c = size == kHeroFontPx ? "0123456789.-NA" : glyphWarmupText(); *c; c++)
			baked->FindGlyph(ImWchar(*c));
		if (size != kHeroFontPx)
			for (unsigned g : kWarmupExtraGlyphs)
				baked->FindGlyph(ImWchar(g));
	}
}

void drawOverlayUi(const UiParams &u)
{
	if (!u.snapshot)
		return;
	const Snapshot &s = *u.snapshot;
	const float scale = u.scale;
	const float margin = 12.0f * scale;
	const bool right = u.position == pml::OverlayPosition::TopRight || u.position == pml::OverlayPosition::BottomRight;
	const bool bottom = u.position == pml::OverlayPosition::BottomLeft || u.position == pml::OverlayPosition::BottomRight;

	ImGuiStyle &st = ImGui::GetStyle();
	st.WindowPadding = ImVec2(kPadX * scale, kPadY * scale);
	st.ItemSpacing = ImVec2(0.0f, 0.0f);
	st.WindowRounding = 8.0f * scale;
	st.WindowBorderSize = 0.0f;
	st.WindowMinSize = ImVec2(1.0f, 1.0f);
	st.Colors[ImGuiCol_WindowBg] = kPanelColor;
	st.Colors[ImGuiCol_WindowBg].w = u.linearBlend ? kPanelAlphaLinear : kPanelAlphaEncoded;

	ImGui::SetNextWindowPos(ImVec2(right ? u.displayWidth - margin : margin, bottom ? u.displayHeight - margin : margin),
	                        ImGuiCond_Always, ImVec2(right ? 1.0f : 0.0f, bottom ? 1.0f : 0.0f));
	ImGui::SetNextWindowSize(ImVec2((kContentWidth + 2.0f * kPadX) * scale, 0.0f));
	const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings |
	                               ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
	                               ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoMove |
	                               ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_AlwaysAutoResize;
	if (!ImGui::Begin("##presentmon", nullptr, flags))
	{
		ImGui::End();
		return;
	}
	{
		Panel p(scale);
		const bool have = s.valid;
		const bool screen = u.displayTiming && have && s.hasDisplayInfo;
		auto V = [&](double v) { return have ? v : kNA; };
		auto D = [&](double v) { return screen ? v : kNA; };

		if (u.panels & pml::kPanelFps)
			drawFps(p, u, s, have);
		if (u.panels & pml::kPanelFrameTimeGraph)
			drawGraph(p, u, s, have);

		if (u.panels & pml::kHardwarePanels)
		{
			p.group();
			drawHardware(p, u.panels, u.hw ? *u.hw : HwReading());
		}

		// Where each frame's time goes, all in ms.
		if (u.panels & (pml::kPanelCpu | pml::kPanelGpu | pml::kPanelLatency))
			p.group();
		if (u.panels & pml::kPanelCpu)
			p.times("CPU time", {{"busy", V(s.cpuBusyMs)}, {"wait", V(s.cpuWaitMs)}});
		if (u.panels & pml::kPanelGpu)   // latency: from the frame's CPU start to its GPU start
			p.times("GPU time", {{"busy", V(s.gpuBusyMs)}, {"wait", V(s.gpuWaitMs)}, {"latency", V(s.gpuLatencyMs)}});
		if (u.panels & pml::kPanelLatency)   // to the screen: from the frame's start, its present, its last GPU work
			p.times("Latency", {{"total", D(s.displayLatencyMs)}, {"present", D(s.untilDisplayedMs)},
			                    {"ready", D(s.readyToScreenMs)}});

		const bool cap = (u.panels & pml::kPanelCap) && u.capShown;
		if ((u.panels & (pml::kPanelVrr | pml::kPanelDropped)) || cap)
			p.group();
		if (u.panels & pml::kPanelVrr)
			drawVrr(p, s, have);
		if (cap)
		{
			const float b = p.row("Cap");
			const float end = p.text(p.x(kLabelWidth + 8.0f), b, kBaseFontPx, kValue, u.capValue.c_str());
			p.details(end + p.px(10.0f), b, u.capDetail);
		}
		if (u.panels & pml::kPanelDropped)
		{
			const float b = p.row("Dropped");
			const Num n = num(D(s.droppedPct), "%.1f");
			float end = p.text(p.x(kLabelWidth + 8.0f), b, kBaseFontPx, n.na ? kNaCol : kValue, n.text);
			if (!n.na)
			{
				end = p.text(end + p.px(3.0f), b, kSmallFontPx, kQuiet, "%");
				char buf[48];
				std::snprintf(buf, sizeof(buf), "%u of %u frames", s.droppedCount, s.displayKnownCount);
				p.text(end + p.px(10.0f), b, kSmallFontPx, kQuiet, buf);
			}
		}

		if (u.panels & pml::kPanelSwapchain)
		{
			p.group();
			p.text(p.left, p.smallRow(), kSmallFontPx, kLabel, u.runtimeLine.c_str());
			p.text(p.left, p.smallRow(), kSmallFontPx, kQuiet, u.formatLine.c_str());
			p.text(p.left, p.smallRow(), kSmallFontPx, u.displayTiming ? kQuiet : kWarn, u.timingLine.c_str());
		}
	}
	ImGui::End();
}

} // namespace pml::layer::overlay
