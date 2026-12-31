// SPDX-License-Identifier: MIT
// Tests for the layer <-> reader contract (src/common).
#include "pml/clock.hpp"
#include "pml/fg_status.hpp"
#include "pml/overlay_panels.hpp"
#include "pml/process_info.hpp"
#include "pml/shm.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <sched.h>
#include <set>
#include <string>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace pml;

namespace {

std::string uniqueName(const char *tag)
{
	static int counter = 0;
	return std::string("pml-test.") + tag + "." + std::to_string(::getpid()) + "." + std::to_string(counter++);
}

struct SegmentGuard
{
	std::unique_ptr<Segment> segment;
	~SegmentGuard()
	{
		if (segment)
			segment->unlink();
	}
};

ProcessIdentity testIdentity()
{
	ProcessIdentity id = currentProcessIdentity();
	id.engineName = "TestEngine";
	id.applicationName = "TestApp";
	id.layerVersion = "test";
	return id;
}

FrameRecord makeRecord(uint64_t i)
{
	FrameRecord r = {};
	r.swapchainSerial = 1;
	r.swapchainHandle = 0x1234;
	r.frameIndex = i;
	r.presentId = i * 7 + 1;
	r.presentStartNs = 1'000'000 + i * 1000;
	r.presentEndNs = r.presentStartNs + 50;
	r.screenNs = ~i;   // checksum-like pattern for torn-read detection
	for (uint64_t &word : r.reserved)
		word = i ^ 0x5a5a5a5a5a5a5a5aull;
	return r;
}

bool recordIsConsistent(const FrameRecord &r)
{
	if (r.presentId != r.frameIndex * 7 + 1 || r.screenNs != ~r.frameIndex ||
	    r.presentStartNs != 1'000'000 + r.frameIndex * 1000)
		return false;
	for (uint64_t word : r.reserved)
		if (word != (r.frameIndex ^ 0x5a5a5a5a5a5a5a5aull))
			return false;
	return true;
}

} // namespace

TEST(Clock, MonotonicAndNonZero)
{
	uint64_t a = monotonicNs();
	uint64_t b = monotonicNs();
	EXPECT_GT(a, 0u);
	EXPECT_GE(b, a);
}

TEST(ProcessInfo, Self)
{
	int pid = ::getpid();
	EXPECT_EQ(detectProcessName(pid), "pml_common_tests");
	EXPECT_NE(readProcessStartTicks(pid), 0u);
	EXPECT_TRUE(processAlive(pid, readProcessStartTicks(pid)));
	EXPECT_FALSE(processAlive(pid, readProcessStartTicks(pid) + 1));
	EXPECT_NE(currentThreadId(), 0u);
}

TEST(ProcessInfo, DeadChildIsNotAlive)
{
	pid_t child = ::fork();
	if (child == 0)
		::_exit(0);
	ASSERT_GT(child, 0);
	int status = 0;
	::waitpid(child, &status, 0);
	EXPECT_FALSE(processAlive(child, 0));
}

TEST(ProcessInfo, ZombieChildIsNotAlive)
{
	pid_t child = ::fork();
	if (child == 0)
		::_exit(0);
	ASSERT_GT(child, 0);
	// Wait until the child has exited but leave it unreaped, so it stays a zombie.
	siginfo_t info = {};
	ASSERT_EQ(::waitid(P_PID, id_t(child), &info, WEXITED | WNOWAIT), 0);
	EXPECT_NE(readProcessStartTicks(child), 0u); // still listed in /proc
	EXPECT_FALSE(processAlive(child, 0));
	int status = 0;
	::waitpid(child, &status, 0);
}

TEST(Segment, CreateOpenAndHeader)
{
	SegmentGuard guard;
	OverlayControl overlay = {};
	overlay.visible = 1;
	overlay.position = uint32_t(OverlayPosition::TopRight);
	std::string error;
	std::string name = uniqueName("hdr");
	guard.segment = Segment::create(name, testIdentity(), 64, overlay, &error);
	ASSERT_TRUE(guard.segment) << error;

	auto reader = Segment::open(name, &error);
	ASSERT_TRUE(reader) << error;
	const SegmentHeader &h = reader->header();
	EXPECT_EQ(atomicLoad(h.magic), kMagic);
	EXPECT_EQ(h.version, kProtocolVersion);
	EXPECT_EQ(h.pid, ::getpid());
	EXPECT_EQ(h.ringCapacity, 64u);
	EXPECT_EQ(h.layerBits, uint32_t(sizeof(void *) * 8));
	EXPECT_STREQ(h.processName, "pml_common_tests");
	EXPECT_STREQ(h.engineName, "TestEngine");
	EXPECT_EQ(atomicLoad(h.state), uint32_t(SegmentState::Live));
	EXPECT_EQ(reader->size(), segmentSize(64));

	OverlayControl c = readOverlayControl(*reader);
	EXPECT_EQ(c.visible, 1u);
	EXPECT_EQ(c.position, uint32_t(OverlayPosition::TopRight));
	EXPECT_EQ(c.generation, 1u);

	// It shows up in discovery only for real pid-named segments; ours has a test name.
	EXPECT_FALSE(segmentIsStale(*reader, monotonicNs()));
}

TEST(Segment, CapControlRoundTrip)
{
	SegmentGuard guard;
	CapControl initial = {};
	initial.mode = uint32_t(CapMode::Fixed);
	initial.fpsMilli = 141000;
	initial.placement = uint32_t(CapPlacement::Early);
	initial.fgMultiplier = 2;
	initial.fgLayout = uint32_t(CapFgLayout::Above);
	initial.compositorGapUs = 700;
	std::string error;
	std::string name = uniqueName("cap");
	guard.segment = Segment::create(name, testIdentity(), 64, {}, &error, &initial);
	ASSERT_TRUE(guard.segment) << error;
	auto reader = Segment::open(name, &error);
	ASSERT_TRUE(reader) << error;

	CapControl c = readCapControl(*reader);
	EXPECT_EQ(c.generation, 2u) << "even: no write in progress";
	EXPECT_EQ(c.appliedGeneration, 0u);
	EXPECT_EQ(c.available, 1u) << "a layer with frame caps";
	EXPECT_EQ(c.mode, uint32_t(CapMode::Fixed));
	EXPECT_EQ(c.fpsMilli, 141000u);
	EXPECT_EQ(c.placement, uint32_t(CapPlacement::Early));
	EXPECT_EQ(c.fgMultiplier, 2u) << "frame generation multiplier seeded at creation";
	EXPECT_EQ(c.fgLayout, uint32_t(CapFgLayout::Above));
	EXPECT_EQ(readFgStatus(*reader), 0u) << "no frame generation state until the layer writes one";
	EXPECT_EQ(c.compositorGapUs, 700u);

	// A reader writes the setting: generation moves, the status stays.
	c.mode = uint32_t(CapMode::Auto);
	c.fpsMilli = 0;
	c.flags = kCapNoReflex;
	c.fgMultiplier = 3;
	c.fgLayout = uint32_t(CapFgLayout::BelowAsync);
	c.effectiveMilli = 999;   // ignored: readers do not write the status
	EXPECT_EQ(writeCapControl(*reader, c), 4u);
	CapControl d = readCapControl(*guard.segment);
	EXPECT_EQ(d.generation, 4u);
	EXPECT_EQ(d.mode, uint32_t(CapMode::Auto));
	EXPECT_EQ(d.flags, uint32_t(kCapNoReflex));
	EXPECT_EQ(d.fgMultiplier, 3u);
	EXPECT_EQ(d.fgLayout, uint32_t(CapFgLayout::BelowAsync));
	EXPECT_EQ(d.effectiveMilli, 0u);

	// The layer writes the status: the setting and generation stay.
	CapControl s = {};
	s.available = 1;
	s.method = uint32_t(CapMethod::Reflex);
	s.effectiveMilli = 224000;
	s.refreshMilli = 239991;
	s.vrr = 1;
	s.appliedGeneration = 4;
	writeCapStatus(*guard.segment, s);
	CapControl e = readCapControl(*reader);
	EXPECT_EQ(e.generation, 4u);
	EXPECT_EQ(e.appliedGeneration, 4u);
	EXPECT_EQ(e.mode, uint32_t(CapMode::Auto));
	EXPECT_EQ(e.fgMultiplier, 3u) << "the layer's status write leaves the setting alone";
	EXPECT_EQ(e.fgLayout, uint32_t(CapFgLayout::BelowAsync));

	// The frame generation state: one word, written by the layer only, untouched by a reader's settings write.
	FgStatus fg;
	fg.valid = true;
	fg.usedN = 2;
	fg.seenS = 2;
	fg.conf = FgConf::High;
	fg.layout = FgLayout::SyncBurst;
	writeFgStatus(*guard.segment, encodeFgStatus(fg));
	EXPECT_EQ(decodeFgStatus(readFgStatus(*reader)), fg);
	writeCapControl(*reader, c);
	EXPECT_EQ(decodeFgStatus(readFgStatus(*guard.segment)), fg) << "a settings write leaves the layer's state alone";
	EXPECT_EQ(e.method, uint32_t(CapMethod::Reflex));
	EXPECT_EQ(e.effectiveMilli, 224000u);
	EXPECT_EQ(e.refreshMilli, 239991u);
	EXPECT_EQ(e.vrr, 1u);
}

