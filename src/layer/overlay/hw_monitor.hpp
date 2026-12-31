// SPDX-License-Identifier: MIT
// Hardware readings for the overlay's GPU, CPU and RAM panels: usage, clocks, temperatures, power, memory.
//
// Where they come from (all of it readable by a normal user, nothing is ever written):
//   NVIDIA   NVML (libnvidia-ml.so.1, opened with dlopen when it is first needed)
//   AMD      the amdgpu driver's files under /sys/bus/pci/devices/<address>/ and its hwmon directory
//   CPU      /proc/stat, cpufreq's scaling_cur_freq, the CPU's hwmon temperature
//   RAM      /proc/meminfo, and the modules' speed from udev's database (it read the DMI table, which is root's)
// What a machine does not offer is NA. Intel GPUs are not read yet.
//
// Reading can block (a driver call may take milliseconds), so it never happens in a present: HwMonitor reads on a
// thread of its own, twice a second, and only while a hardware panel was drawn in the last two seconds.
#pragma once

#include "stats.hpp"

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace pml::layer::overlay {

// The GPU the game renders on.
struct GpuId
{
	uint32_t vendorId = 0;   // PCI vendor and device, from VkPhysicalDeviceProperties
	uint32_t deviceId = 0;
	bool hasAddress = false; // VK_EXT_pci_bus_info told the address below
	uint32_t domain = 0, bus = 0, device = 0, function = 0;

	std::string address() const;   // "0000:01:00.0"
	bool operator==(const GpuId &) const = default;
};

inline constexpr uint32_t kVendorNvidia = 0x10de;
inline constexpr uint32_t kVendorAmd = 0x1002;

struct HwReading
{
	double gpuUsagePct = kNA;
	double gpuClockMhz = kNA;
	double gpuTempC = kNA;
	double gpuPowerW = kNA;
	double vramUsedBytes = kNA;
	double vramTotalBytes = kNA;
	double vramClockMhz = kNA;    // as the driver's own tools print it (nvidia-smi, pp_dpm_mclk)
	double cpuUsagePct = kNA;     // of all cores together
	double cpuBusiestPct = kNA;   // the busiest core: a game limited by one thread shows here, not in the total
	double cpuClockMhz = kNA;     // the fastest core's
	double cpuTempC = kNA;
	double ramUsedBytes = kNA;    // MemTotal - MemAvailable: what programs cannot get without swapping
	double ramTotalBytes = kNA;
	double ramSpeedMts = kNA;     // configured speed in MT/s ("DDR5-6000")
	double readUs = kNA;          // how long this reading took (on the monitor's thread)
};

// The readers, each for one source. `root` goes in front of every path (tests point it at a made-up tree).
class CpuReader
{
public:
	explicit CpuReader(std::string root = {}) : root_(std::move(root)) {}
	// Usage is the time between two calls: NA after the first one.
	void read(HwReading *r);

private:
	struct Times
	{
		uint64_t busy = 0, total = 0;
		bool valid = false;
	};
	void findTemperature();

	std::string root_;
	std::vector<Times> last_;   // [0] all cores, [n + 1] cpu n
	std::string tempPath_;
	bool tempSearched_ = false;
};

class RamReader
{
public:
	explicit RamReader(std::string root = {}) : root_(std::move(root)) {}
	void read(HwReading *r);

private:
	std::string root_;
	double speedMts_ = kNA;
	bool speedSearched_ = false;
};

class GpuReader
{
public:
	virtual ~GpuReader() = default;
	virtual void read(HwReading *r) = 0;
	// The reader for this GPU; null when there is none (Intel, or the driver's interface is missing).
	static std::unique_ptr<GpuReader> create(const GpuId &id, const std::string &root = {});
};

// One token per value ("gpu_usage_pct=97 gpu_mhz=2805 ..."), NA where it is not known. For the debug log and tests.
std::string hwSummary(const HwReading &r);

class HwMonitor
{
public:
	static HwMonitor &get();
	// fork() child: the thread does not exist there and the lock may be held. The parent's monitor is leaked.
	static void childAfterFork();

	// The latest reading. Keeps the thread reading `panels` (OverlayPanel bits) of `gpu` for the next two seconds.
	// A short lock: call it a few times per second, not per present.
	HwReading poll(uint32_t panels, const GpuId &gpu, uint64_t nowNs);

private:
	void run();

	std::mutex mutex_;
	std::condition_variable wake_;
	bool started_ = false;
	bool parked_ = false;     // the thread waits for the next poll()
	uint32_t panels_ = 0;
	GpuId gpu_;
	uint64_t wantedUntilNs_ = 0;
	HwReading latest_;
};

} // namespace pml::layer::overlay
