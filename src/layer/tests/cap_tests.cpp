// SPDX-License-Identifier: MIT
// CapRuntime (frame_cap.hpp): settings from the environment and the segment, the auto cap from the outputs.
#include "frame_cap.hpp"

#include <pml/clock.hpp>
#include <pml/shm.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <cstdlib>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace pml::layer;

namespace {

pml::DrmOutput output(const char *name, int enabled, double hz, uint32_t w, uint32_t h)
{
	pml::DrmOutput o;
	o.name = name;
	o.capable = true;
	o.enabled = enabled;
	o.refreshHz = hz;
	o.edidMinHz = 48;
	o.edidMaxHz = 500;
	o.width = w;
	o.height = h;
	return o;
}

struct EnvGuard
{
	explicit EnvGuard(std::initializer_list<std::pair<const char *, const char *>> vars)
	{
		for (const char *n : {"PRESENTMON_FPS_CAP", "PRESENTMON_CAP_PLACEMENT", "PRESENTMON_CAP_REFLEX", "PRESENTMON_CAP_FG",
		                      "PRESENTMON_CAP_FG_LAYOUT", "PRESENTMON_CAP_COMPOSITOR_GAP_US"})
			unsetenv(n);
		for (auto &[n, v] : vars)
			setenv(n, v, 1);
	}
	~EnvGuard()
	{
		for (const char *n : {"PRESENTMON_FPS_CAP", "PRESENTMON_CAP_PLACEMENT", "PRESENTMON_CAP_REFLEX", "PRESENTMON_CAP_FG",
		                      "PRESENTMON_CAP_FG_LAYOUT", "PRESENTMON_CAP_COMPOSITOR_GAP_US"})
			unsetenv(n);
	}
};

} // namespace

TEST(CapRuntime, ParseCapValue)
{
	uint32_t mode = 9, milli = 9;
	EXPECT_TRUE(CapRuntime::parseCapValue("141", &mode, &milli));
	EXPECT_EQ(mode, uint32_t(pml::CapMode::Fixed));
	EXPECT_EQ(milli, 141000u);
	EXPECT_TRUE(CapRuntime::parseCapValue("59.94", &mode, &milli));
	EXPECT_EQ(milli, 59940u);
	EXPECT_TRUE(CapRuntime::parseCapValue("auto", &mode, &milli));
	EXPECT_EQ(mode, uint32_t(pml::CapMode::Auto));
	EXPECT_TRUE(CapRuntime::parseCapValue("off", &mode, &milli));
	EXPECT_EQ(mode, uint32_t(pml::CapMode::Off));
	for (const char *bad : {"", "fast", "0.5", "141fps", "1e9", "-5"})
		EXPECT_FALSE(CapRuntime::parseCapValue(bad, &mode, &milli)) << bad;
}

TEST(CapRuntime, ParseFgMultiplier)
{
	uint32_t m = 9;
	EXPECT_TRUE(CapRuntime::parseFgMultiplier("auto", &m));
	EXPECT_EQ(m, 0u);
	EXPECT_TRUE(CapRuntime::parseFgMultiplier("off", &m));
	EXPECT_EQ(m, 1u);
	EXPECT_TRUE(CapRuntime::parseFgMultiplier("Auto", &m));   // any case, as the placement and the CLI
	EXPECT_EQ(m, 0u);
	EXPECT_TRUE(CapRuntime::parseFgMultiplier("OFF", &m));
	EXPECT_EQ(m, 1u);
	EXPECT_TRUE(CapRuntime::parseFgMultiplier("1", &m));
	EXPECT_EQ(m, 1u);
	EXPECT_TRUE(CapRuntime::parseFgMultiplier("2x", &m));
	EXPECT_EQ(m, 2u);
	EXPECT_TRUE(CapRuntime::parseFgMultiplier("6", &m));
	EXPECT_EQ(m, pml::kCapMaxFgMultiplier);
	m = 9;
	for (const char *bad : {"", "0", "7", "x", "2.5", "22", "2xx", "-2", " 2"})
	{
		EXPECT_FALSE(CapRuntime::parseFgMultiplier(bad, &m)) << bad;
		EXPECT_EQ(m, 9u) << bad << ": a rejected value leaves the output alone";
	}
}