TEST(FgStatus, EncodeDecode)
{
	EXPECT_EQ(encodeFgStatus(FgStatus{}), 0u) << "invalid: the word a layer without the field leaves";
	EXPECT_FALSE(decodeFgStatus(0).valid);
	EXPECT_EQ(describeFgStatus(decodeFgStatus(0)), "");
	EXPECT_EQ(describeFgShort(decodeFgStatus(0)), "");

	// Every field survives the word, one at a time and all together.
	FgStatus all;
	all.valid = true;
	all.usedN = 6;
	all.seenS = 5;
	all.conf = FgConf::High;
	all.layout = FgLayout::AsyncNoReflex;
	all.source = FgSource::Carried;
	all.why = FgWhy::Settling;
	all.explicitN = all.notApplied = all.mismatch = all.clamped = all.oscillating = true;
	all.earlyForcedLate = all.smoothMotionHint = all.reflex = all.presentPaced = true;
	EXPECT_EQ(decodeFgStatus(encodeFgStatus(all)), all);
	for (uint32_t layout = 0; layout <= uint32_t(FgLayout::AsyncNoReflex); layout++)
	{
		for (uint32_t why = 0; why <= uint32_t(FgWhy::Settling); why++)
		{
			FgStatus s;
			s.valid = true;
			s.layout = FgLayout(layout);
			s.why = FgWhy(why);
			s.notApplied = why != 0;
			EXPECT_EQ(decodeFgStatus(encodeFgStatus(s)), s);
			EXPECT_FALSE(describeFgStatus(s).empty());
			EXPECT_EQ(fgNotAppliedReason(s).empty(), why == 0);
		}
	}
	const auto one = [](auto set) {
		FgStatus s;
		s.valid = true;
		set(s);
		EXPECT_EQ(decodeFgStatus(encodeFgStatus(s)), s);
	};
	one([](FgStatus &s) { s.explicitN = true; });
	one([](FgStatus &s) { s.notApplied = true; });
	one([](FgStatus &s) { s.mismatch = true; });
	one([](FgStatus &s) { s.clamped = true; });
	one([](FgStatus &s) { s.oscillating = true; });
	one([](FgStatus &s) { s.earlyForcedLate = true; });
	one([](FgStatus &s) { s.smoothMotionHint = true; });
	one([](FgStatus &s) { s.reflex = true; });
	one([](FgStatus &s) { s.presentPaced = true; });
	one([](FgStatus &s) { s.source = FgSource::User; });
	one([](FgStatus &s) { s.conf = FgConf::Medium; });
}

TEST(FgStatus, Describe)
{
	FgStatus s;
	s.valid = true;
	s.layout = FgLayout::None;
	s.conf = FgConf::High;
	s.seenS = 1;
	EXPECT_EQ(describeFgStatus(s), "none detected, using 1x");
	EXPECT_EQ(describeFgShort(s), "") << "no frame generation: the overlay line stays as it was";

	s.layout = FgLayout::SyncBurst;
	s.usedN = s.seenS = 2;
	EXPECT_EQ(describeFgStatus(s), "detected 2x (Reflex calls), using 2x");
	EXPECT_EQ(describeFgShort(s), ", fg auto (2x)");

	s.explicitN = true;
	s.usedN = 3;
	s.mismatch = true;
	EXPECT_EQ(describeFgStatus(s), "set 3x, 2x seen at the layer (generated frames presented on the game's thread)");
	EXPECT_EQ(describeFgShort(s), ", fg 3x set / 2x seen");

	FgStatus p;
	p.valid = true;
	p.explicitN = true;
	p.usedN = 2;
	p.notApplied = true;
	p.why = FgWhy::NoTicks;
	EXPECT_EQ(describeFgShort(p), ", fg: cap not applied");
	EXPECT_NE(fgNotAppliedReason(p).find("cannot be counted"), std::string::npos);
	p.notApplied = false;
	EXPECT_EQ(fgNotAppliedReason(p), "") << "a reason only while the cap is not applied";

	FgStatus hint;
	hint.valid = true;
	hint.layout = FgLayout::Above;
	hint.source = FgSource::Hint;
	hint.smoothMotionHint = true;
	EXPECT_NE(describeFgStatus(hint).find("Smooth Motion"), std::string::npos);
	EXPECT_NE(describeFgStatus(hint).find("(set the multiplier)"), std::string::npos);
	EXPECT_EQ(describeFgShort(hint), ", fg: set multiplier") << "the short form says the same";

	FgStatus settling;
	settling.valid = true;
	settling.layout = FgLayout::Settling;
	EXPECT_EQ(describeFgShort(settling), ", fg settling");
	EXPECT_TRUE(fgStatusNotable(settling));

	// Switched off by hand: said so, also with a generator counted and a layout stored.
	FgStatus off;
	off.valid = true;
	off.explicitN = true;
	off.usedN = 1;
	off.seenS = 1;
	off.layout = FgLayout::None;
	EXPECT_EQ(describeFgStatus(off), "off (set by hand)");
	EXPECT_FALSE(fgStatusNotable(off)) << "nothing to report on its own: the setting text says 'fg off'";
	off.layout = FgLayout::SyncBurst;
	off.seenS = 2;
	off.mismatch = true;
	EXPECT_EQ(describeFgStatus(off), "off (set by hand), 2x seen at the layer");
	EXPECT_TRUE(fgStatusNotable(off));
	off.layout = FgLayout::Settling;
	EXPECT_EQ(describeFgStatus(off), "off (set by hand), 2x seen at the layer") << "off wins over settling";

	// The layout "above" set by hand shows without a multiplier too, and says when the count contradicts it.
	FgStatus above;
	above.valid = true;
	above.layout = FgLayout::Above;
	above.source = FgSource::User;
	above.usedN = 1;
	above.seenS = 1;
	EXPECT_TRUE(fgStatusNotable(above));
	EXPECT_EQ(describeFgStatus(above), "generator below the layer (set by hand), multiplier not set, using 1x");
	above.seenS = 2;
	above.mismatch = true;
	EXPECT_NE(describeFgStatus(above).find("the layer counts 2x"), std::string::npos);
	// The driver spaces the presents themselves (DLSS frame generation): said after the count, whatever is set.
	FgStatus paced;
	paced.valid = true;
	paced.layout = FgLayout::AsyncReflex;
	paced.conf = FgConf::High;
	paced.usedN = paced.seenS = 3;
	paced.reflex = paced.presentPaced = true;
	EXPECT_EQ(describeFgStatus(paced), "detected 3x (Reflex calls), using 3x; the driver spaces the presented frames, "
	                                   "Reflex interval at the cap itself");
	EXPECT_EQ(describeFgShort(paced), ", fg auto (3x)");
	paced.explicitN = true;
	paced.usedN = 2;
	paced.mismatch = true;
	EXPECT_EQ(describeFgStatus(paced),
	          "set 2x, 3x seen at the layer (presents from another thread, paced through Reflex only); the driver "
	          "spaces the presented frames, Reflex interval at the cap itself");
	paced.usedN = 1;
	EXPECT_EQ(describeFgStatus(paced), "off (set by hand), 3x seen at the layer; the driver spaces the presented "
	                                   "frames, Reflex interval at the cap itself");
	FgStatus none;
	none.valid = true;
	none.layout = FgLayout::None;
	none.usedN = none.seenS = 1;
	EXPECT_FALSE(fgStatusNotable(none));
	EXPECT_FALSE(fgStatusNotable(FgStatus()));
}

// The word is read by a CLI, a GUI and an overlay that may be older or newer than the layer: the numbers stay.
static_assert(uint32_t(FgLayout::Unknown) == 0 && uint32_t(FgLayout::None) == 1 && uint32_t(FgLayout::Above) == 2 &&
              uint32_t(FgLayout::SyncBurst) == 3 && uint32_t(FgLayout::AsyncReflex) == 4 &&
              uint32_t(FgLayout::Settling) == 5 && uint32_t(FgLayout::Multi) == 6 &&
              uint32_t(FgLayout::AsyncNoReflex) == 7);
static_assert(uint32_t(FgConf::None) == 0 && uint32_t(FgConf::Medium) == 1 && uint32_t(FgConf::High) == 2);
static_assert(uint32_t(FgSource::Observed) == 0 && uint32_t(FgSource::Hint) == 1 && uint32_t(FgSource::User) == 2 &&
              uint32_t(FgSource::Carried) == 3);
static_assert(uint32_t(FgWhy::None) == 0 && uint32_t(FgWhy::NoTicks) == 1 && uint32_t(FgWhy::AsyncNoReflex) == 2 &&
              uint32_t(FgWhy::ReflexOff) == 3 && uint32_t(FgWhy::ReflexRejected) == 4 &&
              uint32_t(FgWhy::StaleTicks) == 5 && uint32_t(FgWhy::Settling) == 6);

