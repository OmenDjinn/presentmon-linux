// SPDX-License-Identifier: MIT
// ProcessModel (QML singleton): the layer-enabled processes, found by polling /dev/shm for
// presentmon-linux segments every 500 ms, with a cheap present rate per process (from the
// segment's writeSeq, no ring reading), the newest swapchain's description and the overlay state.
// It also writes the overlay control block (the same IPC as `presentmon overlay ...`).
//
// API contract with the QML (keep names stable): the roles below, count, indexOfPid, get,
// setOverlay*, busiestPid, refresh.
#pragma once

#include <QAbstractListModel>
#include <QTimer>
#include <QtQml/qqmlregistration.h>

#include <cstdint>
#include <memory>
#include <vector>

namespace pml {
class Segment;
}

class ProcessModel : public QAbstractListModel
{
	Q_OBJECT
	QML_ELEMENT
	QML_SINGLETON
	Q_PROPERTY(int count READ count NOTIFY countChanged)
	Q_PROPERTY(int pollIntervalMs READ pollIntervalMs WRITE setPollIntervalMs NOTIFY pollIntervalMsChanged)

public:
	enum Role
	{
		PidRole = Qt::UserRole + 1,
		NameRole,             // QString: process name (exe basename; Windows exe name under Wine)
		ExePathRole,          // QString
		ApplicationRole,      // QString: VkApplicationInfo name ("" if none)
		EngineRole,           // QString: VkApplicationInfo engine name ("DXVK", "vkd3d", "" ...)
		RuntimeRole,          // QString: "Vulkan" / "DXVK" / "VKD3D-Proton" (newest live swapchain)
		SwapchainRole,        // QString: swapchainSummary() of the newest live swapchain ("" if none)
		SwapchainCountRole,   // int: live swapchains
		WidthRole,            // int
		HeightRole,           // int
		PresentModeRole,      // QString
		HdrRole,              // bool
		PresentRateRole,      // double: presents per second over the last poll interval (all swapchains)
		IdleRole,             // bool: no present for 1.5 s
		OverlayAvailableRole, // bool: overlay loaded in that process (PRESENTMON_OVERLAY != off)
		OverlayVisibleRole,   // bool
		OverlayPositionRole,  // int: pml::OverlayPosition (0 top-left, 1 top-right, 2 bottom-left, 3 bottom-right)
		OverlayScaleRole,     // double: 0 = automatic
		OverlayPanelsRole,    // int: pml::OverlayPanel bits, 0 = default set
		LayerVersionRole,     // QString
		CapAvailableRole,     // bool: the process's layer implements frame caps
		CapModeRole,          // int: pml::CapMode (0 off, 1 fixed, 2 auto)
		CapFpsRole,           // double: the fixed cap, or Auto's upper bound (0 = none)
		CapPlacementRole,     // int: pml::CapPlacement (0 async, 1 front edge, 2 predictive, 3 back edge)
		CapReflexRole,        // bool: the game's Reflex interval may be used
		CapEffectiveRole,     // double: cap in force (0 = none), from the layer
		CapMethodRole,        // int: pml::CapMethod in force
		CapWaitMsRole,        // double: mean limiter wait per frame
		CapVrrRole,           // int: Auto: 0 unknown, 1 VRR on, 2 VRR off
		CapRefreshRole,       // double: Auto: refresh of the VRR output (Hz, 0 = unknown)
		CapFgRole,            // int: CapControl::fgMultiplier (0 automatic, 1..6 set: presented frames per rendered frame)
		CapFgLayoutRole,      // int: pml::CapFgLayout (0 auto, 1 above, 2 below sync, 3 below async)
		CapFgStatusRole,      // QString: what the layer found out about frame generation ("" = no state)
		CapFgNotAppliedRole,  // bool: the cap is not in force because of frame generation (capFgStatus says why)
	};
	Q_ENUM(Role)

	explicit ProcessModel(QObject *parent = nullptr);
	~ProcessModel() override;

	int rowCount(const QModelIndex &parent = QModelIndex()) const override;
	QVariant data(const QModelIndex &index, int role) const override;
	QHash<int, QByteArray> roleNames() const override;

	int count() const;
	int pollIntervalMs() const;
	void setPollIntervalMs(int ms);

	// Row of a pid, -1 if not listed.
	Q_INVOKABLE int indexOfPid(int pid) const;
	// All roles of a row as a map keyed by role name ({} for a bad row).
	Q_INVOKABLE QVariantMap get(int row) const;

	// Overlay control of one process. False if the process is not listed (any more) or the write failed.
	Q_INVOKABLE bool setOverlayVisible(int pid, bool visible);
	Q_INVOKABLE bool setOverlayPosition(int pid, int position);
	Q_INVOKABLE bool setOverlayScale(int pid, double scale);   // 0 = automatic, else 0.5 .. 4
	Q_INVOKABLE bool setOverlayPanels(int pid, int panels);    // pml::OverlayPanel bits, 0 = default
	// Frame cap (the same IPC as `presentmon cap`): mode pml::CapMode, fps (Fixed; Auto's upper bound, 0 = none),
	// placement pml::CapPlacement, reflex = may use the game's Reflex interval, fg = presented frames per rendered
	// frame (0 automatic, 1..pml::kCapMaxFgMultiplier), fgLayout pml::CapFgLayout. Out of range fg/fgLayout = 0.
	Q_INVOKABLE bool setCap(int pid, int mode, double fps, int placement, bool reflex, int fg, int fgLayout);

	// The process with the highest present rate that is not idle (target of the record hotkey), 0 if none.
	Q_INVOKABLE int busiestPid() const;

	// Poll /dev/shm now (also done by the timer).
	Q_INVOKABLE void refresh();

Q_SIGNALS:
	void countChanged();
	void pollIntervalMsChanged();

private:
	struct Entry;
	Entry *find(int pid);
	const Entry *find(int pid) const;
	void updateEntry(Entry &e, uint64_t nowNs);

	std::vector<std::unique_ptr<Entry>> entries_;
	QTimer timer_;
};
