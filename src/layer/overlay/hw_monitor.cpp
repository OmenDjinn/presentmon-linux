// SPDX-License-Identifier: MIT
#include "hw_monitor.hpp"

#include <pml/clock.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <new>
#include <pthread.h>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unistd.h>

namespace pml::layer::overlay {

namespace {

constexpr auto kReadEvery = std::chrono::milliseconds(500);
constexpr auto kFirstInterval = std::chrono::milliseconds(120);   // CPU usage needs two readings: show it soon
constexpr uint64_t kWantedNs = 2'000'000'000;

// ---------------------------------------------------------------------------------------
// Small files
// ---------------------------------------------------------------------------------------

bool readFile(const std::string &path, std::string *out, size_t limit = 256 * 1024)
{
	out->clear();
	const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	char buf[4096];
	bool ok = true;
	while (out->size() < limit)
	{
		const ssize_t n = ::read(fd, buf, sizeof(buf));
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0)
			ok = false;   // amdgpu answers EBUSY / EINVAL for a sensor this GPU does not have
		if (n <= 0)
			break;
		out->append(buf, size_t(n));
	}
	::close(fd);
	return ok && !out->empty();
}

std::string readLine(const std::string &path)
{
	std::string s;
	if (!readFile(path, &s, 4096))
		return {};
	return s.substr(0, s.find('\n'));
}

// The number at the start of a file, times `scale`; NA when there is none.
double readNumber(const std::string &path, double scale = 1.0)
{
	const std::string s = readLine(path);
	char *end = nullptr;
	const double v = std::strtod(s.c_str(), &end);
	return end == s.c_str() ? kNA : v * scale;
}

std::vector<std::string> listDir(const std::string &path)
{
	std::vector<std::string> names;
	if (DIR *d = ::opendir(path.c_str()))
	{
		while (const dirent *e = ::readdir(d))
			if (e->d_name[0] != '.')
				names.emplace_back(e->d_name);
		::closedir(d);
	}
	std::sort(names.begin(), names.end());
	return names;
}

// ---------------------------------------------------------------------------------------
// AMD: amdgpu's sysfs files
// ---------------------------------------------------------------------------------------

class AmdReader final : public GpuReader
{
public:
	explicit AmdReader(std::string device) : device_(std::move(device))
	{
		for (const std::string &h : listDir(device_ + "/hwmon"))
		{
			const std::string dir = device_ + "/hwmon/" + h;
			if (readLine(dir + "/name") != "amdgpu")
				continue;
			hwmon_ = dir;
			// sclk is the shader (core) clock, mclk the memory clock. They have been freq1 and freq2 since the files
			// exist; the labels are what the driver promises.
			for (const char *n : {"1", "2"})
			{
				const std::string label = readLine(dir + "/freq" + n + "_label");
				if (label == "sclk")
					coreClock_ = dir + "/freq" + n + "_input";
				else if (label == "mclk")
					memClock_ = dir + "/freq" + n + "_input";
			}
			break;
		}
	}