TEST(CapRuntime, FgLayoutFromEnvironment)
{
	uint32_t layout = 99;
	EXPECT_TRUE(CapRuntime::parseFgLayout("auto", &layout));
	EXPECT_EQ(layout, uint32_t(pml::CapFgLayout::Auto));
	EXPECT_TRUE(CapRuntime::parseFgLayout("above", &layout));
	EXPECT_EQ(layout, uint32_t(pml::CapFgLayout::Above));
	EXPECT_TRUE(CapRuntime::parseFgLayout("below-sync", &layout));
	EXPECT_EQ(layout, uint32_t(pml::CapFgLayout::BelowSync));
	EXPECT_TRUE(CapRuntime::parseFgLayout("below-async", &layout));
	EXPECT_EQ(layout, uint32_t(pml::CapFgLayout::BelowAsync));
	EXPECT_TRUE(CapRuntime::parseFgLayout("Above", &layout));   // any case, as the placement and the CLI
	EXPECT_EQ(layout, uint32_t(pml::CapFgLayout::Above));
	for (const char *bad : {"", "below", "above ", "async", "1"})
		EXPECT_FALSE(CapRuntime::parseFgLayout(bad, &layout)) << bad;
	EXPECT_FALSE(CapRuntime::parseFgLayout(nullptr, &layout));
	{
		EnvGuard env({{"PRESENTMON_FPS_CAP", "120"}, {"PRESENTMON_CAP_FG", "2"}, {"PRESENTMON_CAP_FG_LAYOUT", "above"}});
		EXPECT_EQ(CapRuntime::controlFromEnvironment().fgLayout, uint32_t(pml::CapFgLayout::Above));
		CapRuntime rt([] { return std::vector<pml::DrmOutput>(); }, false);
		const CapDecision d = rt.decide(nullptr, 0, 0);
		EXPECT_EQ(d.fgLayout, uint32_t(pml::CapFgLayout::Above));
		EXPECT_EQ(d.fgMultiplier, 2u) << "the layout bits leave the multiplier alone";
		EXPECT_TRUE(d.allowReflex);
		EXPECT_DOUBLE_EQ(d.fps, 120.0);
	}
	{
		EnvGuard env({{"PRESENTMON_FPS_CAP", "120"}, {"PRESENTMON_CAP_FG", "6"}, {"PRESENTMON_CAP_FG_LAYOUT", "below-async"},
		              {"PRESENTMON_CAP_REFLEX", "0"}});
		CapRuntime rt([] { return std::vector<pml::DrmOutput>(); }, false);
		const CapDecision d = rt.decide(nullptr, 0, 0);
		EXPECT_EQ(d.fgLayout, uint32_t(pml::CapFgLayout::BelowAsync));
		EXPECT_EQ(d.fgMultiplier, 6u);
		EXPECT_FALSE(d.allowReflex);
	}
	{
		EnvGuard env({{"PRESENTMON_FPS_CAP", "120"}, {"PRESENTMON_CAP_FG_LAYOUT", "sideways"}});
		EXPECT_EQ(CapRuntime::controlFromEnvironment().fgLayout, 0u) << "not a layout: automatic";
	}
}

TEST(CapRuntime, FgMultiplierFromEnvironment)
{
	{
		EnvGuard env({{"PRESENTMON_FPS_CAP", "120"}, {"PRESENTMON_CAP_FG", "3"}, {"PRESENTMON_CAP_REFLEX", "0"}});
		EXPECT_EQ(CapRuntime::controlFromEnvironment().fgMultiplier, 3u);
		CapRuntime rt(nullptr, false);
		const CapDecision d = rt.decide(nullptr, 0, 0);
		EXPECT_EQ(d.fps, 120.0) << "the cap stays the presented rate: the multiplier is applied where frames are paced";
		EXPECT_EQ(d.fgMultiplier, 3u);
		EXPECT_FALSE(d.allowReflex) << "the multiplier does not disturb the flags";
		EXPECT_EQ(d.placement, uint32_t(pml::CapPlacement::Late));
	}
	{
		EnvGuard env({{"PRESENTMON_FPS_CAP", "120"}, {"PRESENTMON_CAP_FG", "9"}});
		EXPECT_EQ(CapRuntime::controlFromEnvironment().fgMultiplier, 0u) << "not a multiplier: automatic";
		CapRuntime rt(nullptr, false);
		EXPECT_EQ(rt.decide(nullptr, 0, 0).fgMultiplier, 0u);
	}
	{
		EnvGuard env({{"PRESENTMON_FPS_CAP", "120"}});
		CapRuntime rt(nullptr, false);
		const CapDecision d = rt.decide(nullptr, 0, 0);
		EXPECT_EQ(d.fgMultiplier, 0u) << "unset: automatic";
		EXPECT_TRUE(d.allowReflex);
	}
}