TEST(FgStatus, WordLayout)
{
	// One field at a time at its place in the word.
	const auto word = [](auto set) {
		FgStatus s;
		s.valid = true;
		s.usedN = 0;
		set(s);
		return encodeFgStatus(s) & ~(uint64_t(1) << 63);
	};
	EXPECT_EQ(word([](FgStatus &s) { s.usedN = 6; }), 6u);
	EXPECT_EQ(word([](FgStatus &s) { s.seenS = 5; }), 5u << 4);
	EXPECT_EQ(word([](FgStatus &s) { s.conf = FgConf::High; }), 2u << 8);
	EXPECT_EQ(word([](FgStatus &s) { s.layout = FgLayout::AsyncNoReflex; }), 7u << 10);
	EXPECT_EQ(word([](FgStatus &s) { s.why = FgWhy::Settling; }), 6u << 13);
	EXPECT_EQ(word([](FgStatus &s) { s.explicitN = true; }), 1u << 18);
	EXPECT_EQ(word([](FgStatus &s) { s.notApplied = true; }), 1u << 19);
	EXPECT_EQ(word([](FgStatus &s) { s.mismatch = true; }), 1u << 20);
	EXPECT_EQ(word([](FgStatus &s) { s.source = FgSource::Carried; }), 3u << 21);
	EXPECT_EQ(word([](FgStatus &s) { s.clamped = true; }), 1u << 23);
	EXPECT_EQ(word([](FgStatus &s) { s.oscillating = true; }), 1u << 24);
	EXPECT_EQ(word([](FgStatus &s) { s.earlyForcedLate = true; }), 1u << 25);
	EXPECT_EQ(word([](FgStatus &s) { s.smoothMotionHint = true; }), 1u << 26);
	EXPECT_EQ(word([](FgStatus &s) { s.reflex = true; }), 1u << 27);
	EXPECT_EQ(word([](FgStatus &s) { s.presentPaced = true; }), 1u << 28);
	for (uint32_t layout = 0; layout <= 7; layout++)
	{
		FgStatus s;
		s.valid = true;
		s.layout = FgLayout(layout);
		EXPECT_EQ(decodeFgStatus(encodeFgStatus(s)).layout, FgLayout(layout));
	}
}

TEST(FgStatus, Notable)
{
	const auto plain = [] {
		FgStatus s;
		s.valid = true;
		s.layout = FgLayout::None;
		s.usedN = s.seenS = 1;
		return s;
	};
	EXPECT_FALSE(fgStatusNotable(plain()));
	// Each thing worth a line, on its own.
	const auto with = [&](auto set) {
		FgStatus s = plain();
		set(s);
		return fgStatusNotable(s);
	};
	EXPECT_TRUE(with([](FgStatus &s) { s.notApplied = true; }));
	EXPECT_TRUE(with([](FgStatus &s) { s.usedN = 2; }));
	EXPECT_TRUE(with([](FgStatus &s) { s.mismatch = true; }));
	EXPECT_TRUE(with([](FgStatus &s) { s.earlyForcedLate = true; }));
	EXPECT_TRUE(with([](FgStatus &s) { s.clamped = true; }));
	EXPECT_TRUE(with([](FgStatus &s) { s.smoothMotionHint = true; }));
	EXPECT_TRUE(with([](FgStatus &s) { s.layout = FgLayout::Settling; }));
	EXPECT_TRUE(with([](FgStatus &s) { s.layout = FgLayout::AsyncNoReflex; }));
	EXPECT_TRUE(with([](FgStatus &s) { s.source = FgSource::User; }));
	// Not: what changes nothing about the cap.
	EXPECT_FALSE(with([](FgStatus &s) { s.oscillating = true; }));
	EXPECT_FALSE(with([](FgStatus &s) { s.reflex = true; }));
	EXPECT_FALSE(with([](FgStatus &s) { s.presentPaced = true; })) << "comes with a count of 2 or more, which is";
	EXPECT_FALSE(with([](FgStatus &s) { s.explicitN = true; })) << "off by hand: the setting text says so";
	EXPECT_FALSE(with([](FgStatus &s) { s.source = FgSource::Hint; }));
	EXPECT_FALSE(with([](FgStatus &s) { s.source = FgSource::Carried; }));
	EXPECT_FALSE(with([](FgStatus &s) { s.layout = FgLayout::SyncBurst; s.conf = FgConf::High; }));
	// Nothing is notable in a word the layer did not write.
	FgStatus invalid;
	invalid.notApplied = invalid.mismatch = invalid.clamped = true;
	invalid.usedN = 3;
	EXPECT_FALSE(fgStatusNotable(invalid));

	// Switched off by hand, the cap is as without frame generation: a count under way or a presenter thread is no
	// news then. What contradicts the setting still is.
	for (const FgLayout layout : { FgLayout::Settling, FgLayout::AsyncNoReflex })
	{
		FgStatus off = plain();
		off.explicitN = true;
		off.layout = layout;
		off.seenS = 0;
		EXPECT_FALSE(fgStatusNotable(off)) << uint32_t(layout);
		EXPECT_EQ(describeFgShort(off), "") << uint32_t(layout);
		off.seenS = 2;
		off.mismatch = true;
		EXPECT_TRUE(fgStatusNotable(off)) << uint32_t(layout);
		EXPECT_EQ(describeFgShort(off), ", fg off / 2x seen") << uint32_t(layout);
		off.mismatch = false;
		off.notApplied = true;
		EXPECT_TRUE(fgStatusNotable(off)) << uint32_t(layout);
		EXPECT_EQ(describeFgShort(off), ", fg: cap not applied") << uint32_t(layout);
		// A multiplier above 1 set by hand does not hide the count under way.
		FgStatus two = plain();
		two.explicitN = true;
		two.usedN = 2;
		two.layout = layout;
		EXPECT_TRUE(fgStatusNotable(two)) << uint32_t(layout);
	}
	// The same for Smooth Motion's multiplier that cannot be read: "set the multiplier" is answered by "off".
	for (const FgLayout layout : { FgLayout::None, FgLayout::Above, FgLayout::Unknown })
	{
		FgStatus off = plain();
		off.explicitN = true;
		off.layout = layout;
		off.smoothMotionHint = true;
		EXPECT_FALSE(fgStatusNotable(off)) << uint32_t(layout);
		EXPECT_EQ(describeFgShort(off), "") << uint32_t(layout);
		off.explicitN = false;
		EXPECT_TRUE(fgStatusNotable(off)) << uint32_t(layout);
	}
}

TEST(FgStatus, ShortForm)
{
	const auto with = [](FgLayout layout, uint32_t usedN, uint32_t seenS, bool explicitN) {
		FgStatus s;
		s.valid = true;
		s.layout = layout;
		s.usedN = usedN;
		s.seenS = seenS;
		s.explicitN = explicitN;
		return s;
	};
	// After a text that does not name the setting (the overlay's cap line), and after one that does (`presentmon
	// list`: "..., fg 3x; in force ..."): there only what the layer adds.
	FgStatus s = with(FgLayout::SyncBurst, 2, 2, false);
	EXPECT_EQ(describeFgShort(s), ", fg auto (2x)");
	EXPECT_EQ(describeFgShort(s, false), ", fg auto (2x)");
	s = with(FgLayout::SyncBurst, 2, 2, true);
	EXPECT_EQ(describeFgShort(s), ", fg 2x");
	EXPECT_EQ(describeFgShort(s, true), "");
	s = with(FgLayout::SyncBurst, 3, 2, true);
	s.mismatch = true;
	EXPECT_EQ(describeFgShort(s), ", fg 3x set / 2x seen");
	EXPECT_EQ(describeFgShort(s, true), ", 2x seen");
	s.seenS = 3;   // the layout is what disagrees, not the number
	EXPECT_EQ(describeFgShort(s), ", fg 3x");
	EXPECT_EQ(describeFgShort(s, true), "");
	s = with(FgLayout::SyncBurst, 3, 1, true);
	s.mismatch = true;
	EXPECT_EQ(describeFgShort(s), ", fg 3x") << "one present per game frame seen is not a multiplier seen";
	s = with(FgLayout::None, 1, 1, true);
	EXPECT_EQ(describeFgShort(s), "");
	EXPECT_EQ(describeFgShort(s, true), "");
	s = with(FgLayout::SyncBurst, 1, 2, true);
	EXPECT_EQ(describeFgShort(s), ", fg off / 2x seen");
	EXPECT_EQ(describeFgShort(s, true), ", 2x seen");
	s = with(FgLayout::Settling, 3, 0, true);
	EXPECT_EQ(describeFgShort(s), ", fg settling");
	EXPECT_EQ(describeFgShort(s, true), ", fg settling") << "the setting text does not say that";
	s.notApplied = true;
	EXPECT_EQ(describeFgShort(s, true), ", fg: cap not applied");
	// The layout "above" set by hand against a count.
	s = with(FgLayout::Above, 1, 2, false);
	s.source = FgSource::User;
	s.mismatch = true;
	EXPECT_EQ(describeFgShort(s), ", fg 1x / 2x seen");
	s.mismatch = false;
	EXPECT_EQ(describeFgShort(s), "");
	s = with(FgLayout::Above, 1, 2, false);
	s.mismatch = true;   // not set by hand
	EXPECT_EQ(describeFgShort(s), "");
	// With a multiplier set as well, the count contradicts the layout even when the numbers agree.
	s = with(FgLayout::Above, 2, 2, true);
	s.source = FgSource::User;
	s.mismatch = true;
	EXPECT_EQ(describeFgShort(s), ", fg 2x set / 2x seen");
	EXPECT_EQ(describeFgShort(s, true), ", 2x seen");
	s.seenS = 3;
	EXPECT_EQ(describeFgShort(s), ", fg 2x set / 3x seen");
	s.seenS = 1;   // nothing generated counted: no contradiction
	s.mismatch = false;
	EXPECT_EQ(describeFgShort(s), ", fg 2x");
	EXPECT_EQ(describeFgShort(s, true), "");
	// Smooth Motion with no multiplier set: what the user has to do. Not once one is set, in use or switched off.
	for (const FgLayout layout : { FgLayout::None, FgLayout::Above })
	{
		s = with(layout, 1, 1, false);
		EXPECT_EQ(describeFgShort(s), "") << uint32_t(layout);
		s.smoothMotionHint = true;
		EXPECT_EQ(describeFgShort(s), ", fg: set multiplier") << uint32_t(layout);
		s.explicitN = true;
		EXPECT_EQ(describeFgShort(s), "") << uint32_t(layout);
		s.usedN = 2;
		EXPECT_EQ(describeFgShort(s), ", fg 2x") << uint32_t(layout);
		EXPECT_EQ(describeFgShort(s, true), "") << uint32_t(layout);
	}
	s = with(FgLayout::SyncBurst, 2, 2, false);   // a generator counted at the layer: its number, not the hint
	s.smoothMotionHint = true;
	EXPECT_EQ(describeFgShort(s), ", fg auto (2x)");
	s = with(FgLayout::Unknown, 1, 0, false);     // layer order unknown: the long form gives no advice either
	s.smoothMotionHint = true;
	EXPECT_EQ(describeFgShort(s), "");
	// Nothing from a word the layer did not write.
	FgStatus invalid = with(FgLayout::SyncBurst, 2, 2, false);
	invalid.valid = false;
	EXPECT_EQ(describeFgShort(invalid), "");
	EXPECT_EQ(describeFgShort(invalid, true), "");
}

