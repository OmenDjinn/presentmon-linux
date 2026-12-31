// SPDX-License-Identifier: MIT
// The overlay's Dear ImGui layout. Draws one borderless window from a Snapshot; knows nothing
// about Vulkan.
#pragma once

#include "hw_monitor.hpp"
#include "stats.hpp"

#include <pml/overlay_panels.hpp>
#include <pml/protocol.hpp>

#include <string>

struct ImFont;

namespace pml::layer::overlay {

struct UiParams
{
	const Snapshot *snapshot = nullptr;
	const HwReading *hw = nullptr;       // for the hardware panels; null = everything NA
	uint32_t panels = 0;                 // OverlayPanel bits, already resolved (never 0)
	pml::OverlayPosition position = pml::OverlayPosition::TopLeft;
	float scale = 1.0f;                  // 1.0 = 16 px font
	float displayWidth = 0;
	float displayHeight = 0;
	std::string runtimeLine;             // "DXVK  FIFO  2560x1440"
	std::string formatLine;              // "B8G8R8A8_SRGB  sRGB"
	std::string timingLine;              // "timing: pixel-out + queue-end"
	bool displayTiming = true;           // the swapchain can deliver screen times
	bool linearBlend = false;            // the swapchain blends in linear light (an _SRGB or scRGB format)
	bool capShown = false;               // a frame cap is selected (line drawn with kPanelCap)
	std::string capValue;                // "224 fps"
	std::string capDetail;               // "Reflex" / "wait 2.31 ms" / "auto: VRR off"
};

// Text sizes at scale 1: the frame rate, values, row names, and captions / units / details.
inline constexpr float kHeroFontPx = 40.0f;
inline constexpr float kBaseFontPx = 16.0f;
inline constexpr float kLabelFontPx = 14.0f;
inline constexpr float kSmallFontPx = 12.0f;

// Overlay scale when none is configured. The panel has a fixed width, so it follows the shorter
// swapchain edge: a portrait 1440x2560 screen gets the same panel as a landscape 2560x1440 one
// instead of a panel that covers half the width.
float autoOverlayScale(uint32_t width, uint32_t height);

using pml::kDefaultPanels;   // the set for OverlayControl::panels == 0

// Builds the window; call between ImGui::NewFrame() and ImGui::Render(), with the font already pushed.
void drawOverlayUi(const UiParams &params);

// Bakes every glyph drawOverlayUi() can use at this scale, so that none is added in the middle of a run (see
// asciiOnly). Call between NewFrame() and Render().
void bakeOverlayGlyphs(ImFont *font, float scale);

// One-line text form of what the overlay shows ("NA" where it shows NA). Used for the debug log and tests.
std::string snapshotSummary(const Snapshot &snapshot, bool displayTiming);

// Text that comes from the application (engine name, ...) with every byte outside printable ASCII
// replaced by '?': the font atlas holds only the warmed-up ASCII glyphs, and baking another glyph
// mid-frame makes Dear ImGui's Vulkan backend upload the atlas with a queue submit + wait-idle.
std::string asciiOnly(const std::string &text);

// Every printable ASCII character, used to bake the glyphs before the first real frame.
const char *glyphWarmupText();
// The few glyphs beyond ASCII the overlay draws itself ("±" of the VRR swing, "°" of the temperatures), baked with
// them.
inline constexpr unsigned kWarmupExtraGlyphs[] = {0x00B1, 0x00B0};

} // namespace pml::layer::overlay