TEST(CapRuntime, Environment)
{
	{
		EnvGuard env({{"PRESENTMON_FPS_CAP", "144"}, {"PRESENTMON_CAP_PLACEMENT", "early"}, {"PRESENTMON_CAP_REFLEX", "0"}});
		const pml::CapControl c = CapRuntime::controlFromEnvironment();
		EXPECT_EQ(c.mode, uint32_t(pml::CapMode::Fixed));
		EXPECT_EQ(c.fpsMilli, 144000u);
		EXPECT_EQ(c.placement, uint32_t(pml::CapPlacement::Early));
		EXPECT_TRUE(c.flags & pml::kCapNoReflex);
		CapRuntime rt(nullptr, false);
		const CapDecision d = rt.decide(nullptr, 0, 0);
		EXPECT_EQ(d.fps, 144.0) << "no segment: the environment applies";
		EXPECT_FALSE(d.allowReflex);
		EXPECT_TRUE(rt.everActive());
	}
	{
		EnvGuard env({{"PRESENTMON_FPS_CAP", "nonsense"}});
		EXPECT_EQ(CapRuntime::controlFromEnvironment().mode, uint32_t(pml::CapMode::Off));
		CapRuntime rt(nullptr, false);
		EXPECT_EQ(rt.decide(nullptr, 0, 0).fps, 0.0);
		EXPECT_FALSE(rt.everActive()) << "never capped: presents skip the cap code";
	}
}

TEST(CapRuntime, AutoFollowsTheVrrOutput)
{
	EnvGuard env({{"PRESENTMON_FPS_CAP", "auto"}});
	std::vector<pml::DrmOutput> outputs = {output("DP-1", 0, 120.0, 1440, 2560), output("DP-2", 1, 239.991, 2560, 1440)};
	CapRuntime rt([&] { return outputs; }, false);
	CapDecision d = rt.decide(nullptr, 2560, 1440);
	EXPECT_EQ(d.fps, 0.0) << "outputs not read yet";
	EXPECT_EQ(d.autoInfo.vrr, 0);
	rt.pollOutputs();
	d = rt.decide(nullptr, 2560, 1440);
	EXPECT_EQ(d.autoInfo.vrr, 1);
	EXPECT_NEAR(d.autoInfo.refreshHz, 239.991, 1e-9);
	EXPECT_EQ(d.fps, 223.0);
	// KWin turned VRR off (the game lost focus): no cap, and it says why.
	outputs[1].enabled = 0;
	rt.pollOutputs();
	d = rt.decide(nullptr, 2560, 1440);
	EXPECT_EQ(d.fps, 0.0);
	EXPECT_EQ(d.autoInfo.vrr, 2);
	// No readable output (no libdrm in the game's container): unknown.
	outputs.clear();
	rt.pollOutputs();
	EXPECT_EQ(rt.decide(nullptr, 2560, 1440).autoInfo.vrr, 0);
}

TEST(CapRuntime, VrrInfoForTheOverlay)
{
	// The overlay's VRR readout asks without any cap selected: the same pick as Auto, plus the EDID floor.
	std::vector<pml::DrmOutput> outputs = {output("DP-1", 0, 120.0, 1440, 2560), output("DP-2", 1, 239.991, 2560, 1440)};
	outputs[1].edidMinHz = 48;
	CapRuntime rt([&] { return outputs; }, false);
	EXPECT_EQ(rt.vrrInfo(2560, 1440, 0, 1).vrr, 0) << "outputs not read yet";
	rt.pollOutputs();
	AutoCapInfo info = rt.vrrInfo(2560, 1440, 0, 1);
	EXPECT_EQ(info.vrr, 1);
	EXPECT_NEAR(info.refreshHz, 239.991, 1e-9);
	EXPECT_EQ(info.vrrMinHz, 48.0);
	EXPECT_FALSE(info.floorRescan) << "no driver name: how it behaves at the floor is unknown";
	EXPECT_EQ(rt.decide(nullptr, 2560, 1440).fps, 0.0) << "asking caps nothing";
	outputs[1].enabled = 0;
	rt.pollOutputs();
	EXPECT_EQ(rt.vrrInfo(2560, 1440, 0, 1).vrr, 2);
	EXPECT_EQ(rt.vrrInfo(2560, 1440, 0, 1).refreshHz, 0.0) << "two screens, neither with VRR on: which one is unknown";
}

