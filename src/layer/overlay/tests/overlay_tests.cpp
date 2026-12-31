// SPDX-License-Identifier: MIT
// Unit tests for the overlay's CPU-side parts: rolling statistics (through the real metrics
// engine), hardware readings (from a made-up /proc and /sys), dump encoders, and the ImGui layout run headless.
#include "dump.hpp"
#include "hw_monitor.hpp"
#include "stats.hpp"
#include "ui.hpp"

#include <pml/clock.hpp>

#include <imgui.h>
#include <vulkan/vulkan.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace pml::layer::overlay;

namespace {

constexpr uint64_t kT0 = 5'000'000'000ull;

pml::SwapchainInfo makeInfo()
{
	pml::SwapchainInfo info = {};
	info.serial = 1;
	info.handle = 0x1234;
	info.width = 1280;
	info.height = 720;
	info.format = VK_FORMAT_B8G8R8A8_SRGB;
	info.colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
	info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
	info.timingFlags = pml::kSwapchainLayerTiming;
	info.timingStagesSupported = VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT | VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT;
	info.timingStagesUsed = info.timingStagesSupported;
	std::strcpy(info.engineName, "DXVK");
	return info;
}

// Frame n of a synthetic stream: presented every `periodNs`, shown `latencyNs` later, on a display
// that updates every `refreshNs`. dropEvery > 0: every n-th frame is replaced (no screen time).
pml::FrameRecord frame(uint64_t n, uint64_t periodNs, uint64_t latencyNs, int dropEvery = 0, bool display = true)
{
	pml::FrameRecord r = {};
	r.swapchainSerial = 1;
	r.swapchainHandle = 0x1234;
	r.frameIndex = n;
	r.presentId = n;
	r.presentStartNs = kT0 + n * periodNs;
	r.presentEndNs = r.presentStartNs + 100'000;
	r.readyNs = r.presentStartNs + 400'000;
	r.presentMode = VK_PRESENT_MODE_FIFO_KHR;
	r.flags = pml::kFrameTimingRequested | pml::kFrameTimingComplete;
	if (display)
	{
		if (dropEvery > 0 && n % dropEvery == 0)
			r.flags |= pml::kFrameNotDisplayed;
		else
		{
			r.screenNs = r.presentStartNs + latencyNs;
			r.screenStage = VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT;
			r.flags |= pml::kFrameDisplayed;
		}
	}
	return r;
}

} // namespace

TEST(Stats, SteadyStreamMatchesTheInput)
{
	OverlayStats stats(makeInfo(), 1, kT0);
	const uint64_t period = 4'166'667;   // 240 fps
	for (uint64_t n = 1; n <= 480; n++)
		stats.push(frame(n, period, 7'000'000));
	const uint64_t now = kT0 + 480 * period + 20'000'000;
	stats.update(now);
	const Snapshot &s = stats.snapshot();
	ASSERT_TRUE(s.valid);
	EXPECT_FALSE(s.idle);
	EXPECT_TRUE(s.hasDisplayInfo);
	EXPECT_NEAR(s.presentFps, 240.0, 1.0);
	EXPECT_NEAR(s.displayFps, 240.0, 1.0);
	EXPECT_NEAR(s.avgMs, 4.1667, 0.01);
	EXPECT_NEAR(s.p99Ms, 4.1667, 0.01);
	EXPECT_NEAR(s.low1Fps, 240.0, 1.0);
	EXPECT_NEAR(s.low01Fps, 240.0, 1.0);
	EXPECT_NEAR(s.displayLatencyMs, 7.0 + 4.1667 - 0.1, 0.05);   // PresentMon: screen time minus CPU start (end of the previous present call)
	EXPECT_NEAR(s.untilDisplayedMs, 7.0, 0.05);
	EXPECT_NEAR(s.readyToScreenMs, 6.6, 0.05);
	EXPECT_NEAR(s.droppedPct, 0.0, 1e-9);
	EXPECT_TRUE(isNA(s.gpuBusyMs)) << "no GPU data in the records";
	EXPECT_TRUE(isNA(s.gpuLatencyMs));
	EXPECT_GT(s.graphCount, 0);
	EXPECT_NEAR(s.graphPresent[kGraphPoints - 2], 4.1667f, 0.05f);
	EXPECT_NEAR(s.graphDisplay[kGraphPoints - 2], 4.1667f, 0.05f);
}

