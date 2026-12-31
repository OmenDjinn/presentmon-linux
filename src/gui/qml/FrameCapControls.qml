// SPDX-License-Identifier: MIT
// The frame cap of one process (src/layer/frame_limiter.hpp): off, a fixed rate or auto (just under the VRR maximum),
// where the wait goes, whether the game's Reflex may carry it, and what the layer reports is in force. Writes the cap
// control block (ProcessModel.setCap), the same as `presentmon cap ...`; the layer picks it up on the next present.
import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import org.kde.kirigami as Kirigami
import PresentMon

ColumnLayout {
    id: controls

    property int pid: 0
    property bool available: false
    property int mode: 0            // pml::CapMode: 0 off, 1 fixed, 2 auto
    property real fps: 0            // fixed cap, or auto's upper bound (0 = none)
    property int placement: 0       // pml::CapPlacement: 0 async, 1 front edge, 2 predictive, 3 back edge
    property bool reflex: true
    property int fg: 0              // CapControl.fgMultiplier: 0 automatic, 1 off, 2..6 set
    property int fgLayout: 0        // pml::CapFgLayout: 0 auto, 1 above, 2 below sync, 3 below async
    property string fgStatus: ""
    property bool fgNotApplied: false
    property real effective: 0      // cap in force (0 = none)
    property int method: 0          // pml::CapMethod: 1 after the present, 2 front edge, 3 Reflex, 4 held on the
                                    // game's frame thread, 5 predictive, 6 predictive held on the frame thread,
                                    // 7 AMD Anti-Lag
    property real waitMs: 0
    property int vrr: 0             // auto: 0 unknown, 1 on, 2 off
    property real refreshHz: 0

    // The value the spin box starts from when switching to Fixed with no rate set yet.
    readonly property int defaultFps: refreshHz > 0 ? Math.floor(refreshHz - refreshHz * refreshHz / 3600) : 141

    function apply(newMode, newFps, newPlacement, newReflex, newFg, newFgLayout) {
        ProcessModel.setCap(controls.pid, newMode, newFps, newPlacement, newReflex, newFg, newFgLayout)
    }

    readonly property string status: {
        if (!controls.available)
            return ""
        if (controls.mode === 0)
            return "No cap."
        if (controls.fgNotApplied)
            return "Not in force: frame generation leaves the cap no place to wait (the line below says why)."
        if (controls.effective > 0) {
            const rate = Fmt.num(controls.effective, controls.effective % 1 === 0 ? 0 : 2) + " fps"
            if (controls.method === 3)
                return "In force: " + rate + " through the game's Reflex (the wait happens at the start of the game's frame)."
            if (controls.method === 7)
                return "In force: " + rate + " through the game's AMD Anti-Lag (the wait happens at the start of the game's frame)."
            const lateSync = controls.placement === 3 ? "back edge sync, on a clock" : "async"
            const where = controls.method === 2 ? "before the present (front edge sync)"
                        : controls.method === 4 ? "on the game's frame-pacing thread, where DXVK's own limiter waits (" + lateSync + ")"
                        : controls.method === 5 ? "before the present, and each frame starts just in time for it (predictive edge sync)"
                        : controls.method === 6 ? "before the present, and the game's frame-pacing thread starts each frame just in time for it (predictive edge sync)"
                                                : "after the present (" + lateSync + ")"
            return "In force: " + rate + ", waiting " + where + ", " + Fmt.ms(controls.waitMs) + " ms per frame."
        }
        if (controls.mode === 2)
            return controls.vrr === 2 ? "Auto: VRR is off on the game's screen, so nothing is capped."
                                      : "Auto: waiting for the screens' VRR state."
        return "Waiting for the next frame."
    }

    spacing: Kirigami.Units.smallSpacing

    Kirigami.InlineMessage {
        Layout.fillWidth: true
        visible: controls.pid !== 0 && !controls.available
        type: Kirigami.MessageType.Information
        text: "This game runs a layer without frame caps. Restart it to use them."
    }

    Kirigami.FormLayout {
        Layout.fillWidth: false
        Layout.alignment: Qt.AlignLeft
        enabled: controls.pid !== 0 && controls.available

        QQC2.ComboBox {
            id: modeBox
            Kirigami.FormData.label: "Cap:"
            model: ["Off", "Fixed frame rate", "Auto (just under the VRR maximum)"]
            currentIndex: controls.mode
            onActivated: index => {
                const rate = index === 1 && controls.fps < 1 ? controls.defaultFps : controls.fps
                controls.apply(index, index === 2 && controls.mode !== 2 ? 0 : rate, controls.placement, controls.reflex, controls.fg, controls.fgLayout)
                currentIndex = Qt.binding(() => controls.mode)
            }
        }

        RowLayout {
            Kirigami.FormData.label: controls.mode === 2 ? "At most:" : "Frame rate:"
            visible: controls.mode !== 0
            QQC2.CheckBox {
                id: limitBox
                visible: controls.mode === 2
                text: "Limit to"
                checked: controls.fps > 0
                onToggled: {
                    controls.apply(2, checked ? Math.max(1, rateBox.value) : 0, controls.placement, controls.reflex, controls.fg, controls.fgLayout)
                    checked = Qt.binding(() => controls.fps > 0)
                }
            }
            QQC2.SpinBox {
                id: rateBox
                from: 1
                to: 10000
                editable: true
                enabled: controls.mode === 1 || controls.fps > 0
                value: controls.fps > 0 ? Math.round(controls.fps) : controls.defaultFps
                onValueModified: {
                    controls.apply(controls.mode, value, controls.placement, controls.reflex, controls.fg, controls.fgLayout)
                    value = Qt.binding(() => controls.fps > 0 ? Math.round(controls.fps) : controls.defaultFps)
                }
            }
            QQC2.Label { text: "fps" }
        }

        QQC2.ComboBox {
            id: syncBox
            Kirigami.FormData.label: "Sync:"
            visible: controls.mode !== 0
            // In RivaTuner's order; values are pml::CapPlacement.
            textRole: "text"
            valueRole: "value"
            model: [
                { text: "Async (lowest latency)", value: 0 },
                { text: "Back edge (on a clock)", value: 3 },
                { text: "Front edge (most even frame times)", value: 1 },
                { text: "Predictive (even, less latency)", value: 2 }
            ]
            currentIndex: indexOfValue(controls.placement)
            onActivated: index => {
                controls.apply(controls.mode, controls.fps, valueAt(index), controls.reflex, controls.fg, controls.fgLayout)
                currentIndex = Qt.binding(() => indexOfValue(controls.placement))
            }
            QQC2.ToolTip.visible: hovered
            QQC2.ToolTip.delay: Kirigami.Units.toolTipDelay
            QQC2.ToolTip.text: "Where the cap waits (RivaTuner's names).\n"
                + "Async: after the present, so each frame starts on time. Lowest latency, but a frame that takes longer on the CPU is presented later, which shows in the frame times and the 1% / 0.1% lows. After a hitch the cadence carries on from the late frame.\n"
                + "Back edge: as async, on a fixed clock: after a hitch the next frame waits for the clock's next tick (frames keep one phase, at up to a frame more after each hitch).\n"
                + "Front edge: before the present, so frames are presented evenly. The flattest frame times, about one frame more latency.\n"
                + "Predictive: front edge, and each frame starts only as early as the slowest frame of the last second needs. As even as front edge, with latency close to async when the game's work per frame is steady.\n"
                + "No cap can smooth a hitch longer than the frame interval (shader compiles, streaming): for that, cap lower."
        }

        QQC2.CheckBox {
            Kirigami.FormData.label: "Reflex / Anti-Lag:"
            visible: controls.mode !== 0
            text: "Use the game's Reflex or AMD Anti-Lag when it has it"
            checked: controls.reflex
            onToggled: {
                controls.apply(controls.mode, controls.fps, controls.placement, checked, controls.fg, controls.fgLayout)
                checked = Qt.binding(() => controls.reflex)
            }
            QQC2.ToolTip.visible: hovered
            QQC2.ToolTip.delay: Kirigami.Units.toolTipDelay
            QQC2.ToolTip.text: "With Reflex (NVIDIA) or Anti-Lag (AMD) on in the game and async or back edge sync, the cap goes into its own frame interval, so the game waits before it reads input: lower latency than any wait at the present. Anti-Lag takes whole frame rates only; any other cap stays at the present. Both only space the frames' starts evenly; front edge and predictive sync space the frames themselves evenly and do not use them, except for a Reflex game's first frames and where frame generation makes them fall back to async."
        }

        QQC2.ComboBox {
            Kirigami.FormData.label: "Frame generation:"
            visible: controls.mode !== 0
            model: ["Auto", "Off", "2x", "3x", "4x", "5x", "6x"]
            currentIndex: controls.fg
            onActivated: index => {
                controls.apply(controls.mode, controls.fps, controls.placement, controls.reflex, index, controls.fgLayout)
                currentIndex = Qt.binding(() => controls.fg)
            }
            QQC2.ToolTip.visible: hovered
            QQC2.ToolTip.delay: Kirigami.Units.toolTipDelay
            QQC2.ToolTip.text: "The cap is the presented frame rate. With frame generation the game renders at cap / multiplier."
        }

        QQC2.ComboBox {
            Kirigami.FormData.label: "Generator:"
            visible: controls.mode !== 0
            enabled: controls.fg !== 1
            model: ["Auto", "After this layer (Smooth Motion, lsfg-vk)", "Before, on the game's thread", "Before, on its own thread (FSR 3)"]
            currentIndex: controls.fgLayout
            onActivated: index => {
                controls.apply(controls.mode, controls.fps, controls.placement, controls.reflex, controls.fg, index)
                currentIndex = Qt.binding(() => controls.fgLayout)
            }
            QQC2.ToolTip.visible: hovered
            QQC2.ToolTip.delay: Kirigami.Units.toolTipDelay
            QQC2.ToolTip.text: "Where the frame generator sits relative to this layer. Auto finds out from the game's Reflex calls."
        }
    }

    QQC2.Label {
        visible: controls.status !== ""
        text: controls.status
        wrapMode: Text.WordWrap
        Layout.fillWidth: true
    }
    QQC2.Label {
        visible: controls.available && controls.mode !== 0 && controls.fgStatus !== ""
        text: controls.fgStatus.startsWith("cap not applied") ? controls.fgStatus : "Frame generation: " + controls.fgStatus
        color: controls.fgNotApplied ? Kirigami.Theme.negativeTextColor : Kirigami.Theme.textColor
        wrapMode: Text.WordWrap
        Layout.fillWidth: true
    }
    QQC2.Label {
        visible: controls.available && controls.mode !== 0 && (controls.method === 1 || controls.method === 2)
        text: "In DXVK and VKD3D games with V-Sync off the wait sits on the translation layer's submit thread, like MangoHud's, and adds about a frame of latency (measured: +9 ms at 100 fps). With V-Sync on the cap holds the game's own present wait instead and costs nothing; a game's own limiter, DXVK_FRAME_RATE, Reflex or AMD Anti-Lag also avoid it."
        color: Kirigami.Theme.disabledTextColor
        font: Kirigami.Theme.smallFont
        wrapMode: Text.WordWrap
        Layout.fillWidth: true
    }
}