// This machine, 2026-11-13: DP-1 (165 Hz) on KWin's VRR policy "Always", so its VRR_ENABLED is always 1; DP-2
// (240 Hz) on "Automatic", on only while the game is the active fullscreen window. Both run 2560x1440. A game on
// DP-2 whose VRR is off was reported with DP-1's state: the readout showed a moving rate where the monitor showed
// a fixed 240 Hz, and Auto capped it for a 165 Hz VRR screen. The swapchain's refresh cycle tells the screen.
TEST(CapRuntime, TheGamesOwnOutputNotAnotherOneWithVrrOn)
{
	EnvGuard env({{"PRESENTMON_FPS_CAP", "auto"}});
	const uint64_t dp1Ns = 6060606, dp2Ns = 4166822;   // what the driver reported for the two screens
	std::vector<pml::DrmOutput> outputs = {output("DP-1", 1, 165.000487, 2560, 1440), output("DP-2", 0, 239.991431, 2560, 1440)};
	outputs[0].driver = outputs[1].driver = "nvidia-drm";
	outputs[0].edidMaxHz = 180;
	CapRuntime rt([&] { return outputs; }, false);
	rt.pollOutputs();

	// On DP-2, VRR off there: off with DP-2's refresh, and no auto cap.
	AutoCapInfo info = rt.vrrInfo(2560, 1440, dp2Ns, 1);
	EXPECT_EQ(info.vrr, 2);
	EXPECT_NEAR(info.refreshHz, 239.991, 1e-3);
	CapDecision d = rt.decide(nullptr, 2560, 1440, dp2Ns);
	EXPECT_EQ(d.autoInfo.vrr, 2);
	EXPECT_EQ(d.fps, 0.0);
	// Without the refresh cycle (no present timing) the old guess stays: the one output with VRR on.
	EXPECT_EQ(rt.vrrInfo(2560, 1440, 0, 1).vrr, 1);
	EXPECT_NEAR(rt.vrrInfo(2560, 1440, 0, 1).refreshHz, 165.0, 1e-3);

	// The game becomes the active fullscreen window: KWin turns DP-2's VRR on.
	outputs[1].enabled = 1;
	rt.pollOutputs();
	info = rt.vrrInfo(2560, 1440, dp2Ns, 1);
	EXPECT_EQ(info.vrr, 1);
	EXPECT_NEAR(info.refreshHz, 239.991, 1e-3);
	EXPECT_EQ(info.vrrMinHz, 48.0);
	EXPECT_TRUE(info.floorRescan) << "nvidia-drm re-scans at the floor";
	EXPECT_EQ(rt.decide(nullptr, 2560, 1440, dp2Ns).fps, 223.0);

	// The window is moved to DP-1: the driver reports DP-1's refresh cycle.
	info = rt.vrrInfo(2560, 1440, dp1Ns, 1);
	EXPECT_EQ(info.vrr, 1);
	EXPECT_NEAR(info.refreshHz, 165.0, 1e-3);
	EXPECT_EQ(rt.decide(nullptr, 2560, 1440, dp1Ns).fps, 157.0);
}