TEST(Stats, LowsAndPercentileSeeAnOutlier)
{
	OverlayStats stats(makeInfo(), 1, kT0);
	const uint64_t period = 10'000'000;   // 100 fps
	uint64_t t = 0;
	for (uint64_t n = 1; n <= 600; n++)
	{
		pml::FrameRecord r = frame(n, period, 8'000'000);
		// One 100 ms hitch in 600 frames, then everything shifts by it.
		if (n >= 500)
			t = 90'000'000;
		r.presentStartNs += t;
		r.readyNs += t;
		r.screenNs += t;
		stats.push(r);
	}
	stats.update(kT0 + 600 * period + t + 10'000'000);
	const Snapshot &s = stats.snapshot();
	ASSERT_TRUE(s.valid);
	// 600 frames: 0.1% low = the single 100 ms frame, 1% low = mean of the 6 slowest = (100+5*10)/6 ms.
	EXPECT_NEAR(s.low01Fps, 10.0, 0.5);
	EXPECT_NEAR(s.low1Fps, 1000.0 / ((100.0 + 5 * 10.0) / 6.0), 1.0);
	EXPECT_NEAR(s.p99Ms, 10.0, 0.01);   // the 99th percentile ignores the single spike
	EXPECT_GT(s.graphMaxMs, 90.0f);
}

TEST(Stats, DroppedFramesAreCounted)
{
	OverlayStats stats(makeInfo(), 1, kT0);
	const uint64_t period = 2'000'000;
	for (uint64_t n = 1; n <= 500; n++)
		stats.push(frame(n, period, 6'000'000, /*dropEvery=*/4));
	stats.update(kT0 + 500 * period + 10'000'000);
	const Snapshot &s = stats.snapshot();
	ASSERT_TRUE(s.valid);
	ASSERT_TRUE(s.hasDisplayInfo);
	EXPECT_NEAR(s.droppedPct, 25.0, 1.5);
	EXPECT_GT(s.droppedCount, 50u);
	// 3 of 4 frames are shown: 500 fps presented, 375 shown.
	EXPECT_NEAR(s.presentFps, 500.0, 3.0);
	EXPECT_NEAR(s.displayFps, 375.0, 8.0);
}

TEST(Stats, NoDisplayInfoGivesNaInsteadOfNumbers)
{
	OverlayStats stats(makeInfo(), 1, kT0);
	const uint64_t period = 8'333'333;
	for (uint64_t n = 1; n <= 240; n++)
		stats.push(frame(n, period, 0, 0, /*display=*/false));
	stats.update(kT0 + 240 * period + 10'000'000);
	const Snapshot &s = stats.snapshot();
	ASSERT_TRUE(s.valid);
	EXPECT_FALSE(s.hasDisplayInfo);
	EXPECT_NEAR(s.presentFps, 120.0, 1.0);
	EXPECT_TRUE(isNA(s.displayFps));
	EXPECT_TRUE(isNA(s.displayLatencyMs));
	EXPECT_TRUE(isNA(s.untilDisplayedMs));
	EXPECT_TRUE(isNA(s.droppedPct));
	EXPECT_NEAR(s.avgMs, 8.3333, 0.01);
}

TEST(Stats, GpuNumbersArePresentMonsGpuMetrics)
{
	// GPU work from 2 ms before the present call, 1.5 ms busy; ready 0.4 ms after the call.
	OverlayStats stats(makeInfo(), 1, kT0);
	const uint64_t period = 8'333'333;
	for (uint64_t n = 1; n <= 240; n++)
	{
		pml::FrameRecord r = frame(n, period, 6'000'000);
		if (n % 10 != 0)   // a few frames without GPU data do not blank the numbers
		{
			r.gpuStartNs = r.presentStartNs - 2'000'000;
			r.gpuBusyNs = 1'500'000;
		}
		stats.push(r);
	}
	stats.update(kT0 + 240 * period + 10'000'000);
	const Snapshot &s = stats.snapshot();
	ASSERT_TRUE(s.valid);
	EXPECT_NEAR(s.gpuBusyMs, 1.5, 1e-6);
	EXPECT_NEAR(s.gpuWaitMs, 2.4 - 1.5, 1e-6);   // (ready - GPU start) - busy
	// CPU start = end of the previous present call (previous start + 0.1 ms).
	EXPECT_NEAR(s.gpuLatencyMs, 8.333333 - 0.1 - 2.0, 1e-3);
}