TEST(FgStatus, NotAppliedReasons)
{
	FgStatus s;
	s.valid = true;
	s.notApplied = true;
	s.why = FgWhy::NoTicks;
	// Without a multiplier set, both it and the layout are missing; with one, only the layout.
	EXPECT_NE(fgNotAppliedReason(s).find("set the multiplier and that layout by hand"), std::string::npos);
	s.explicitN = true;
	s.usedN = 2;
	EXPECT_EQ(fgNotAppliedReason(s).find("set the multiplier"), std::string::npos) << fgNotAppliedReason(s);
	EXPECT_NE(fgNotAppliedReason(s).find("where the generator sits is not known"), std::string::npos);
	EXPECT_NE(fgNotAppliedReason(s).find("set that layout by hand"), std::string::npos);
	// The layout set by hand (below-sync without Reflex calls): the layout is known, the calls are what is missing.
	s.source = FgSource::User;
	s.layout = FgLayout::SyncBurst;
	for (const bool explicitN : { true, false })
	{
		s.explicitN = explicitN;
		const std::string why = fgNotAppliedReason(s);
		EXPECT_EQ(why.find("not known"), std::string::npos) << why;
		EXPECT_EQ(why.find("by hand)"), std::string::npos) << why;
		EXPECT_NE(why.find("layout set by hand needs the game's Reflex calls"), std::string::npos) << why;
		EXPECT_NE(why.find("the game's own limiter"), std::string::npos) << why;
	}
	s.source = FgSource::Observed;
	s.explicitN = true;
	s.why = FgWhy::ReflexOff;
	EXPECT_EQ(fgNotAppliedReason(s), "no safe place to wait at the present, and Reflex use is turned off");
	s.why = FgWhy::ReflexRejected;
	EXPECT_EQ(fgNotAppliedReason(s),
	          "no safe place to wait at the present, and the driver did not take the Reflex interval");
	// Every reason has a text of its own.
	std::set<std::string> texts;
	for (uint32_t why = 0; why <= uint32_t(FgWhy::Settling); why++)
	{
		s.why = FgWhy(why);
		EXPECT_TRUE(texts.insert(fgNotAppliedReason(s)).second) << why;
	}
}

TEST(FgStatus, DescribeLayouts)
{
	const auto with = [](FgLayout layout, uint32_t usedN, uint32_t seenS, FgSource source = FgSource::Observed) {
		FgStatus s;
		s.valid = true;
		s.layout = layout;
		s.usedN = usedN;
		s.seenS = seenS;
		s.source = source;
		return s;
	};

	// Settling: the count is under way, or there is nothing to count with (then the reason is in the text).
	FgStatus s = with(FgLayout::Settling, 1, 0);
	EXPECT_EQ(describeFgStatus(s), "settling (counting presents per game frame), using 1x, waits in the present suppressed");
	s.why = FgWhy::NoTicks;
	EXPECT_EQ(describeFgStatus(s), "not counted (no Reflex calls), using 1x, waits in the present suppressed");
	s.why = FgWhy::StaleTicks;
	EXPECT_EQ(describeFgStatus(s),
	          "not counted (the game's Reflex calls stopped), using 1x, waits in the present suppressed");
	s.notApplied = true;
	EXPECT_EQ(fgNotAppliedReason(s), "the game's Reflex calls stopped (frame generation off now? set the multiplier to off)");
	s.why = FgWhy::Settling;
	EXPECT_EQ(fgNotAppliedReason(s), "presents per game frame not settled yet");
	s = with(FgLayout::Settling, 3, 0);
	s.explicitN = true;
	EXPECT_EQ(describeFgStatus(s), "settling (counting presents per game frame), using 3x, waits in the present suppressed")
		<< "a multiplier set by hand is used while the count settles";

	// A generator's presents from a thread of its own: evenly spaced, or handed over in bursts.
	EXPECT_EQ(describeFgStatus(with(FgLayout::AsyncReflex, 2, 2)), "detected 2x (Reflex calls), using 2x");
	s = with(FgLayout::Multi, 2, 2);
	EXPECT_EQ(describeFgStatus(s), "detected 2x in bursts from another thread (Reflex calls), using 2x");
	EXPECT_EQ(describeFgShort(s), ", fg auto (2x)");
	EXPECT_TRUE(fgStatusNotable(s));
	EXPECT_EQ(describeFgStatus(with(FgLayout::Multi, 3, 3, FgSource::Carried)),
	          "detected 3x in bursts from another thread (carried over), using 3x");
	for (const FgLayout layout : { FgLayout::AsyncReflex, FgLayout::Multi })
	{
		s = with(layout, 2, 2);
		s.explicitN = true;
		EXPECT_EQ(describeFgStatus(s), "set 2x (presents from another thread, paced through Reflex only)");
		s = with(layout, 4, 2);
		s.explicitN = s.mismatch = true;
		EXPECT_EQ(describeFgStatus(s),
		          "set 4x, 2x seen at the layer (presents from another thread, paced through Reflex only)");
		// Not counted as a generator (yet): nothing about a multiplier that was never detected.
		EXPECT_EQ(describeFgStatus(with(layout, 1, 0)),
		          "presents from another thread, presents per game frame not counted yet, using 1x");
		EXPECT_EQ(describeFgStatus(with(layout, 1, 1)),
		          "presents from another thread, one present per game frame counted, using 1x");
		EXPECT_FALSE(fgStatusNotable(with(layout, 1, 1))) << "one present per game frame: the plain cap, nothing to say";
	}

	// The layout "generator on its own thread" set by hand says so, with and without a count.
	EXPECT_EQ(describeFgStatus(with(FgLayout::AsyncReflex, 2, 2, FgSource::User)),
	          "detected 2x (Reflex calls), layout set by hand, using 2x");
	EXPECT_EQ(describeFgStatus(with(FgLayout::AsyncReflex, 1, 0, FgSource::User)),
	          "generator on its own thread (set by hand), presents per game frame not counted yet, using 1x");
	s = with(FgLayout::AsyncReflex, 1, 1, FgSource::User);
	EXPECT_EQ(describeFgStatus(s),
	          "generator on its own thread (set by hand), one present per game frame counted, using 1x");
	EXPECT_TRUE(fgStatusNotable(s)) << "a layout set by hand decides where the cap may wait: always shown";
	EXPECT_EQ(describeFgShort(s), "") << "the overlay's cap line only names a multiplier";
	s = with(FgLayout::None, 1, 1, FgSource::User);
	EXPECT_EQ(describeFgStatus(s), "none detected, using 1x");
	EXPECT_TRUE(fgStatusNotable(s));

	// A presenter thread of a generator and no Reflex calls: found by its name, or set by hand.
	s = with(FgLayout::AsyncNoReflex, 1, 0, FgSource::Hint);
	EXPECT_EQ(describeFgStatus(s), "presenter thread of a frame generator, multiplier unknown");
	EXPECT_TRUE(fgStatusNotable(s));
	EXPECT_EQ(describeFgStatus(with(FgLayout::AsyncNoReflex, 1, 0, FgSource::User)),
	          "generator on its own thread (set by hand), no Reflex calls, multiplier unknown");
	EXPECT_EQ(describeFgStatus(with(FgLayout::AsyncNoReflex, 2, 2, FgSource::User)),
	          "generator on its own thread (set by hand), no Reflex calls, using 2x");
	s = with(FgLayout::AsyncNoReflex, 2, 0);
	s.explicitN = true;
	EXPECT_EQ(describeFgStatus(s), "set 2x (presenter thread, no Reflex)");
	s.notApplied = true;
	s.why = FgWhy::AsyncNoReflex;
	EXPECT_NE(fgNotAppliedReason(s).find("use the game's own limiter at cap / multiplier"), std::string::npos);

	// Nothing to tell from.
	EXPECT_EQ(describeFgStatus(with(FgLayout::Unknown, 1, 0)), "unknown (no Reflex calls), using 1x");
	EXPECT_FALSE(fgStatusNotable(with(FgLayout::Unknown, 1, 0)));
	s = with(FgLayout::Unknown, 2, 0);
	s.explicitN = true;
	EXPECT_EQ(describeFgStatus(s), "set 2x (layout unknown)");
	s.notApplied = true;
	EXPECT_EQ(fgNotAppliedReason(s), "no safe place to wait") << "no reason given: still a sentence";

	// What is appended.
	s = with(FgLayout::SyncBurst, 2, 2);
	s.earlyForcedLate = s.clamped = s.oscillating = true;
	EXPECT_EQ(describeFgStatus(s),
	          "detected 2x (Reflex calls), using 2x; front edge and predictive placement not possible, async used; "
	          "cap / multiplier below 1 fps, paced at 1 fps; count unstable");
}