	void read(HwReading *r) override
	{
		r->gpuUsagePct = readNumber(device_ + "/gpu_busy_percent");
		r->vramUsedBytes = readNumber(device_ + "/mem_info_vram_used");
		r->vramTotalBytes = readNumber(device_ + "/mem_info_vram_total");
		if (hwmon_.empty())
			return;
		if (!coreClock_.empty())
			r->gpuClockMhz = readNumber(coreClock_, 1e-6);
		if (!memClock_.empty())
			r->vramClockMhz = readNumber(memClock_, 1e-6);
		r->gpuTempC = readNumber(hwmon_ + "/temp1_input", 1e-3);   // "edge", the one tools call the GPU temperature
		r->gpuPowerW = readNumber(hwmon_ + "/power1_average", 1e-6);
		if (isNA(r->gpuPowerW))
			r->gpuPowerW = readNumber(hwmon_ + "/power1_input", 1e-6);   // newer GPUs only have the current draw
	}

private:
	std::string device_, hwmon_, coreClock_, memClock_;
};

// ---------------------------------------------------------------------------------------
// NVIDIA: NVML
// ---------------------------------------------------------------------------------------

// NVML's C interface, declared here because the headers are not part of the driver. The names and layouts are fixed by
// its ABI promise (nvml.h, "NVML API versioning support").
using NvmlDevice = void *;
struct NvmlUtilization
{
	unsigned int gpu, memory;   // percent of the last sample period (1/6 to 1 s)
};
struct NvmlMemory
{
	unsigned long long total, free, used;
};
struct NvmlMemoryV2
{
	unsigned int version;
	unsigned long long total, reserved, free, used;
};
constexpr unsigned int kNvmlMemoryV2 = unsigned(sizeof(NvmlMemoryV2)) | (2u << 24);
constexpr int kNvmlSuccess = 0;
constexpr int kNvmlClockGraphics = 0, kNvmlClockMem = 2;
constexpr int kNvmlTemperatureGpu = 0;

struct Nvml
{
	int (*Init)() = nullptr;
	int (*HandleByPciBusId)(const char *, NvmlDevice *) = nullptr;
	int (*Utilization)(NvmlDevice, NvmlUtilization *) = nullptr;
	int (*ClockInfo)(NvmlDevice, int, unsigned int *) = nullptr;
	int (*Temperature)(NvmlDevice, int, unsigned int *) = nullptr;
	int (*PowerUsage)(NvmlDevice, unsigned int *) = nullptr;
	int (*MemoryInfo)(NvmlDevice, NvmlMemory *) = nullptr;
	int (*MemoryInfoV2)(NvmlDevice, NvmlMemoryV2 *) = nullptr;

	// Loaded once and never unloaded: the game may use NVML itself.
	bool load()
	{
		void *lib = ::dlopen("libnvidia-ml.so.1", RTLD_LAZY | RTLD_LOCAL);
		if (!lib)
			return false;
		auto get = [&](auto &f, const char *name) {
			f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(::dlsym(lib, name));
			return f != nullptr;
		};
		if (!get(Init, "nvmlInit_v2") || !get(HandleByPciBusId, "nvmlDeviceGetHandleByPciBusId_v2"))
			return false;
		get(Utilization, "nvmlDeviceGetUtilizationRates");
		get(ClockInfo, "nvmlDeviceGetClockInfo");
		get(Temperature, "nvmlDeviceGetTemperature");
		get(PowerUsage, "nvmlDeviceGetPowerUsage");
		get(MemoryInfo, "nvmlDeviceGetMemoryInfo");
		get(MemoryInfoV2, "nvmlDeviceGetMemoryInfo_v2");
		return Init() == kNvmlSuccess;
	}
};

class NvidiaReader final : public GpuReader
{
public:
	bool open(const std::string &address)
	{
		return nvml_.load() && nvml_.HandleByPciBusId(address.c_str(), &device_) == kNvmlSuccess;
	}

	void read(HwReading *r) override
	{
		NvmlUtilization u = {};
		if (nvml_.Utilization && nvml_.Utilization(device_, &u) == kNvmlSuccess)
			r->gpuUsagePct = u.gpu;
		unsigned int v = 0;
		if (nvml_.ClockInfo && nvml_.ClockInfo(device_, kNvmlClockGraphics, &v) == kNvmlSuccess)
			r->gpuClockMhz = v;
		if (nvml_.ClockInfo && nvml_.ClockInfo(device_, kNvmlClockMem, &v) == kNvmlSuccess)
			r->vramClockMhz = v;
		if (nvml_.Temperature && nvml_.Temperature(device_, kNvmlTemperatureGpu, &v) == kNvmlSuccess)
			r->gpuTempC = v;
		if (nvml_.PowerUsage && nvml_.PowerUsage(device_, &v) == kNvmlSuccess)
			r->gpuPowerW = double(v) * 1e-3;
		// Version 2 leaves the driver's own reserve out of "used", as nvidia-smi does; version 1 counts it in.
		NvmlMemoryV2 m2 = {};
		m2.version = kNvmlMemoryV2;
		NvmlMemory m1 = {};
		if (nvml_.MemoryInfoV2 && nvml_.MemoryInfoV2(device_, &m2) == kNvmlSuccess)
		{
			r->vramUsedBytes = double(m2.used);
			r->vramTotalBytes = double(m2.total);
		}
		else if (nvml_.MemoryInfo && nvml_.MemoryInfo(device_, &m1) == kNvmlSuccess)
		{
			r->vramUsedBytes = double(m1.used);
			r->vramTotalBytes = double(m1.total);
		}
	}

private:
	Nvml nvml_;
	NvmlDevice device_ = nullptr;
};

// The PCI address of the only GPU with this vendor and device id; empty when there is none or more than one.
std::string findAddress(const GpuId &id, const std::string &root)
{
	const std::string base = root + "/sys/bus/pci/devices";
	std::string found;
	for (const std::string &name : listDir(base))
	{
		const std::string dir = base + "/" + name;
		if (std::strtoul(readLine(dir + "/vendor").c_str(), nullptr, 16) != id.vendorId ||
		    std::strtoul(readLine(dir + "/device").c_str(), nullptr, 16) != id.deviceId)
			continue;
		if (!found.empty())
			return {};
		found = name;
	}
	return found;
}

} // namespace