TEST(Stats, VrrReadoutCountsPanelRefreshesAndNoticesAStall)
{
	// 30 fps with VRR on, on an NVIDIA output with a 48 Hz floor: the display engine re-scans every frame once,
	// so the panel refreshes 60 times a second (what the monitor's own counter shows), not 30.
	using pml::metrics::VrrStability;
	OverlayStats stats(makeInfo(), 1, kT0);
	const uint64_t period = 33'333'333;
	for (uint64_t n = 1; n <= 300; n++)
		stats.push(frame(n, period, 4'000'000));
	pml::metrics::VrrContext ctx;
	ctx.refreshHz = 239.991;
	ctx.vrrMinHz = 48;
	ctx.driver = pml::metrics::DriverVrr::On;
	ctx.floor = pml::metrics::VrrFloor::Rescan;
	stats.setVrrContext(ctx);
	const uint64_t end = kT0 + 300 * period;
	stats.update(end + 50'000'000);
	EXPECT_NEAR(stats.snapshot().vrr.hz, 60.0, 0.5);
	EXPECT_NEAR(stats.snapshot().vrr.lowHz, 48.0, 0.1);
	EXPECT_NEAR(stats.snapshot().vrr.highHz, 80.0, 0.5);
	EXPECT_EQ(stats.snapshot().vrr.stability, VrrStability::BelowRange);
	EXPECT_NE(snapshotSummary(stats.snapshot(), true).find("vrr_hz=60.0"), std::string::npos)
	    << snapshotSummary(stats.snapshot(), true);
	EXPECT_NE(snapshotSummary(stats.snapshot(), true).find("vrr=below_range"), std::string::npos);

	// The game stops presenting: after a moment the readout says so and shows the panel's floor, not 60 Hz forever.
	stats.recompute(end + 300'000'000);
	EXPECT_EQ(stats.snapshot().vrr.stability, VrrStability::BelowRange) << "0.3 s is still the usual lag at 30 fps";
	stats.recompute(end + 2'500'000'000ull);
	EXPECT_EQ(stats.snapshot().vrr.stability, VrrStability::NoFrames);
	EXPECT_EQ(stats.snapshot().vrr.hz, 48.0);
	EXPECT_NE(snapshotSummary(stats.snapshot(), true).find("vrr=no_new_frames"), std::string::npos);
}

TEST(Stats, VrrReadoutFromTheDisplayedFrames)
{
	// Steady presents every 6 ms. Shown evenly, or with every tenth frame 2.2 ms late (the screen waits 8.2 ms, then
	// catches up after 3.8 ms), as Lies of P under vkd3d-proton showed with VRR on; or late only in the first seconds.
	using pml::metrics::VrrStability;
	auto run = [](uint64_t unevenUntil) {
		OverlayStats stats(makeInfo(), 1, kT0);
		const uint64_t period = 6'000'000;
		for (uint64_t n = 1; n <= 1200; n++)
			stats.push(frame(n, period, (n <= unevenUntil && n % 10 == 0) ? 6'200'000 : 4'000'000));
		pml::metrics::VrrContext ctx;
		ctx.refreshHz = 240;
		ctx.driver = pml::metrics::DriverVrr::On;
		stats.setVrrContext(ctx);
		stats.update(kT0 + 1200 * period + 20'000'000);
		return stats.snapshot();
	};
	const Snapshot even = run(0);
	EXPECT_EQ(even.vrr.state, pml::metrics::VrrState::Active);
	EXPECT_EQ(even.vrr.stability, VrrStability::Stable);
	EXPECT_NEAR(even.vrr.hz, 166.7, 0.5);
	EXPECT_LT(even.vrr.swingHz, 1.0);
	EXPECT_NE(snapshotSummary(even, true).find("vrr=stable"), std::string::npos) << snapshotSummary(even, true);

	const Snapshot bad = run(1200);
	EXPECT_EQ(bad.vrr.stability, VrrStability::Unstable);
	EXPECT_EQ(bad.vrr.cause, pml::metrics::VrrCause::Display);
	EXPECT_NEAR(bad.vrr.swingHz, (240.0 - 122.0) / 2, 1.5)
	    << "the panel runs at 122 Hz for one frame and at its 240 Hz maximum for the next";

	// Uneven for the first 4.8 s, even for the last 2.4 s: the live readout has recovered.
	EXPECT_EQ(run(800).vrr.stability, VrrStability::Stable);
}

TEST(Stats, IdleWhenNothingArrives)
{
	OverlayStats stats(makeInfo(), 1, kT0);
	for (uint64_t n = 1; n <= 100; n++)
		stats.push(frame(n, 5'000'000, 7'000'000));
	const uint64_t last = kT0 + 100 * 5'000'000;
	stats.update(last + 3'000'000'000ull);
	const Snapshot &s = stats.snapshot();
	ASSERT_TRUE(s.valid);
	EXPECT_TRUE(s.idle);
	EXPECT_EQ(s.presentFps, 0.0);
}

TEST(Stats, HiddenOverlayCollectsNothing)
{
	OverlayStats stats(makeInfo(), 1, kT0);
	stats.setCollecting(false);
	for (uint64_t n = 1; n <= 50; n++)
		stats.push(frame(n, 5'000'000, 7'000'000));
	stats.update(kT0 + 300'000'000);
	EXPECT_FALSE(stats.snapshot().valid);
	EXPECT_EQ(stats.snapshot().rowsTotal, 0u);
	stats.setCollecting(true);
	stats.reset();
	for (uint64_t n = 51; n <= 150; n++)
		stats.push(frame(n, 5'000'000, 7'000'000));
	stats.update(kT0 + 151 * 5'000'000ull);
	EXPECT_TRUE(stats.snapshot().valid);
}

TEST(Stats, QueueIsBoundedWhenNobodyDrains)
{
	OverlayStats stats(makeInfo(), 1, kT0);
	for (uint64_t n = 1; n <= 20000; n++)
		stats.push(frame(n, 1'000'000, 3'000'000));
	stats.update(kT0 + 20001 * 1'000'000ull);
	EXPECT_TRUE(stats.snapshot().valid);
	EXPECT_LE(stats.snapshot().rowsTotal, 4096u);
}

TEST(Dump, PqEncodesSdrWhiteAtCodeZeroPointFiveEight)
{
	EXPECT_NEAR(pqEncodeNits(203.0f), 0.5807f, 0.001f);
	EXPECT_NEAR(pqEncodeNits(203.0f) * 1023.0f, 594.0f, 1.5f);
	EXPECT_NEAR(pqDecodeToNits(pqEncodeNits(203.0f)), 203.0f, 0.5f);
	EXPECT_NEAR(pqDecodeToNits(pqEncodeNits(1000.0f)), 1000.0f, 3.0f);
	EXPECT_NEAR(srgbEncode(0.5f), 0.7354f, 0.001f);
}

TEST(Dump, DecodesAllSupportedFormatsToWhite)
{
	auto decode = [](uint32_t format, uint32_t cs, std::vector<uint8_t> px) {
		DumpImage img;
		img.vkFormat = format;
		img.vkColorSpace = cs;
		img.width = 1;
		img.height = 1;
		img.bytes = std::move(px);
		std::vector<uint8_t> rgb;
		EXPECT_TRUE(dumpToRgb8(img, &rgb));
		return rgb;
	};
	// 8-bit BGRA (blue, green, red, alpha in memory)
	auto a = decode(VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, {10, 20, 30, 255});
	EXPECT_EQ(a, (std::vector<uint8_t>{30, 20, 10}));
	// HDR10: PQ code of 203 nits in all three channels = white
	const uint32_t code = uint32_t(std::lround(pqEncodeNits(203.0f) * 1023.0f));
	const uint32_t v = code | (code << 10) | (code << 20) | (3u << 30);
	std::vector<uint8_t> px(4);
	std::memcpy(px.data(), &v, 4);
	auto b = decode(VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT, px);
	EXPECT_NEAR(b[0], 255, 2);
	EXPECT_NEAR(b[1], 255, 2);
	EXPECT_NEAR(b[2], 255, 2);
	// scRGB: 2.5375 (203 / 80) in half precision is 0x4113 (2.53515625), ~ white
	std::vector<uint8_t> h(8, 0);
	const uint16_t half = 0x4113;
	for (int c = 0; c < 3; c++)
		std::memcpy(h.data() + 2 * c, &half, 2);
	auto c = decode(VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT, h);
	EXPECT_NEAR(c[0], 255, 2);
}

TEST(Dump, WritesPngAndRawFile)
{
	DumpImage img;
	img.vkFormat = VK_FORMAT_B8G8R8A8_SRGB;
	img.vkColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
	img.width = 4;
	img.height = 2;
	img.frameIndex = 9;
	img.bytes.assign(4 * 2 * 4, 0x80);
	const std::string path = std::string(::testing::TempDir()) + "pml_dump_test.png";
	EXPECT_EQ(writeDump(img, path), "");
	FILE *f = std::fopen(path.c_str(), "rb");
	ASSERT_NE(f, nullptr);
	unsigned char sig[4];
	ASSERT_EQ(std::fread(sig, 1, 4, f), 4u);
	std::fclose(f);
	EXPECT_EQ(sig[1], 'P');
	f = std::fopen((path + ".raw").c_str(), "rb");
	ASSERT_NE(f, nullptr);
	char head[64];
	ASSERT_EQ(std::fread(head, 1, 64, f), 64u);
	std::fclose(f);
	EXPECT_EQ(std::string(head, 8), "PMLDUMP1");
	uint32_t fields[7];
	std::memcpy(fields, head + 8, sizeof(fields));
	EXPECT_EQ(fields[0], uint32_t(VK_FORMAT_B8G8R8A8_SRGB));
	EXPECT_EQ(fields[2], 4u);
	EXPECT_EQ(fields[4], 16u);
	EXPECT_EQ(fields[6], 9u);
	std::remove(path.c_str());
	std::remove((path + ".raw").c_str());
}

// The layout code run without a renderer: checks that every panel combination produces geometry,
// and that "no display info" does not print numbers.
class UiTest : public ::testing::Test
{
protected:
	void SetUp() override
	{
		ctx_ = ImGui::CreateContext();
		ImGuiIO &io = ImGui::GetIO();
		io.IniFilename = nullptr;
		io.DisplaySize = ImVec2(1280, 720);
		io.DeltaTime = 1.0f / 60.0f;
		io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_RendererHasVtxOffset;
		font_ = io.Fonts->AddFontFromFileTTF(PML_OVERLAY_FONT);   // the one the layer embeds
	}
	void TearDown() override { ImGui::DestroyContext(ctx_); }

	// Returns the number of vertices drawn.
	int drawFrame(const UiParams &p, bool bake = true)
	{
		int vtx = 0;
		for (int i = 0; i < 3; i++)
		{
			ImGui::NewFrame();
			ImGui::PushFont(font_, kBaseFontPx * p.scale);
			if (bake)
				bakeOverlayGlyphs(font_, p.scale);
			drawOverlayUi(p);
			ImGui::PopFont();
			ImGui::Render();
			vtx = ImGui::GetDrawData()->TotalVtxCount;
			for (ImTextureData *tex : ImGui::GetPlatformIO().Textures)
				if (tex->Status == ImTextureStatus_WantCreate || tex->Status == ImTextureStatus_WantUpdates)
				{
					uploads++;
					tex->SetStatus(ImTextureStatus_OK);   // no renderer to upload to
				}
		}
		return vtx;
	}
	// The rectangle everything of the last frame was drawn in.
	static ImVec4 bounds()
	{
		ImVec4 b(1e9f, 1e9f, -1e9f, -1e9f);
		for (const ImDrawList *l : ImGui::GetDrawData()->CmdLists)
			for (const ImDrawVert &v : l->VtxBuffer)
			{
				b.x = std::min(b.x, v.pos.x);
				b.y = std::min(b.y, v.pos.y);
				b.z = std::max(b.z, v.pos.x);
				b.w = std::max(b.w, v.pos.y);
			}
		return b;
	}
	int uploads = 0;   // atlas creations and updates a renderer would have had to do
	ImGuiContext *ctx_ = nullptr;
	ImFont *font_ = nullptr;
};

// Everything the overlay can show at once, with values as wide as they get.
struct WidestOverlay
{
	Snapshot s;
	HwReading hw;
	UiParams p;

	WidestOverlay()
	{
		s.valid = s.hasDisplayInfo = true;
		s.presentFps = 18888.8;
		s.displayFps = 1888.0;
		s.low1Fps = s.low01Fps = 8888.8;
		s.avgMs = s.p99Ms = 888.8;
		s.gqi = 888.88;
		s.cpuBusyMs = s.cpuWaitMs = s.gpuBusyMs = s.gpuWaitMs = s.gpuLatencyMs = 88.88;
		s.displayLatencyMs = s.untilDisplayedMs = s.readyToScreenMs = 88.88;
		s.droppedPct = 88.8;
		s.droppedCount = s.displayKnownCount = 88888;
		s.vrr.state = pml::metrics::VrrState::Active;
		s.vrr.stability = pml::metrics::VrrStability::NoFrames;
		s.vrr.cause = pml::metrics::VrrCause::Floor;
		s.vrr.hz = 888;
		s.vrr.swingHz = 888;
		s.graphCount = kGraphPoints;
		s.graphMaxMs = 200;
		for (int i = 0; i < kGraphPoints; i++)
			s.graphPresent[i] = s.graphDisplay[i] = float(i % 200);
		hw.gpuUsagePct = hw.cpuUsagePct = hw.cpuBusiestPct = 100;
		hw.gpuClockMhz = hw.cpuClockMhz = 8888;
		hw.gpuTempC = hw.cpuTempC = 100;
		hw.gpuPowerW = 888;
		hw.vramUsedBytes = hw.vramTotalBytes = 88.8 * 1024 * 1024 * 1024;
		hw.ramUsedBytes = hw.ramTotalBytes = 888.0 * 1024 * 1024 * 1024;
		hw.vramClockMhz = 28888;
		hw.ramSpeedMts = 8888;
		p.snapshot = &s;
		p.hw = &hw;
		p.panels = pml::kAllPanels;
		p.displayWidth = 3840;
		p.displayHeight = 2160;
		p.runtimeLine = "VKD3D-Proton  FIFO_LATEST_READY  3840x2160";
		p.formatLine = "R16G16B16A16_SFLOAT  HDR10 PQ";
		p.timingLine = "timing: pixel-visible + queue-end";
		p.capShown = true;
		p.capValue = "138.88 fps";
		p.capDetail = "wait 88.88 ms (predictive, frame thread), auto, fg: cap not applied";
	}
};

TEST_F(UiTest, DrawsForEveryPanelMaskAndPosition)
{
	OverlayStats stats(makeInfo(), 1, kT0);
	for (uint64_t n = 1; n <= 300; n++)
		stats.push(frame(n, 4'166'667, 7'000'000));
	stats.update(kT0 + 301 * 4'166'667ull);
	for (uint32_t pos = 0; pos < 4; pos++)
		for (uint32_t mask : {kDefaultPanels, uint32_t(pml::kPanelFps), uint32_t(pml::kPanelFrameTimeGraph),
		                      uint32_t(pml::kPanelCpu | pml::kPanelGpu), uint32_t(pml::kPanelSwapchain | pml::kPanelDropped),
		                      uint32_t(pml::kPanelGpuHw), uint32_t(pml::kPanelCpuHw), uint32_t(pml::kPanelRam), pml::kAllPanels})
		{
			UiParams p;
			p.snapshot = &stats.snapshot();
			p.panels = mask;
			p.position = pml::OverlayPosition(pos);
			p.scale = 1.0f;
			p.displayWidth = 1280;
			p.displayHeight = 720;
			p.runtimeLine = "DXVK  FIFO  1280x720";
			p.formatLine = "B8G8R8A8_SRGB  sRGB";
			p.timingLine = "timing: pixel-out + queue-end";
			EXPECT_GT(drawFrame(p), 0) << "mask " << mask << " pos " << pos;
		}
}

TEST_F(UiTest, EmptySnapshotStillDraws)
{
	Snapshot empty;
	UiParams p;
	p.snapshot = &empty;
	p.panels = kDefaultPanels;
	p.displayWidth = 1280;
	p.displayHeight = 720;
	p.displayTiming = false;
	EXPECT_GT(drawFrame(p), 0);
}

TEST_F(UiTest, NothingLeavesThePanel)
{
	WidestOverlay w;
	ImGui::GetIO().DisplaySize = ImVec2(w.p.displayWidth, w.p.displayHeight);
	for (float scale : {0.5f, 0.75f, 1.0f, 1.5f, 3.0f})
		for (bool timing : {true, false})
		{
			w.p.scale = scale;
			w.p.displayTiming = timing;
			ASSERT_GT(drawFrame(w.p), 1000);
			const ImVec4 all = bounds();   // the background is the largest thing drawn
			EXPECT_NEAR(all.z - all.x, 392.0f * scale, 2.0f) << "width at scale " << scale << ", timing " << timing;
			// The contents end where the padding begins.
			const ImDrawList *l = ImGui::GetDrawData()->CmdLists[0];
			float right = 0, bottom = 0;
			for (int i = 0; i < l->VtxBuffer.Size; i++)
				if (l->VtxBuffer[i].col != l->VtxBuffer[0].col && l->VtxBuffer[i].col >> IM_COL32_A_SHIFT)   // (fringe: alpha 0)
				{
					right = std::max(right, l->VtxBuffer[i].pos.x);
					bottom = std::max(bottom, l->VtxBuffer[i].pos.y);
				}
			EXPECT_LE(right, all.z - 12.0f * scale + 2.0f) << "scale " << scale << ", timing " << timing;
			EXPECT_LE(bottom, all.w - 10.0f * scale + 2.0f) << "scale " << scale << ", timing " << timing;
		}
}

// A glyph baked in the middle of a run makes the backend upload the atlas between two frames of the game.
TEST_F(UiTest, WarmUpCoversEveryGlyph)
{
	WidestOverlay w;
	for (float scale : {0.75f, 1.0f, 1.35f})
	{
		Snapshot empty;
		UiParams up;
		up.snapshot = &empty;
		up.panels = pml::kAllPanels;
		up.scale = w.p.scale = scale;
		up.displayWidth = up.displayHeight = 2000;
		drawFrame(up);
		const int before = uploads;
		drawFrame(w.p, false);
		w.p.displayTiming = false;
		w.s.idle = true;
		w.s.displayFps = w.s.presentFps = 59.9;
		w.s.vrr.state = pml::metrics::VrrState::Off;
		w.s.vrr.refreshHz = 239.99;
		drawFrame(w.p, false);
		w.p.displayTiming = true;
		drawFrame(w.p, false);
		EXPECT_EQ(uploads, before) << "scale " << scale;
		w = WidestOverlay();
	}
}

TEST(Ui, AutoScaleFollowsTheShorterEdge)
{
	EXPECT_FLOAT_EQ(autoOverlayScale(2560, 1440), 1.0f);
	EXPECT_FLOAT_EQ(autoOverlayScale(1440, 2560), 1.0f) << "portrait monitor: same panel as landscape";
	EXPECT_FLOAT_EQ(autoOverlayScale(3840, 2160), 1.5f);
	EXPECT_FLOAT_EQ(autoOverlayScale(800, 450), 0.75f) << "clamped";
	EXPECT_FLOAT_EQ(autoOverlayScale(9000, 9000), 3.0f);
}

TEST(Ui, ApplicationTextIsReducedToPrintableAscii)
{
	EXPECT_EQ(asciiOnly("DXVK  FIFO"), "DXVK  FIFO");
	EXPECT_EQ(asciiOnly("Motor\xc3\xa9"), "Motor??");
	EXPECT_EQ(asciiOnly("a\tb\n"), "a?b?");
	EXPECT_EQ(asciiOnly(""), "");
	for (const char *c = glyphWarmupText(); *c; c++)
		EXPECT_EQ(asciiOnly(std::string(1, *c)), std::string(1, *c)) << "every warmed-up glyph survives";
}

// ---- hardware readings -----------------------------------------------------------------------------

// A made-up /proc, /sys and /run.
class HwTest : public ::testing::Test
{
protected:
	void SetUp() override
	{
		std::string t = std::string(::testing::TempDir()) + "pml_hw_XXXXXX";
		ASSERT_NE(::mkdtemp(t.data()), nullptr);
		root = t;
	}
	void TearDown() override { std::filesystem::remove_all(root); }
	void write(const std::string &path, const std::string &text)
	{
		const std::filesystem::path p = root + path;
		std::filesystem::create_directories(p.parent_path());
		std::ofstream(p) << text;
	}
	std::string root;
};

TEST_F(HwTest, CpuUsageIsTheTimeBetweenTwoReadings)
{
	//                     user nice system idle iowait irq softirq steal guest guest_nice
	write("/proc/stat", "cpu  1000 0 1000 8000 1000 0 0 0 500 0\ncpu0 500 0 500 4000 500 0 0 0 0 0\n"
	                    "cpu2 500 0 500 4000 500 0 0 0 0 0\nintr 12345 1 2 3\nctxt 99\n");
	write("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", "3600000\n");
	write("/sys/devices/system/cpu/cpu2/cpufreq/scaling_cur_freq", "5225000\n");
	CpuReader cpu(root);
	HwReading a;
	cpu.read(&a);
	EXPECT_TRUE(isNA(a.cpuUsagePct)) << "one reading says nothing about usage";
	EXPECT_TRUE(isNA(a.cpuBusiestPct));
	EXPECT_DOUBLE_EQ(a.cpuClockMhz, 5225) << "the fastest core";
	EXPECT_TRUE(isNA(a.cpuTempC)) << "no sensor";

	// 200 ticks per core: cpu0 fully busy, cpu2 a tenth; waiting for a disk is idle time.
	write("/proc/stat", "cpu  1200 0 1020 8080 1100 0 0 0 900 0\ncpu0 700 0 500 4000 500 0 0 0 0 0\n"
	                    "cpu2 500 0 520 4080 600 0 0 0 0 0\nintr 12345 1 2 3\n");
	HwReading b;
	cpu.read(&b);
	EXPECT_DOUBLE_EQ(b.cpuUsagePct, 55);
	EXPECT_DOUBLE_EQ(b.cpuBusiestPct, 100);

	// A core that went offline is left out, one that came back starts over.
	write("/proc/stat", "cpu  1300 0 1020 8080 1100 0 0 0 0 0\ncpu1 700 0 500 4000 500 0 0 0 0 0\n");
	HwReading c;
	cpu.read(&c);
	EXPECT_DOUBLE_EQ(c.cpuUsagePct, 100);
	EXPECT_TRUE(isNA(c.cpuBusiestPct));
}

TEST_F(HwTest, CpuTemperatureIsThePackages)
{
	write("/proc/stat", "cpu  1 0 0 1 0 0 0 0\n");
	write("/sys/class/hwmon/hwmon0/name", "nvme\n");
	write("/sys/class/hwmon/hwmon0/temp1_input", "41000\n");
	write("/sys/class/hwmon/hwmon3/name", "k10temp\n");
	write("/sys/class/hwmon/hwmon3/temp1_label", "Tctl\n");
	write("/sys/class/hwmon/hwmon3/temp1_input", "90000\n");
	write("/sys/class/hwmon/hwmon3/temp2_label", "Tdie\n");
	write("/sys/class/hwmon/hwmon3/temp2_input", "63250\n");
	HwReading r;
	CpuReader(root).read(&r);
	EXPECT_DOUBLE_EQ(r.cpuTempC, 63.25) << "Tctl has a fan offset where Tdie exists";
	std::filesystem::remove(root + "/sys/class/hwmon/hwmon3/temp2_label");
	CpuReader(root).read(&r);
	EXPECT_DOUBLE_EQ(r.cpuTempC, 90);
}

TEST_F(HwTest, RamIsWhatProgramsCannotGet)
{
	write("/proc/meminfo", "MemTotal:       32447500 kB\nMemFree:          265640 kB\nMemAvailable:   17474892 kB\n");
	write("/run/udev/data/+dmi:id", "I:1\nE:MEMORY_DEVICE_0_TYPE=Unknown\nE:MEMORY_DEVICE_1_SPEED_MTS=8000\n"
	                                "E:MEMORY_DEVICE_1_CONFIGURED_SPEED_MTS=6000\nE:MEMORY_DEVICE_3_CONFIGURED_SPEED_MTS=6000\n");
	HwReading r;
	RamReader(root).read(&r);
	EXPECT_DOUBLE_EQ(r.ramTotalBytes, 32447500.0 * 1024);
	EXPECT_DOUBLE_EQ(r.ramUsedBytes, (32447500.0 - 17474892.0) * 1024);
	EXPECT_DOUBLE_EQ(r.ramSpeedMts, 6000) << "what they run at, not what they could";
	std::filesystem::remove(root + "/run/udev/data/+dmi:id");
	HwReading q;
	RamReader(root).read(&q);
	EXPECT_TRUE(isNA(q.ramSpeedMts));
}

TEST_F(HwTest, AmdGpuFromSysfs)
{
	const std::string dev = "/sys/bus/pci/devices/0000:0b:00.0";
	write(dev + "/vendor", "0x1002\n");
	write(dev + "/device", "0x744c\n");
	write(dev + "/gpu_busy_percent", "97\n");
	write(dev + "/mem_info_vram_used", "8589934592\n");
	write(dev + "/mem_info_vram_total", "25753026560\n");
	write(dev + "/hwmon/hwmon5/name", "amdgpu\n");
	write(dev + "/hwmon/hwmon5/freq1_label", "sclk\n");
	write(dev + "/hwmon/hwmon5/freq1_input", "2482000000\n");
	write(dev + "/hwmon/hwmon5/freq2_label", "mclk\n");
	write(dev + "/hwmon/hwmon5/freq2_input", "1249000000\n");
	write(dev + "/hwmon/hwmon5/temp1_input", "58000\n");
	write(dev + "/hwmon/hwmon5/power1_average", "301000000\n");
	GpuId id;
	id.vendorId = kVendorAmd;
	id.deviceId = 0x744c;
	id.hasAddress = true;
	id.bus = 0x0b;
	EXPECT_EQ(id.address(), "0000:0b:00.0");
	auto check = [&](const GpuId &g) {
		auto gpu = GpuReader::create(g, root);
		ASSERT_TRUE(gpu);
		HwReading r;
		gpu->read(&r);
		EXPECT_DOUBLE_EQ(r.gpuUsagePct, 97);
		EXPECT_NEAR(r.gpuClockMhz, 2482, 1e-6);
		EXPECT_NEAR(r.vramClockMhz, 1249, 1e-6);
		EXPECT_NEAR(r.gpuTempC, 58, 1e-9);
		EXPECT_NEAR(r.gpuPowerW, 301, 1e-6);
		EXPECT_DOUBLE_EQ(r.vramUsedBytes, 8589934592.0);
		EXPECT_DOUBLE_EQ(r.vramTotalBytes, 25753026560.0);
	};
	check(id);
	id.hasAddress = false;   // a driver without VK_EXT_pci_bus_info: found by its ids
	check(id);

	// Newer GPUs report only the current draw. A second card of the same model: which one is not known.
	std::filesystem::remove(root + dev + "/hwmon/hwmon5/power1_average");
	write(dev + "/hwmon/hwmon5/power1_input", "250000000\n");
	HwReading r;
	GpuReader::create(id, root)->read(&r);
	EXPECT_NEAR(r.gpuPowerW, 250, 1e-6);
	write("/sys/bus/pci/devices/0000:0c:00.0/vendor", "0x1002\n");
	write("/sys/bus/pci/devices/0000:0c:00.0/device", "0x744c\n");
	EXPECT_FALSE(GpuReader::create(id, root));
}

TEST_F(HwTest, NothingThereIsNa)
{
	HwReading r;
	CpuReader(root).read(&r);
	RamReader(root).read(&r);
	EXPECT_EQ(hwSummary(r).find_first_of("0123456789"), std::string::npos) << hwSummary(r);
	GpuId intel;
	intel.vendorId = 0x8086;
	EXPECT_FALSE(GpuReader::create(intel, root));
	GpuId amd;
	amd.vendorId = kVendorAmd;
	amd.hasAddress = true;
	EXPECT_FALSE(GpuReader::create(amd, root)) << "no such device directory";
}

// This machine's own numbers through the thread: they arrive, stop with the panel, and come back in a fork()ed child.
TEST(HwMonitorThread, ReadsWhileAskedAndSurvivesFork)
{
	constexpr uint32_t kWanted = pml::kPanelCpuHw | pml::kPanelRam;
	auto arrives = [&] {
		for (int i = 0; i < 100; i++)
		{
			const HwReading r = HwMonitor::get().poll(kWanted, GpuId(), pml::monotonicNs());
			if (!isNA(r.cpuUsagePct) && !isNA(r.ramUsedBytes))
				return r.cpuUsagePct >= 0 && r.cpuUsagePct <= 100 && r.cpuBusiestPct >= r.cpuUsagePct - 1.0 &&
				       r.ramUsedBytes < r.ramTotalBytes;
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
		}
		return false;
	};
	ASSERT_TRUE(arrives());
	const pid_t child = ::fork();
	ASSERT_GE(child, 0);
	if (child == 0)
	{
		HwMonitor::childAfterFork();
		::_exit(arrives() ? 0 : 1);
	}
	int status = -1;
	ASSERT_EQ(::waitpid(child, &status, 0), child);
	EXPECT_EQ(status, 0) << "the child has no thread until it starts its own";
	std::this_thread::sleep_for(std::chrono::milliseconds(2700));
	EXPECT_TRUE(isNA(HwMonitor::get().poll(kWanted, GpuId(), pml::monotonicNs()).ramUsedBytes))
	    << "a panel that comes back starts empty, not with old numbers";
	EXPECT_TRUE(arrives());
}