TEST(CapRuntime, PickOutputByRefreshCycle)
{
	std::vector<pml::DrmOutput> outputs = {output("DP-1", 1, 165.000487, 2560, 1440), output("DP-2", 0, 239.991431, 2560, 1440)};
	EXPECT_EQ(pml::pickOutput(outputs, 2560, 1440, 4166822)->name, "DP-2");
	EXPECT_EQ(pml::pickOutput(outputs, 2560, 1440, 6060606)->name, "DP-1");
	EXPECT_EQ(pml::pickOutput(outputs, 0, 0, 4166822)->name, "DP-2") << "the size does not matter";
	// A refresh cycle no output has (a mode change between the two reads): the guess.
	EXPECT_EQ(pml::pickOutput(outputs, 2560, 1440, 8333333)->name, "DP-1");
	// 59.94 and 60 Hz are told apart.
	std::vector<pml::DrmOutput> tv = {output("HDMI-A-1", 0, 59.94, 3840, 2160), output("DP-1", 0, 60.0, 3840, 2160)};
	EXPECT_EQ(pml::pickOutput(tv, 3840, 2160, 16683350)->name, "HDMI-A-1");
	EXPECT_EQ(pml::pickOutput(tv, 3840, 2160, 16666667)->name, "DP-1");
	EXPECT_EQ(pml::pickOutput(tv, 3840, 2160, 0), nullptr) << "two screens, VRR off on both, no refresh cycle";
	// Two screens in the same mode: the one with VRR on, else either (the same refresh, VRR off).
	std::vector<pml::DrmOutput> twins = {output("DP-1", 0, 144.0, 2560, 1440), output("DP-2", 1, 144.0, 2560, 1440)};
	EXPECT_EQ(pml::pickOutput(twins, 2560, 1440, 6944444)->name, "DP-2");
	twins[1].enabled = 0;
	ASSERT_NE(pml::pickOutput(twins, 2560, 1440, 6944444), nullptr);
	EXPECT_EQ(pml::pickOutput(twins, 2560, 1440, 6944444)->enabled, 0);
	// One screen: that one, whatever is known.
	std::vector<pml::DrmOutput> one = {output("eDP-1", 0, 60.0, 1920, 1080)};
	EXPECT_EQ(pml::pickOutput(one, 1920, 1080, 0)->name, "eDP-1");
	// A connected output without a CRTC shows nothing.
	one[0].refreshHz = 0;
	EXPECT_EQ(pml::pickOutput(one, 1920, 1080, 0), nullptr);
	EXPECT_EQ(pml::pickOutput({}, 1920, 1080, 16666667), nullptr);
	EXPECT_TRUE(pml::rescansAtVrrFloor([] { pml::DrmOutput o; o.driver = "nvidia-drm"; return o; }()));
	EXPECT_FALSE(pml::rescansAtVrrFloor([] { pml::DrmOutput o; o.driver = "amdgpu"; return o; }()));
}

TEST(CapRuntime, PickVrrOutputBySize)
{
	// VRR "Always" on two outputs: the one matching the swapchain wins, then the orientation, then the refresh.
	std::vector<pml::DrmOutput> outputs = {output("DP-1", 1, 120.0, 1440, 2560), output("DP-2", 1, 239.991, 2560, 1440)};
	EXPECT_EQ(pml::pickVrrOutput(outputs, 2560, 1440)->name, "DP-2");
	EXPECT_EQ(pml::pickVrrOutput(outputs, 1440, 2560)->name, "DP-1");
	EXPECT_EQ(pml::pickVrrOutput(outputs, 1920, 1080)->name, "DP-2") << "landscape";
	EXPECT_EQ(pml::pickVrrOutput(outputs, 0, 0)->name, "DP-2") << "unknown size: highest refresh";
	outputs[0].enabled = 0;
	outputs[1].enabled = -1;
	EXPECT_EQ(pml::pickVrrOutput(outputs, 2560, 1440), nullptr);
}