TEST(Segment, CapControlSeqlock)
{
	SegmentGuard guard;
	std::string error;
	std::string name = uniqueName("capsl");
	guard.segment = Segment::create(name, testIdentity(), 64, {}, &error);
	ASSERT_TRUE(guard.segment) << error;
	Segment &seg = *guard.segment;

	// A write in progress (odd generation) is never read as settings.
	atomicStore(seg.header().cap.generation, 7u);
	CapControl out = {};
	EXPECT_FALSE(tryReadCapSettings(seg, &out));
	// ... and a writer that died holding the lock is overridden after 50 ms, leaving it even.
	CapControl w = {};
	w.mode = uint32_t(CapMode::Fixed);
	w.fpsMilli = 90000;
	const uint64_t t0 = monotonicNs();
	const uint32_t g = writeCapControl(seg, w);
	EXPECT_GE(monotonicNs() - t0, 50'000'000u);
	EXPECT_EQ(g % 2, 0u);
	EXPECT_EQ(g, 10u) << "taken over at 9, released at 10";
	ASSERT_TRUE(tryReadCapSettings(seg, &out));
	EXPECT_EQ(out.fpsMilli, 90000u);

	// Two writers and a reader at once: every snapshot is one writer's whole setting, never a mix.
	std::atomic<bool> stop{false};
	auto writer = [&](uint32_t mode, uint32_t fps, uint32_t placement, uint32_t flags, uint32_t fg) {
		// The layout follows the multiplier here, so a snapshot that mixes two writers shows in it too.
		CapControl c = {};
		c.mode = mode;
		c.fpsMilli = fps;
		c.placement = placement;
		c.flags = flags;
		c.fgMultiplier = fg;
		c.fgLayout = fg ? uint32_t(CapFgLayout::BelowSync) : uint32_t(CapFgLayout::Auto);
		while (!stop.load())
			writeCapControl(seg, c);
	};
	std::thread a(writer, uint32_t(CapMode::Fixed), 60000u, 0u, 0u, 2u);
	std::thread b(writer, uint32_t(CapMode::Auto), 200000u, 1u, uint32_t(kCapNoReflex), 0u);
	uint64_t consistent = 0, mixed = 0;
	const uint64_t until = monotonicNs() + 200'000'000;
	while (monotonicNs() < until)
	{
		CapControl c = {};
		if (!tryReadCapSettings(seg, &c))
			continue;
		consistent++;
		const bool isA = c.mode == uint32_t(CapMode::Fixed) && c.fpsMilli == 60000 && c.placement == 0 && c.flags == 0 &&
		                 c.fgMultiplier == 2 && c.fgLayout == uint32_t(CapFgLayout::BelowSync);
		const bool isB = c.mode == uint32_t(CapMode::Auto) && c.fpsMilli == 200000 && c.placement == 1 &&
		                 c.flags == uint32_t(kCapNoReflex) && c.fgMultiplier == 0 && c.fgLayout == 0;
		const bool isFirst = c.fpsMilli == 90000;
		if (!isA && !isB && !isFirst)
			mixed++;
		EXPECT_EQ(c.generation % 2, 0u);
	}
	stop = true;
	a.join();
	b.join();
	EXPECT_GT(consistent, 100u);
	EXPECT_EQ(mixed, 0u);
	EXPECT_EQ(atomicLoad(seg.header().cap.generation) % 2, 0u);
}

TEST(Segment, RejectsBadCapacityAndMissing)
{
	std::string error;
	EXPECT_FALSE(Segment::create(uniqueName("bad"), testIdentity(), 100, {}, &error));
	EXPECT_FALSE(Segment::open("pml-test.does-not-exist", &error));
	EXPECT_FALSE(error.empty());
}

TEST(Ring, PublishAndReadInOrder)
{
	SegmentGuard guard;
	std::string name = uniqueName("ring");
	guard.segment = Segment::create(name, testIdentity(), 64, {}, nullptr);
	ASSERT_TRUE(guard.segment);

	RingReader reader(*guard.segment, RingReader::Start::Newest);
	RingWriter writer(*guard.segment);
	for (uint64_t i = 1; i <= 10; i++)
		writer.publish(makeRecord(i));

	FrameRecord out[32];
	size_t n = reader.read(out, 32);
	ASSERT_EQ(n, 10u);
	for (size_t i = 0; i < n; i++)
	{
		EXPECT_EQ(out[i].frameIndex, i + 1);
		EXPECT_TRUE(recordIsConsistent(out[i]));
	}
	EXPECT_EQ(reader.lostRecords(), 0u);
	EXPECT_EQ(reader.read(out, 32), 0u);
}

TEST(Ring, OverwriteCountsLost)
{
	SegmentGuard guard;
	guard.segment = Segment::create(uniqueName("wrap"), testIdentity(), 16, {}, nullptr);
	ASSERT_TRUE(guard.segment);

	RingWriter writer(*guard.segment);
	for (uint64_t i = 1; i <= 100; i++)
		writer.publish(makeRecord(i));

	RingReader reader(*guard.segment, RingReader::Start::Oldest);
	FrameRecord out[64];
	size_t n = reader.read(out, 64);
	ASSERT_EQ(n, 16u);
	EXPECT_EQ(out[0].frameIndex, 85u);
	EXPECT_EQ(out[15].frameIndex, 100u);

	// A reader that started at the beginning and fell behind.
	RingReader late(*guard.segment, RingReader::Start::Newest);
	for (uint64_t i = 101; i <= 140; i++)
		writer.publish(makeRecord(i));
	n = late.read(out, 64);
	EXPECT_EQ(n, 16u);
	EXPECT_EQ(late.lostRecords(), 24u);
	EXPECT_EQ(out[0].frameIndex, 125u);
}

TEST(Ring, ConcurrentWriterReaderNeverTears)
{
	SegmentGuard guard;
	guard.segment = Segment::create(uniqueName("race"), testIdentity(), 256, {}, nullptr);
	ASSERT_TRUE(guard.segment);

	constexpr uint64_t kTotal = 400000;
	RingReader reader(*guard.segment, RingReader::Start::Newest);
	std::atomic<bool> done{false};

	std::thread producer([&] {
		RingWriter writer(*guard.segment);
		for (uint64_t i = 1; i <= kTotal; i++)
			writer.publish(makeRecord(i));
		done = true;
	});

	uint64_t received = 0, lastIndex = 0;
	bool consistent = true, ordered = true;
	FrameRecord out[64];
	for (;;)
	{
		bool finished = done.load();
		size_t n = reader.read(out, 64);
		for (size_t i = 0; i < n; i++)
		{
			consistent = consistent && recordIsConsistent(out[i]);
			ordered = ordered && out[i].frameIndex > lastIndex;
			lastIndex = out[i].frameIndex;
		}
		received += n;
		if (finished && n == 0)
			break;
	}
	producer.join();

	EXPECT_TRUE(consistent);
	EXPECT_TRUE(ordered);
	EXPECT_EQ(received + reader.lostRecords(), kTotal);
	EXPECT_EQ(lastIndex, kTotal);
}

