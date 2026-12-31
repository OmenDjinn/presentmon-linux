// SPDX-License-Identifier: MIT
//
// The overlay's panel sets (OverlayControl::panels) and their names: one list for PRESENTMON_OVERLAY_PANELS, the
// CLI's --panels and what `presentmon overlay status` prints.
#pragma once

#include "protocol.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace pml {

// What OverlayControl::panels == 0 means.
inline constexpr uint32_t kDefaultPanels = kPanelFps | kPanelFrameTimeGraph | kPanelCpu | kPanelGpu | kPanelLatency |
                                           kPanelSwapchain | kPanelDropped | kPanelVrr | kPanelCap;
// The panels that need the hardware monitor.
inline constexpr uint32_t kHardwarePanels = kPanelGpuHw | kPanelCpuHw | kPanelRam;
inline constexpr uint32_t kAllPanels = kDefaultPanels | kHardwarePanels;

// Parses a comma-separated panel list into OverlayControl::panels (0 when it is the default set).
//   fps,graph,gpu      exactly these panels
//   +gpu,+ram,-vrr     changes `current` (0 = the default set): the list starts with a sign
//   default,+gpu       the default set and the GPU panel
// Besides the names of overlayPanelNames(): default, all, hw (= gpu, cpu, ram). Any case. False (and *error) for an
// unknown name or when no panel would be left.
bool parseOverlayPanels(std::string_view text, uint32_t current, uint32_t *panels, std::string *error);

// The set as parseOverlayPanels() reads it: "default", "default,+gpu,+ram", "fps,graph".
std::string describeOverlayPanels(uint32_t panels);

// "fps, graph, cpu-time, ...", for help texts.
std::string overlayPanelNames();

} // namespace pml