TEST(CapRuntime, SegmentSettingsWinOnceWritten)
{
	EnvGuard env({{"PRESENTMON_FPS_CAP", "100"}});
	const std::string name = "pml-cap-test-" + std::to_string(::getpid());
	pml::ProcessIdentity id;
	id.processName = "cap_tests";
	const pml::CapControl initial = CapRuntime::controlFromEnvironment();
	std::string error;
	auto seg = pml::Segment::create(name, id, 64, {}, &error, &initial);
	ASSERT_TRUE(seg) << error;
	CapRuntime rt(nullptr, false);
	EXPECT_EQ(rt.decide(seg.get(), 0, 0).fps, 100.0) << "seeded from the environment";
	pml::CapControl c = pml::readCapControl(*seg);
	c.mode = uint32_t(pml::CapMode::Fixed);
	c.fpsMilli = 57500;
	c.placement = uint32_t(pml::CapPlacement::Early);
	pml::writeCapControl(*seg, c);
	CapDecision d = rt.decide(seg.get(), 0, 0);
	EXPECT_EQ(d.fps, 57.5);
	EXPECT_EQ(d.placement, uint32_t(pml::CapPlacement::Early));
	EXPECT_EQ(d.fgMultiplier, 0u);
	c.fgMultiplier = 4;
	pml::writeCapControl(*seg, c);
	d = rt.decide(seg.get(), 0, 0);
	EXPECT_EQ(d.fgMultiplier, 4u) << "frame generation multiplier from the segment";
	EXPECT_EQ(d.fps, 57.5);
	EXPECT_EQ(d.placement, uint32_t(pml::CapPlacement::Early));
	c.fgMultiplier = 77;
	pml::writeCapControl(*seg, c);
	EXPECT_EQ(rt.decide(seg.get(), 0, 0).fgMultiplier, 0u) << "out of range: automatic";
	c.fgMultiplier = 0;
	pml::writeCapControl(*seg, c);
	d = rt.decide(seg.get(), 0, 0);
	c.mode = uint32_t(pml::CapMode::Off);
	pml::writeCapControl(*seg, c);
	EXPECT_EQ(rt.decide(seg.get(), 0, 0).fps, 0.0);
	EXPECT_TRUE(rt.everActive()) << "stays on: a cap that was in force must be undone on later presents";

	// Status: written at most every 250 ms unless forced.
	LimiterStats st;
	st.meanWaitNs = 2'340'000;
	st.releaseP99Ns = 12'000;
	CapDecision on = d;
	rt.report(seg.get(), on, pml::CapMethod::PresentEarly, &st, 1'000'000'000, true);
	pml::CapControl s = pml::readCapControl(*seg);
	EXPECT_EQ(s.method, uint32_t(pml::CapMethod::PresentEarly));
	EXPECT_EQ(s.effectiveMilli, 57500u);
	EXPECT_EQ(s.meanWaitUs, 2340u);
	EXPECT_EQ(s.lateP99Us, 12u);
	EXPECT_EQ(s.appliedGeneration, d.generation) << "the status names the settings it was computed from";
	CapDecision none;                 // nothing in force, same settings
	none.generation = d.generation;
	rt.report(seg.get(), none, pml::CapMethod::None, nullptr, 1'100'000'000);
	EXPECT_EQ(pml::readCapControl(*seg).effectiveMilli, 57500u) << "too soon: not written";
	rt.report(seg.get(), none, pml::CapMethod::None, nullptr, 1'300'000'000);
	EXPECT_EQ(pml::readCapControl(*seg).effectiveMilli, 0u);

	// A settings change is acknowledged on the next report even inside the 250 ms window (`presentmon cap` waits
	// for appliedGeneration), also when nothing is capped (reportIdle).
	c.mode = uint32_t(pml::CapMode::Fixed);
	c.fpsMilli = 80000;
	const uint32_t g1 = pml::writeCapControl(*seg, c);
	// A decision made before the change (another swapchain's present, still on the old settings) does not
	// acknowledge it: its status would describe the old setting.
	rt.report(seg.get(), none, pml::CapMethod::None, nullptr, 1'340'000'000, true);
	d = rt.decide(seg.get(), 0, 0);
	EXPECT_EQ(d.generation, g1);
	EXPECT_NE(pml::readCapControl(*seg).appliedGeneration, g1);
	rt.report(seg.get(), d, pml::CapMethod::PresentLate, &st, 1'350'000'000);
	s = pml::readCapControl(*seg);
	EXPECT_EQ(s.appliedGeneration, g1);
	EXPECT_EQ(s.effectiveMilli, 80000u);
	c.mode = uint32_t(pml::CapMode::Off);
	const uint32_t g2 = pml::writeCapControl(*seg, c);
	rt.decide(seg.get(), 0, 0);
	rt.reportIdle(seg.get(), 1'360'000'000);
	s = pml::readCapControl(*seg);
	EXPECT_EQ(s.appliedGeneration, g2);
	EXPECT_EQ(s.effectiveMilli, 0u);
	EXPECT_EQ(s.method, uint32_t(pml::CapMethod::None));
	rt.reportIdle(seg.get(), 1'370'000'000);   // nothing new: no write
	EXPECT_EQ(pml::readCapControl(*seg).appliedGeneration, g2);

	// A write in progress (odd generation) is not read: the last settings stay until it is complete.
	c.mode = uint32_t(pml::CapMode::Fixed);
	c.fpsMilli = 70000;
	pml::writeCapControl(*seg, c);
	EXPECT_EQ(rt.decide(seg.get(), 0, 0).fps, 70.0);
	const uint32_t g = pml::atomicLoad(seg->header().cap.generation);
	pml::atomicStore(seg->header().cap.generation, g + 1);   // a writer between its stores
	pml::atomicStore(seg->header().cap.fpsMilli, 30000u);
	EXPECT_EQ(rt.decide(seg.get(), 0, 0).fps, 70.0);
	pml::atomicStore(seg->header().cap.generation, g + 2);   // ... done
	EXPECT_EQ(rt.decide(seg.get(), 0, 0).fps, 30.0);

	// Values only a foreign writer can store: below 1 fps or above 10000 is no cap, never an endless wait.
	c.fpsMilli = 10;
	pml::writeCapControl(*seg, c);
	EXPECT_EQ(rt.decide(seg.get(), 0, 0).fps, 0.0);
	c.fpsMilli = 20'000'000;
	pml::writeCapControl(*seg, c);
	EXPECT_EQ(rt.decide(seg.get(), 0, 0).fps, 0.0);
	seg->unlink();
}

TEST(CapRuntime, ForkedChildStartsClean)
{
	// The process's runtime registers fork handlers: a child forked while another thread holds the runtime's locks
	// (here: the parent keeps deciding in a loop) can still decide and poll.
	CapRuntime &rt = CapRuntime::get();
	std::atomic<bool> stop{false};
	std::thread busy([&] {
		while (!stop.load())
		{
			rt.decide(nullptr, 0, 0);
			rt.forgetOutputs();
		}
	});
	for (int i = 0; i < 20; i++)
	{
		const pid_t child = ::fork();
		if (child == 0)
		{
			rt.decide(nullptr, 0, 0);
			rt.forgetOutputs();
			::_exit(0);
		}
		int status = -1;
		ASSERT_EQ(::waitpid(child, &status, 0), child);
		EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	}
	stop = true;
	busy.join();
}

TEST(CapRuntime, CompositorGap)
{
	{
		EnvGuard env({{"PRESENTMON_FPS_CAP", "144"}, {"PRESENTMON_CAP_COMPOSITOR_GAP_US", "700"}});
		EXPECT_EQ(CapRuntime::controlFromEnvironment().compositorGapUs, 700u);
		CapRuntime rt(nullptr, false);
		EXPECT_EQ(rt.decide(nullptr, 0, 0).compositorGapUs, 700u);
	}
	{
		EnvGuard env({{"PRESENTMON_FPS_CAP", "144"}, {"PRESENTMON_CAP_COMPOSITOR_GAP_US", "99999"}});
		CapRuntime rt(nullptr, false);
		EXPECT_EQ(rt.decide(nullptr, 0, 0).compositorGapUs, kMaxCompositorGapUs) << "bounded";
	}
}

TEST(CapRuntime, PlacementNames)
{
	// RivaTuner's names and the older late/early, any case; anything else is refused (the environment then keeps
	// async, with a warning).
	uint32_t p = 99;
	const std::pair<const char *, pml::CapPlacement> names[] = {
	    {"async", pml::CapPlacement::Late},  {"late", pml::CapPlacement::Late},
	    {"back", pml::CapPlacement::Back},   {"Back", pml::CapPlacement::Back},
	    {"front", pml::CapPlacement::Early}, {"Early", pml::CapPlacement::Early},
	    {"predictive", pml::CapPlacement::Predictive}};
	for (const auto &[text, want] : names)
	{
		EXPECT_TRUE(CapRuntime::parsePlacement(text, &p)) << text;
		EXPECT_EQ(p, uint32_t(want)) << text;
	}
	for (const char *bad : {"", "middle", "front-edge", "predict"})
		EXPECT_FALSE(CapRuntime::parsePlacement(bad, &p)) << bad;
	EXPECT_FALSE(CapRuntime::parsePlacement(nullptr, &p));
	{
		EnvGuard env({{"PRESENTMON_FPS_CAP", "141"}, {"PRESENTMON_CAP_PLACEMENT", "predictive"}});
		EXPECT_EQ(CapRuntime::controlFromEnvironment().placement, uint32_t(pml::CapPlacement::Predictive));
		CapRuntime rt(nullptr, false);
		EXPECT_EQ(rt.decide(nullptr, 0, 0).placement, uint32_t(pml::CapPlacement::Predictive));
	}
	{
		EnvGuard env({{"PRESENTMON_FPS_CAP", "141"}, {"PRESENTMON_CAP_PLACEMENT", "sideways"}});
		EXPECT_EQ(CapRuntime::controlFromEnvironment().placement, uint32_t(pml::CapPlacement::Late));
	}
}