TEST(Ring, CrossProcess)
{
	SegmentGuard guard;
	std::string name = uniqueName("xproc");
	guard.segment = Segment::create(name, testIdentity(), 1024, {}, nullptr);
	ASSERT_TRUE(guard.segment);

	pid_t child = ::fork();
	if (child == 0)
	{
		// Child: reader + control writer.
		auto seg = Segment::open(name, nullptr);
		if (!seg)
			::_exit(10);
		RingReader reader(*seg, RingReader::Start::Oldest);
		FrameRecord out[128];
		uint64_t got = 0;
		auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (got < 500 && std::chrono::steady_clock::now() < deadline)
		{
			size_t n = reader.read(out, 128);
			for (size_t i = 0; i < n; i++)
				if (!recordIsConsistent(out[i]) || out[i].frameIndex != got + i + 1)
					::_exit(11);
			got += n;
			if (n == 0)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		if (got != 500)
			::_exit(12);
		OverlayControl c = readOverlayControl(*seg);
		c.visible = 0;
		c.position = uint32_t(OverlayPosition::BottomLeft);
		writeOverlayControl(*seg, c);
		::_exit(0);
	}
	ASSERT_GT(child, 0);

	RingWriter writer(*guard.segment);
	for (uint64_t i = 1; i <= 500; i++)
		writer.publish(makeRecord(i));

	int status = 0;
	::waitpid(child, &status, 0);
	ASSERT_TRUE(WIFEXITED(status));
	EXPECT_EQ(WEXITSTATUS(status), 0);

	OverlayControl c = readOverlayControl(*guard.segment);
	EXPECT_EQ(c.generation, 2u);
	EXPECT_EQ(c.visible, 0u);
	EXPECT_EQ(c.position, uint32_t(OverlayPosition::BottomLeft));
}

TEST(Swapchains, PublishFindUpdateReuse)
{
	SegmentGuard guard;
	guard.segment = Segment::create(uniqueName("swap"), testIdentity(), 16, {}, nullptr);
	ASSERT_TRUE(guard.segment);
	Segment &seg = *guard.segment;

	SwapchainInfo info = {};
	info.serial = 1;
	info.handle = 0xabc;
	info.width = 2560;
	info.height = 1440;
	std::snprintf(info.engineName, sizeof(info.engineName), "DXVK");
	uint32_t slot = publishSwapchain(seg, info);
	ASSERT_EQ(slot, 0u);

	SwapchainInfo found = {};
	ASSERT_TRUE(findSwapchain(seg, 1, &found));
	EXPECT_EQ(found.width, 2560u);
	EXPECT_STREQ(found.engineName, "DXVK");
	EXPECT_FALSE(findSwapchain(seg, 2, &found));

	info.destroyedNs = monotonicNs();
	updateSwapchain(seg, slot, info);
	ASSERT_TRUE(readSwapchain(seg, slot, &found));
	EXPECT_EQ(found.destroyedNs, info.destroyedNs);

	// Fill the table; with nothing destroyed >= 10 s ago, the next publish fails.
	for (uint64_t s = 2; s <= kMaxSwapchains; s++)
	{
		SwapchainInfo more = {};
		more.serial = s;
		ASSERT_NE(publishSwapchain(seg, more), UINT32_MAX);
	}
	SwapchainInfo extra = {};
	extra.serial = 1000;
	EXPECT_EQ(publishSwapchain(seg, extra), UINT32_MAX);

	// Pretend slot 0 was destroyed long ago: it gets reused.
	info.destroyedNs = monotonicNs() - 20'000'000'000ull;
	updateSwapchain(seg, slot, info);
	EXPECT_EQ(publishSwapchain(seg, extra), slot);
	ASSERT_TRUE(findSwapchain(seg, 1000, &found));
	EXPECT_EQ(atomicLoad(seg.header().swapchainHighWater), kMaxSwapchains);
}

TEST(Discovery, ListsPidNamedSegments)
{
	// Create a segment the way the layer does (pid-based name) and make sure discovery and
	// staleness checks work on it.
	SegmentGuard guard;
	std::string name = segmentNameForPid(::getpid());
	guard.segment = Segment::create(name, testIdentity(), 16, {}, nullptr);
	ASSERT_TRUE(guard.segment);

	bool listed = false;
	for (const auto &entry : listSegments())
		if (entry.name == name && entry.pid == ::getpid())
			listed = true;
	EXPECT_TRUE(listed);
	EXPECT_FALSE(segmentIsStale(*guard.segment, monotonicNs()));

	setState(*guard.segment, SegmentState::Exited);
	EXPECT_TRUE(segmentIsStale(*guard.segment, monotonicNs()));
}

// ---- H1: a full /dev/shm fails create() instead of killing the producer with SIGBUS --------------

TEST(SegmentCreate, FullDevShmFailsInsteadOfSigbus)
{
	// Private user + mount namespace with a 1 MB tmpfs on /dev/shm; nothing outside the child changes.
	pid_t child = ::fork();
	ASSERT_GE(child, 0);
	if (child == 0)
	{
		uid_t uid = ::getuid();
		gid_t gid = ::getgid();
		if (::unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0)
			::_exit(77);
		auto writeFile = [](const char *path, const std::string &text) {
			int fd = ::open(path, O_WRONLY);
			if (fd < 0)
				return false;
			bool ok = ::write(fd, text.data(), text.size()) == ssize_t(text.size());
			::close(fd);
			return ok;
		};
		if (!writeFile("/proc/self/setgroups", "deny") ||
		    !writeFile("/proc/self/uid_map", "0 " + std::to_string(uid) + " 1") ||
		    !writeFile("/proc/self/gid_map", "0 " + std::to_string(gid) + " 1"))
			::_exit(77);
		if (::mount("tmpfs", "/dev/shm", "tmpfs", 0, "size=1m") != 0)
			::_exit(77);

		std::string error;
		auto segment = Segment::create("pml-test.enospc", testIdentity(), 8192, OverlayControl{}, &error);
		if (segment)
			::_exit(10);   // would have been a sparse file
		if (error.find("reserve") == std::string::npos)
			::_exit(11);
		if (std::filesystem::exists("/dev/shm/pml-test.enospc"))
			::_exit(12);   // the half-made file must be removed
		::_exit(0);
	}
	int status = 0;
	ASSERT_EQ(::waitpid(child, &status, 0), child);
	ASSERT_TRUE(WIFEXITED(status)) << "status " << status;
	if (WEXITSTATUS(status) == 77)
		GTEST_SKIP() << "cannot create a user + mount namespace here";
	EXPECT_EQ(WEXITSTATUS(status), 0);
}

// ---- M2: unlink / replacement are tracked by inode ---------------------------------------------

TEST(SegmentReplace, UnlinkOnlyRemovesTheSegmentItMapped)
{
	const std::string name = uniqueName("replace");
	std::string error;
	auto first = Segment::create(name, testIdentity(), 64, OverlayControl{}, &error);
	ASSERT_TRUE(first) << error;
	EXPECT_FALSE(first->replacedOnDisk());

	// The same name re-created (what a new process image with the same pid does).
	auto second = Segment::create(name, testIdentity(), 64, OverlayControl{}, &error);
	ASSERT_TRUE(second) << error;
	EXPECT_TRUE(first->replacedOnDisk());
	EXPECT_FALSE(second->replacedOnDisk());

	first->unlink();   // must not take the replacement's name away
	EXPECT_TRUE(std::filesystem::exists("/dev/shm/" + name));
	second->unlink();
	EXPECT_FALSE(std::filesystem::exists("/dev/shm/" + name));
	EXPECT_FALSE(second->replacedOnDisk());   // gone is not "replaced"
}

// ---- L6: a forked child never writes the parent's segment --------------------------------------

TEST(SegmentFork, ChildDoesNotWriteTheParentsRing)
{
	SegmentGuard guard;
	std::string error;
	guard.segment = Segment::create(uniqueName("fork"), testIdentity(), 64, OverlayControl{}, &error);
	ASSERT_TRUE(guard.segment) << error;
	RingWriter writer(*guard.segment);
	writer.publish(makeRecord(1));
	EXPECT_FALSE(guard.segment->inherited());

	pid_t child = ::fork();
	ASSERT_GE(child, 0);
	if (child == 0)
	{
		if (!guard.segment->inherited())
			::_exit(10);
		for (uint64_t i = 2; i < 40; ++i)
			writer.publish(makeRecord(i));
		SwapchainInfo info = {};
		info.serial = 9;
		if (publishSwapchain(*guard.segment, info) != UINT32_MAX)
			::_exit(11);
		setState(*guard.segment, SegmentState::Exited);
		touchHeartbeat(*guard.segment, 1);
		guard.segment->unlink();
		::_exit(0);
	}
	int status = 0;
	ASSERT_EQ(::waitpid(child, &status, 0), child);
	ASSERT_TRUE(WIFEXITED(status));
	EXPECT_EQ(WEXITSTATUS(status), 0);

	const SegmentHeader &h = guard.segment->header();
	EXPECT_EQ(atomicLoad(h.writeSeq), 1u);
	EXPECT_EQ(atomicLoad(h.state), uint32_t(SegmentState::Live));
	EXPECT_NE(atomicLoad(h.heartbeatNs), 1u);
	EXPECT_EQ(atomicLoad(h.swapchainHighWater), 0u);
	EXPECT_TRUE(std::filesystem::exists("/dev/shm/" + guard.segment->name()));
	writer.publish(makeRecord(2));   // the parent still can
	EXPECT_EQ(atomicLoad(h.writeSeq), 2u);
}

// ---- M5: records overwritten before a reader attached count as lost ---------------------------

TEST(RingReaderLost, OldestStartCountsRecordsOverwrittenBeforeAttach)
{
	SegmentGuard guard;
	std::string error;
	guard.segment = Segment::create(uniqueName("oldest"), testIdentity(), 8, OverlayControl{}, &error);
	ASSERT_TRUE(guard.segment) << error;
	RingWriter writer(*guard.segment);
	for (uint64_t i = 1; i <= 20; ++i)
		writer.publish(makeRecord(i));
	RingReader reader(*guard.segment, RingReader::Start::Oldest);
	EXPECT_EQ(reader.lostRecords(), 12u);
	FrameRecord out[16];
	EXPECT_EQ(reader.read(out, 16), 8u);
	EXPECT_EQ(reader.lostRecords(), 12u);

	RingReader newest(*guard.segment, RingReader::Start::Newest);
	EXPECT_EQ(newest.lostRecords(), 0u);   // history before a "from now" attach is not a loss
}

// ---- M1 / K3: leftovers that cannot be opened ---------------------------------------------------

namespace {

pid_t deadPid()
{
	pid_t child = ::fork();
	if (child == 0)
		::_exit(0);
	int st = 0;
	::waitpid(child, &st, 0);
	return child;
}

// A /dev/shm file as the layer leaves it when killed between shm_open and publishing the magic.
std::string makeHalfCreated(pid_t pid, size_t bytes, int ageSeconds)
{
	std::string name = segmentNameForPid(pid);
	int fd = ::shm_open(("/" + name).c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
	EXPECT_GE(fd, 0);
	if (fd >= 0)
	{
		EXPECT_EQ(::ftruncate(fd, off_t(bytes)), 0);
		::close(fd);
		timeval tv[2];
		tv[0].tv_sec = tv[1].tv_sec = ::time(nullptr) - ageSeconds;
		tv[0].tv_usec = tv[1].tv_usec = 0;
		::utimes(("/dev/shm/" + name).c_str(), tv);
	}
	return name;
}

} // namespace

TEST(SegmentOpen, FailureReasons)
{
	OpenFailure why = OpenFailure::None;
	std::string error;
	EXPECT_FALSE(Segment::open("presentmon-linux.2999998", &error, &why));
	EXPECT_EQ(why, OpenFailure::Missing);

	pid_t pid = deadPid();
	std::string name = makeHalfCreated(pid, 100, 60);
	EXPECT_FALSE(Segment::open(name, &error, &why));
	EXPECT_EQ(why, OpenFailure::TooSmall);
	::shm_unlink(("/" + name).c_str());

	name = makeHalfCreated(pid, segmentSize(64), 60);
	EXPECT_FALSE(Segment::open(name, &error, &why));
	EXPECT_EQ(why, OpenFailure::Initializing);
	::shm_unlink(("/" + name).c_str());

	std::string live = uniqueName("reason");
	SegmentGuard guard;
	guard.segment = Segment::create(live, testIdentity(), 64, OverlayControl{}, &error);
	ASSERT_TRUE(guard.segment) << error;
	why = OpenFailure::TooSmall;
	EXPECT_TRUE(Segment::open(live, &error, &why));
	EXPECT_EQ(why, OpenFailure::None);
}

TEST(SegmentCleanup, AbandonedHalfCreatedFilesAreRecognised)
{
	pid_t pid = deadPid();
	// Old file of a dead pid: abandoned. Fresh one: not yet (the grace period).
	std::string old = makeHalfCreated(pid, segmentSize(64), 60);
	EXPECT_TRUE(segmentFileAbandoned(old));
	::shm_unlink(("/" + old).c_str());
	std::string fresh = makeHalfCreated(pid, segmentSize(64), 0);
	EXPECT_FALSE(segmentFileAbandoned(fresh));
	EXPECT_TRUE(segmentFileAbandoned(fresh, 0));
	EXPECT_FALSE(removeAbandonedSegmentFile(fresh));
	EXPECT_TRUE(std::filesystem::exists("/dev/shm/" + fresh));
	EXPECT_TRUE(removeAbandonedSegmentFile(fresh, 0));
	EXPECT_FALSE(std::filesystem::exists("/dev/shm/" + fresh));

	// The pid is alive (this process): never abandoned, however old.
	std::string mine = makeHalfCreated(::getpid(), segmentSize(64), 600);
	EXPECT_FALSE(segmentFileAbandoned(mine));
	::shm_unlink(("/" + mine).c_str());

	EXPECT_FALSE(segmentFileAbandoned("not-ours.123"));
	EXPECT_FALSE(segmentFileAbandoned("presentmon-linux.2999997"));   // missing
}

// ---- M3: a new segment clears out the leftovers of dead processes ------------------------------

TEST(SegmentCleanup, CreateRemovesDeadLeftoversButNotLiveOrFreshOnes)
{
	pid_t deadA = deadPid();
	std::string error;

	// 1: a complete segment of a dead pid whose heartbeat is long gone
	ProcessIdentity id = testIdentity();
	id.pid = deadA;
	id.processStartTicks = 12345;
	std::string staleName = segmentNameForPid(deadA);
	auto stale = Segment::create(staleName, id, 64, OverlayControl{}, &error);
	ASSERT_TRUE(stale) << error;
	touchHeartbeat(*stale, 1);

	// 2: a half-created file of another dead pid (old)
	pid_t deadB = deadPid();
	while (deadB == deadA)
		deadB = deadPid();
	std::string halfOld = makeHalfCreated(deadB, segmentSize(64), 60);

	// 3: a segment of a dead pid with a fresh heartbeat: kept for now
	pid_t deadC = deadPid();
	while (deadC == deadA || deadC == deadB)
		deadC = deadPid();
	ProcessIdentity idC = testIdentity();
	idC.pid = deadC;
	idC.processStartTicks = 12345;
	auto recent = Segment::create(segmentNameForPid(deadC), idC, 64, OverlayControl{}, &error);
	ASSERT_TRUE(recent) << error;
	touchHeartbeat(*recent, monotonicNs());

	// 4: a live one (this process)
	auto live = Segment::create(segmentNameForPid(::getpid()), currentProcessIdentity(), 64, OverlayControl{}, &error);
	ASSERT_TRUE(live) << error;

	// The creation of any new segment reaps (1) and (2) only; (1) may already be gone from the creates above.
	auto trigger = Segment::create(uniqueName("trigger"), testIdentity(), 64, OverlayControl{}, &error);
	ASSERT_TRUE(trigger) << error;
	removeDeadSegments(trigger->name());   // explicit call: same effect
	EXPECT_FALSE(std::filesystem::exists("/dev/shm/" + staleName));
	EXPECT_FALSE(std::filesystem::exists("/dev/shm/" + halfOld));
	EXPECT_TRUE(std::filesystem::exists("/dev/shm/" + segmentNameForPid(deadC)));
	EXPECT_TRUE(std::filesystem::exists("/dev/shm/" + segmentNameForPid(::getpid())));

	recent->unlink();
	live->unlink();
	trigger->unlink();
	::shm_unlink(("/" + halfOld).c_str());
}

TEST(SegmentCleanup, CreateReapsOnItsOwn)
{
	pid_t dead = deadPid();
	// Older than create()'s reaping age (kCreateReapAfterNs, 5 minutes).
	std::string name = makeHalfCreated(dead, segmentSize(64), 600);
	ASSERT_TRUE(std::filesystem::exists("/dev/shm/" + name));
	std::string error;
	auto trigger = Segment::create(segmentNameForPid(::getpid()), currentProcessIdentity(), 64, OverlayControl{}, &error);
	ASSERT_TRUE(trigger) << error;
	EXPECT_FALSE(std::filesystem::exists("/dev/shm/" + name)) << "create() should have removed the abandoned file";
	trigger->unlink();
}

// NF8: pids are per pid namespace, so a live game in another namespace looks dead from here. create(),
// which runs in every layer-enabled process, only takes segments silent for kCreateReapAfterNs; the
// collector's own rule (kStaleAfterNs) is shorter.
TEST(SegmentCleanup, CreateKeepsRecentlySilentSegmentsOfInvisibleProcesses)
{
	pid_t invisible = deadPid();
	ProcessIdentity id = testIdentity();
	id.pid = invisible;
	id.processStartTicks = 12345;
	std::string error;
	const std::string name = segmentNameForPid(invisible);
	auto other = Segment::create(name, id, 64, OverlayControl{}, &error);
	ASSERT_TRUE(other) << error;
	touchHeartbeat(*other, monotonicNs() - 60 * 1'000'000'000ull);   // silent for a minute (a loading screen)

	auto trigger = Segment::create(uniqueName("trigger"), testIdentity(), 64, OverlayControl{}, &error);
	ASSERT_TRUE(trigger) << error;
	EXPECT_TRUE(std::filesystem::exists("/dev/shm/" + name)) << "create() reaped a segment silent for only a minute";
	removeDeadSegments(trigger->name());   // the collector's age
	EXPECT_FALSE(std::filesystem::exists("/dev/shm/" + name));
	trigger->unlink();
}

// M3: a dead process's segment from another protocol version is removed like a half-created one; a live
// process's is kept.
TEST(SegmentCleanup, OtherVersionLeftoversOfDeadProcessesAreRemoved)
{
	auto makeOtherVersion = [](pid_t pid, int ageSeconds) {
		std::string error;
		const std::string name = segmentNameForPid(pid);
		ProcessIdentity id = testIdentity();
		id.pid = pid;
		auto seg = Segment::create(name, id, 64, OverlayControl{}, &error);
		EXPECT_TRUE(seg) << error;
		if (seg)
			seg->header().version = kProtocolVersion + 1000;   // as an older or newer layer would have it
		seg.reset();
		timeval tv[2];
		tv[0].tv_sec = tv[1].tv_sec = ::time(nullptr) - ageSeconds;
		tv[0].tv_usec = tv[1].tv_usec = 0;
		::utimes(("/dev/shm/" + name).c_str(), tv);
		return name;
	};
	const std::string dead = makeOtherVersion(deadPid(), 60);
	OpenFailure why = OpenFailure::None;
	EXPECT_FALSE(Segment::open(dead, nullptr, &why));
	EXPECT_EQ(why, OpenFailure::Incompatible);
	EXPECT_TRUE(leftoverFailure(why));
	const std::string live = makeOtherVersion(::getpid(), 600);

	EXPECT_GE(removeDeadSegments(), 1u);
	EXPECT_FALSE(std::filesystem::exists("/dev/shm/" + dead));
	EXPECT_TRUE(std::filesystem::exists("/dev/shm/" + live)) << "the process is alive: its segment stays";
	::shm_unlink(("/" + live).c_str());
}

// NF4: dead leftovers that filled /dev/shm are removed before the new segment's pages are reserved.
TEST(SegmentCreate, DevShmFullOfDeadLeftoversHealsItself)
{
	// Private user + mount namespace with a 6 MB tmpfs on /dev/shm; nothing outside the child changes.
	pid_t child = ::fork();
	ASSERT_GE(child, 0);
	if (child == 0)
	{
		uid_t uid = ::getuid();
		gid_t gid = ::getgid();
		if (::unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0)
			::_exit(77);
		auto writeFile = [](const char *path, const std::string &text) {
			int fd = ::open(path, O_WRONLY);
			if (fd < 0)
				return false;
			bool ok = ::write(fd, text.data(), text.size()) == ssize_t(text.size());
			::close(fd);
			return ok;
		};
		if (!writeFile("/proc/self/setgroups", "deny") ||
		    !writeFile("/proc/self/uid_map", "0 " + std::to_string(uid) + " 1") ||
		    !writeFile("/proc/self/gid_map", "0 " + std::to_string(gid) + " 1"))
			::_exit(77);
		if (::mount("tmpfs", "/dev/shm", "tmpfs", 0, "size=6m") != 0)
			::_exit(77);

		const uint32_t capacity = 8192;   // about 2.7 MB per segment: two fill most of the 6 MB
		std::string error;
		std::vector<std::unique_ptr<Segment>> leftovers;
		for (int k = 0; k < 2; ++k)
		{
			pid_t dead = deadPid();
			ProcessIdentity id = testIdentity();
			id.pid = dead;
			id.processStartTicks = 12345;
			// Fresh heartbeats while the second one is created, or that create() would already reap the first.
			auto seg = Segment::create(segmentNameForPid(dead), id, capacity, OverlayControl{}, &error);
			if (!seg)
				::_exit(20 + k);
			leftovers.push_back(std::move(seg));
		}
		for (auto &seg : leftovers)
			touchHeartbeat(*seg, 1);   // both crashed long ago
		leftovers.clear();   // unmapped (not unlinked): the pages stay allocated until someone removes the files
		if (listSegments().size() != 2)
			::_exit(29);
		auto fresh = Segment::create("pml-test.after-crashes", testIdentity(), capacity, OverlayControl{}, &error);
		if (!fresh)
			::_exit(30);   // "cannot reserve ... No space left on device": nobody reaped first
		if (listSegments().size() != 0)
			::_exit(31);   // both leftovers are gone (the new name is not a presentmon-linux.<pid> one)
		fresh.reset();
		::shm_unlink("/pml-test.after-crashes");

		// Crashed less than 5 minutes ago, silent for more than 10 s: create() takes them only when /dev/shm is full.
		for (int k = 0; k < 2; ++k)
		{
			pid_t dead = deadPid();
			ProcessIdentity id = testIdentity();
			id.pid = dead;
			id.processStartTicks = 12345;
			auto seg = Segment::create(segmentNameForPid(dead), id, capacity, OverlayControl{}, &error);
			if (!seg)
				::_exit(40 + k);
			leftovers.push_back(std::move(seg));
		}
		for (auto &seg : leftovers)
			touchHeartbeat(*seg, monotonicNs() - 60 * 1'000'000'000ull);
		leftovers.clear();
		auto again = Segment::create("pml-test.after-crash-loop", testIdentity(), capacity, OverlayControl{}, &error);
		if (!again)
			::_exit(50);   // full of young leftovers: the ENOSPC retry with the 10 s age did not happen
		::_exit(0);
	}
	int status = 0;
	ASSERT_EQ(::waitpid(child, &status, 0), child);
	ASSERT_TRUE(WIFEXITED(status)) << "status " << status;
	if (WEXITSTATUS(status) == 77)
		GTEST_SKIP() << "cannot create a user + mount namespace here";
	EXPECT_EQ(WEXITSTATUS(status), 0) << "2x/4x: leftover not created, 29: a leftover was reaped too early, "
	                                     "30: create failed, 31: leftovers remain, 50: no retry on a full /dev/shm";
}

// ---- L5: header strings are read with a bound ---------------------------------------------------

TEST(HeaderString, StopsAtTheFieldSize)
{
	char field[8];
	std::memset(field, 'A', sizeof(field));
	EXPECT_EQ(headerString(field), std::string(8, 'A'));
	field[3] = '\0';
	EXPECT_EQ(headerString(field), "AAA");
	field[0] = '\0';
	EXPECT_EQ(headerString(field), "");
}

// ---- overlay panel lists ---------------------------------------------------------------------------

namespace {

uint32_t parsed(const char *text, uint32_t current = 0)
{
	uint32_t panels = 0xdead;
	std::string error;
	EXPECT_TRUE(parseOverlayPanels(text, current, &panels, &error)) << text << ": " << error;
	return panels;
}

} // namespace

TEST(OverlayPanels, PlainListsReplaceAndSignsChange)
{
	EXPECT_EQ(parsed("fps,graph"), uint32_t(kPanelFps | kPanelFrameTimeGraph));
	EXPECT_EQ(parsed(" FPS , Gpu "), uint32_t(kPanelFps | kPanelGpuHw));
	EXPECT_EQ(parsed("gpu-time"), uint32_t(kPanelGpu)) << "the GPU's share of the frame, not the sensors";
	EXPECT_EQ(parsed("+gpu"), kDefaultPanels | kPanelGpuHw) << "no set yet: the default one";
	EXPECT_EQ(parsed("+gpu", kPanelFps), uint32_t(kPanelFps | kPanelGpuHw));
	EXPECT_EQ(parsed("-vrr,+ram"), (kDefaultPanels & ~kPanelVrr) | kPanelRam);
	EXPECT_EQ(parsed("default,-swapchain", kPanelRam), kDefaultPanels & ~kPanelSwapchain) << "a plain name first: replaces";
	EXPECT_EQ(parsed("hw"), kHardwarePanels);
	EXPECT_EQ(parsed("all"), kAllPanels);
	// The default set is stored as 0, so that a layer with a newer default shows its own.
	EXPECT_EQ(parsed("default"), 0u);
	EXPECT_EQ(parsed("-gpu,-cpu,-ram", kAllPanels), 0u);
	// The removed score's bit does not come back out of an old control block.
	EXPECT_EQ(parsed("+gpu", kPanelFps | 1u << 9), uint32_t(kPanelFps | kPanelGpuHw));
}

TEST(OverlayPanels, RejectsWhatItCannotShow)
{
	uint32_t panels = 7;
	std::string error;
	for (const char *bad : {"", "fps,", "vram", "+", "fps gpu", "-default", "-all", "0x3"})
		EXPECT_FALSE(parseOverlayPanels(bad, 0, &panels, &error)) << bad;
	EXPECT_EQ(panels, 7u) << "untouched";
	EXPECT_FALSE(parseOverlayPanels("-fps", kPanelFps, &panels, nullptr));
}

TEST(OverlayPanels, DescriptionReadsBack)
{
	EXPECT_EQ(describeOverlayPanels(0), "default");
	EXPECT_EQ(describeOverlayPanels(kDefaultPanels), "default");
	EXPECT_EQ(describeOverlayPanels(kDefaultPanels | kPanelGpuHw | kPanelRam), "default,+gpu,+ram");
	EXPECT_EQ(describeOverlayPanels(kPanelFps | kPanelCpuHw), "fps,cpu");
	for (uint32_t set = 1; set < 1u << 13; set++)
	{
		if (set & ~kAllPanels)
			continue;
		uint32_t back = 0;
		std::string error;
		ASSERT_TRUE(parseOverlayPanels(describeOverlayPanels(set), kPanelCap, &back, &error)) << set << error;
		ASSERT_EQ(back ? back : kDefaultPanels, set) << describeOverlayPanels(set);
	}
}