std::string GpuId::address() const
{
	char buf[32];
	std::snprintf(buf, sizeof(buf), "%04x:%02x:%02x.%x", domain, bus, device, function);
	return buf;
}

std::unique_ptr<GpuReader> GpuReader::create(const GpuId &id, const std::string &root)
{
	if (id.vendorId != kVendorNvidia && id.vendorId != kVendorAmd)
		return nullptr;
	const std::string address = id.hasAddress ? id.address() : findAddress(id, root);
	if (address.empty())
		return nullptr;
	if (id.vendorId == kVendorAmd)
	{
		const std::string dir = root + "/sys/bus/pci/devices/" + address;
		if (::access(dir.c_str(), R_OK) != 0)
			return nullptr;
		return std::make_unique<AmdReader>(dir);
	}
	auto nvidia = std::make_unique<NvidiaReader>();
	if (!nvidia->open(address))
		return nullptr;
	return nvidia;
}

// ---------------------------------------------------------------------------------------
// CPU
// ---------------------------------------------------------------------------------------

void CpuReader::findTemperature()
{
	tempSearched_ = true;
	// The sensor drivers of a CPU package and the label that is its temperature, best first. On AMD, Tctl can carry an
	// offset for the fan curve; Tdie is the real one where both exist.
	static constexpr struct
	{
		const char *driver;
		const char *label;   // null: temp1, whatever its label
	} kSensors[] = {
		{"coretemp", "Package id 0"}, {"zenpower", "Tdie"}, {"zenpower", "Tctl"},   {"k10temp", "Tdie"},
		{"k10temp", "Tctl"},          {"coretemp", nullptr}, {"k10temp", nullptr}, {"cpu_thermal", nullptr},
	};
	const std::string base = root_ + "/sys/class/hwmon";
	struct Dir
	{
		std::string path, name;
	};
	std::vector<Dir> dirs;
	for (const std::string &h : listDir(base))
		dirs.push_back({base + "/" + h, readLine(base + "/" + h + "/name")});
	for (const auto &want : kSensors)
		for (const Dir &d : dirs)
		{
			if (d.name != want.driver)
				continue;
			for (int i = 1; i <= (want.label ? 8 : 1); i++)
			{
				const std::string stem = d.path + "/temp" + std::to_string(i);
				if (want.label && readLine(stem + "_label") != want.label)
					continue;
				if (isNA(readNumber(stem + "_input")))
					continue;
				tempPath_ = stem + "_input";
				return;
			}
		}
}

void CpuReader::read(HwReading *r)
{
	std::string text;
	std::vector<Times> now;
	// The cpu lines come first; the rest of the file (a counter per interrupt) is long and not needed.
	if (readFile(root_ + "/proc/stat", &text, 64 * 1024))
	{
		size_t pos = 0;
		while (pos < text.size() && text.compare(pos, 3, "cpu") == 0)
		{
			const size_t end = std::min(text.find('\n', pos), text.size());
			const std::string line = text.substr(pos + 3, end - pos - 3);
			pos = end + 1;
			const char *p = line.c_str();
			size_t index = 0;
			char *next = nullptr;
			if (*p != ' ')
			{
				index = std::strtoul(p, &next, 10) + 1;
				p = next;
			}
			// user nice system idle iowait irq softirq steal (guest time is already part of user and nice)
			uint64_t v[8] = {};
			for (uint64_t &x : v)
			{
				x = std::strtoull(p, &next, 10);
				if (next == p)
					break;
				p = next;
			}
			if (index > 4096)
				break;
			if (now.size() <= index)
				now.resize(index + 1);
			for (uint64_t x : v)
				now[index].total += x;
			now[index].busy = now[index].total - v[3] - v[4];
			now[index].valid = true;
		}
	}
	auto usage = [&](size_t i) {
		if (i >= last_.size() || !now[i].valid || !last_[i].valid || now[i].total <= last_[i].total)
			return kNA;
		// iowait can step back, so busy can too (proc(5)).
		const double busy = now[i].busy > last_[i].busy ? double(now[i].busy - last_[i].busy) : 0.0;
		return std::min(100.0, 100.0 * busy / double(now[i].total - last_[i].total));
	};
	double clockKhz = kNA;
	for (size_t i = 0; i < now.size(); i++)
	{
		const double u = usage(i);
		if (i == 0)
		{
			r->cpuUsagePct = u;
			continue;
		}
		if (!now[i].valid)
			continue;
		if (!isNA(u) && !(r->cpuBusiestPct >= u))
			r->cpuBusiestPct = u;
		const double khz =
		    readNumber(root_ + "/sys/devices/system/cpu/cpu" + std::to_string(i - 1) + "/cpufreq/scaling_cur_freq");
		if (!isNA(khz) && !(clockKhz >= khz))
			clockKhz = khz;
	}
	if (!isNA(clockKhz))
		r->cpuClockMhz = clockKhz * 1e-3;
	last_ = std::move(now);

	if (!tempSearched_)
		findTemperature();
	if (!tempPath_.empty())
		r->cpuTempC = readNumber(tempPath_, 1e-3);
}

// ---------------------------------------------------------------------------------------
// RAM
// ---------------------------------------------------------------------------------------

void RamReader::read(HwReading *r)
{
	std::string text;
	if (readFile(root_ + "/proc/meminfo", &text))
	{
		auto kib = [&](const char *key) {
			const size_t at = text.find(key);
			return at == std::string::npos || (at && text[at - 1] != '\n')
			           ? kNA
			           : double(std::strtoull(text.c_str() + at + std::strlen(key), nullptr, 10));
		};
		const double total = kib("MemTotal:"), available = kib("MemAvailable:");
		if (!isNA(total) && !isNA(available))
		{
			r->ramTotalBytes = total * 1024.0;
			r->ramUsedBytes = std::max(0.0, total - available) * 1024.0;
		}
	}
	if (!speedSearched_)
	{
		speedSearched_ = true;
		// udev's dmi_memory_id keeps what it found in the DMI table: E:MEMORY_DEVICE_1_CONFIGURED_SPEED_MTS=6000,
		// one per slot. They run at one speed.
		if (readFile(root_ + "/run/udev/data/+dmi:id", &text))
		{
			static constexpr std::string_view kKey = "_CONFIGURED_SPEED_MTS=";
			for (size_t at = text.find(kKey); at != std::string::npos; at = text.find(kKey, at + 1))
			{
				const double v = std::strtod(text.c_str() + at + kKey.size(), nullptr);
				if (v > 0 && !(speedMts_ >= v))
					speedMts_ = v;
			}
		}
	}
	r->ramSpeedMts = speedMts_;
}

// ---------------------------------------------------------------------------------------
// Text
// ---------------------------------------------------------------------------------------

std::string hwSummary(const HwReading &r)
{
	std::string out;
	auto add = [&](const char *name, double v, double scale = 1.0) {
		char buf[64];
		if (isNA(v))
			std::snprintf(buf, sizeof(buf), "%s%s=NA", out.empty() ? "" : " ", name);
		else
			std::snprintf(buf, sizeof(buf), "%s%s=%.0f", out.empty() ? "" : " ", name, v * scale);
		out += buf;
	};
	constexpr double kMib = 1.0 / (1024.0 * 1024.0);
	add("gpu_usage_pct", r.gpuUsagePct);
	add("gpu_mhz", r.gpuClockMhz);
	add("gpu_temp_c", r.gpuTempC);
	add("gpu_power_w", r.gpuPowerW);
	add("vram_used_mib", r.vramUsedBytes, kMib);
	add("vram_total_mib", r.vramTotalBytes, kMib);
	add("vram_mhz", r.vramClockMhz);
	add("cpu_usage_pct", r.cpuUsagePct);
	add("cpu_busiest_pct", r.cpuBusiestPct);
	add("cpu_mhz", r.cpuClockMhz);
	add("cpu_temp_c", r.cpuTempC);
	add("ram_used_mib", r.ramUsedBytes, kMib);
	add("ram_total_mib", r.ramTotalBytes, kMib);
	add("ram_mts", r.ramSpeedMts);
	add("hw_read_us", r.readUs);
	return out;
}

// ---------------------------------------------------------------------------------------
// The thread
// ---------------------------------------------------------------------------------------

namespace {
HwMonitor *g_monitor = nullptr;   // never freed: its thread outlives everything (the layer is linked -z nodelete)
std::mutex g_monitorMutex;
} // namespace

HwMonitor &HwMonitor::get()
{
	std::lock_guard<std::mutex> lock(g_monitorMutex);
	if (!g_monitor)
		g_monitor = new HwMonitor();
	return *g_monitor;
}

void HwMonitor::childAfterFork()
{
	new (&g_monitorMutex) std::mutex;
	g_monitor = nullptr;
}

HwReading HwMonitor::poll(uint32_t panels, const GpuId &gpu, uint64_t nowNs)
{
	std::lock_guard<std::mutex> lock(mutex_);
	panels_ = panels;
	gpu_ = gpu;
	wantedUntilNs_ = nowNs + kWantedNs;
	if (!started_)
	{
		started_ = true;   // also when it fails: the panels then show NA, and nobody tries again every 250 ms
		try
		{
			std::thread([this] { run(); }).detach();
		}
		catch (...)
		{
		}
	}
	else if (parked_)
	{
		wake_.notify_one();
	}
	return latest_;
}

void HwMonitor::run()
{
	pthread_setname_np(pthread_self(), "pml-hwmon");
	// Signals sent to the process belong to the game's threads (Wine's handlers expect a thread Wine made).
	sigset_t all;
	sigfillset(&all);
	pthread_sigmask(SIG_BLOCK, &all, nullptr);

	try
	{
		CpuReader cpu;
		RamReader ram;
		std::unique_ptr<GpuReader> gpu;
		GpuId gpuId;
		bool gpuOpened = false;
		bool first = true;

		std::unique_lock<std::mutex> lock(mutex_);
		while (true)
		{
			if (pml::monotonicNs() > wantedUntilNs_)
			{
				latest_ = {};   // the next panel must not start with numbers from minutes ago
				parked_ = true;
				wake_.wait(lock, [&] { return pml::monotonicNs() <= wantedUntilNs_; });
				parked_ = false;
				first = true;
				cpu = CpuReader();
			}
			const uint32_t panels = panels_;
			const GpuId wanted = gpu_;
			lock.unlock();

			HwReading r;
			const uint64_t t0 = pml::monotonicNs();
			if (panels & pml::kPanelGpuHw)
			{
				if (!gpuOpened || !(wanted == gpuId))
				{
					gpu = GpuReader::create(wanted);
					gpuId = wanted;
					gpuOpened = true;
				}
				if (gpu)
					gpu->read(&r);
			}
			if (panels & pml::kPanelCpuHw)
				cpu.read(&r);
			if (panels & pml::kPanelRam)
				ram.read(&r);
			r.readUs = double(pml::monotonicNs() - t0) * 1e-3;

			lock.lock();
			latest_ = r;
			wake_.wait_for(lock, first ? kFirstInterval : kReadEvery, [] { return false; });
			first = false;
		}
	}
	catch (...)
	{
		// Out of memory: the panels show NA from here on. An exception that leaves a thread would end the game.
		std::lock_guard<std::mutex> lock(mutex_);
		latest_ = {};
	}
}

} // namespace pml::layer::overlay
