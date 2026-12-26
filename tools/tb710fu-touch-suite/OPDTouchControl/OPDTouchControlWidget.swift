// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native macOS 27 Control Center Widgets (9 ControlWidget tiles + AppIntents)
// Allows adding frequently used OPD2515 hardware toggles directly into Control Center & Menu Bar.

import AppIntents
import Foundation
import SwiftUI
import WidgetKit

private let kControlStateFile = "/tmp/opd2515_control_state.json"
private let kLegacyModeFile = "/tmp/opd2515_touch_mode.txt"
private let kNotifControlAction = Notification.Name("org.unixnu.opdtouch.ControlAction")

private struct OPDControlStateSnapshot: Codable {
    var touchMode: String = "touch" // "touch" | "trackpad" | "mouse" | "both"
    var keyboardVisible: Bool = false
    var rotationLocked: Bool = false
    var rotationDeg: Int = 0
    var autoRotate: Bool = true
    var alsEnable: Bool = false
    var torch, doubleTap, pen, keepAwake: Bool?
}

private func readControlState() -> OPDControlStateSnapshot {
    if let data = FileManager.default.contents(atPath: kControlStateFile),
       let decoded = try? JSONDecoder().decode(OPDControlStateSnapshot.self, from: data) {
        return decoded
    }
    var fallback = OPDControlStateSnapshot()
    if let s = try? String(contentsOfFile: kLegacyModeFile, encoding: .utf8) {
        let trimmed = s.trimmingCharacters(in: .whitespacesAndNewlines)
        if !trimmed.isEmpty {
            fallback.touchMode = trimmed
        }
    } else if let ud = UserDefaults(suiteName: "org.unixnu.OPDTouchControl") {
        fallback.touchMode = ud.string(forKey: "CurrentMode") ?? (ud.bool(forKey: "IsTrackpadMode") ? "trackpad" : "touch")
    }
    return fallback
}

// Only the host publishes state, after reading back the hardware.
private func postAction(action: String, value: String) {
    // Use `object` string because sandboxed extensions reliably deliver object across DNC.
    DistributedNotificationCenter.default().postNotificationName(
        kNotifControlAction,
        object: "\(action)=\(value)",
        userInfo: nil,
        deliverImmediately: true
    )
}

// MARK: - 1. Touch Mode (Direct Touch <-> Virtual Trackpad)

@available(macOS 26.0, *)
struct ToggleOPDTrackpadIntent: SetValueIntent {
    static var title: LocalizedStringResource = "切换触控模式"
    static var description = IntentDescription("开启后切到虚拟触控板，关闭后切到原生直触。")

    @Parameter(title: "虚拟触控板")
    var value: Bool

    func perform() async throws -> some IntentResult {
        let mode = value ? "trackpad" : "touch"
        postAction(action: "touch_mode", value: mode)
        return .result()
    }
}

@available(macOS 26.0, *)
struct OPDTouchModeProvider: ControlValueProvider {
    var previewValue: String { "touch" }
    func currentValue() async throws -> String { readControlState().touchMode }
}

@available(macOS 26.0, *)
struct OPDTouchModeControlWidget: ControlWidget {
    static let kind: String = "org.unixnu.OPDTouchControl.ModeToggle"

    var body: some ControlWidgetConfiguration {
        StaticControlConfiguration(kind: Self.kind, provider: OPDTouchModeProvider()) { mode in
            ControlWidgetToggle("触控模式", isOn: mode == "trackpad", action: ToggleOPDTrackpadIntent()) { isOn in
                Label(
                    isOn ? "触控板" : (mode == "both" ? "双报" : mode == "mouse" ? "绝对鼠标" : "直触"),
                    systemImage: isOn
                        ? "rectangle.and.hand.point.up.left.filled"
                        : (mode == "both" ? "square.on.square" : mode == "mouse" ? "cursorarrow" : "hand.point.up.left.fill")
                )
            }
        }
        .displayName("OPD 触控模式")
        .description("开启后切到虚拟触控板，关闭后切到原生直触。")
    }
}

// MARK: - 2. Virtual Keyboard

@available(macOS 26.0, *)
struct ToggleOPDKeyboardIntent: SetValueIntent {
    static var title: LocalizedStringResource = "呼出或收起虚拟键盘"
    static var description = IntentDescription("切换 TB710FU 屏幕虚拟键盘的显示状态。")

    @Parameter(title: "虚拟键盘")
    var value: Bool

    func perform() async throws -> some IntentResult {
        let v = value ? "1" : "0"
        postAction(action: "keyboard", value: v)
        return .result()
    }
}

@available(macOS 26.0, *)
struct OPDKeyboardProvider: ControlValueProvider {
    var previewValue: Bool { false }
    func currentValue() async throws -> Bool { readControlState().keyboardVisible }
}

@available(macOS 26.0, *)
struct OPDKeyboardControlWidget: ControlWidget {
    static let kind: String = "org.unixnu.OPDTouchControl.KeyboardToggle"

    var body: some ControlWidgetConfiguration {
        StaticControlConfiguration(kind: Self.kind, provider: OPDKeyboardProvider()) { visible in
            ControlWidgetToggle("虚拟键盘", isOn: visible, action: ToggleOPDKeyboardIntent()) { isOn in
                Label(
                    isOn ? "收起键盘" : "虚拟键盘",
                    systemImage: isOn ? "keyboard.chevron.compact.down.fill" : "keyboard.fill"
                )
            }
        }
        .displayName("OPD 虚拟键盘")
        .description("快速呼出或收起屏幕液态玻璃虚拟键盘")
    }
}

// MARK: - 3. Rotation Lock

@available(macOS 26.0, *)
struct ToggleOPDRotationLockIntent: SetValueIntent {
    static var title: LocalizedStringResource = "切换方向锁定"
    static var description = IntentDescription("锁定或解锁 TB710FU 当前屏幕旋转方向。")

    @Parameter(title: "方向锁定")
    var value: Bool

    func perform() async throws -> some IntentResult {
        let v = value ? "1" : "0"
        postAction(action: "rotation_lock", value: v)
        return .result()
    }
}

@available(macOS 26.0, *)
struct OPDRotationLockState: Equatable {
    let locked: Bool
    let deg: Int
}

@available(macOS 26.0, *)
struct OPDRotationLockProvider: ControlValueProvider {
    var previewValue: OPDRotationLockState { OPDRotationLockState(locked: false, deg: 0) }
    func currentValue() async throws -> OPDRotationLockState {
        let st = readControlState()
        return OPDRotationLockState(locked: st.rotationLocked, deg: st.rotationDeg)
    }
}

@available(macOS 26.0, *)
struct OPDRotationLockControlWidget: ControlWidget {
    static let kind: String = "org.unixnu.OPDTouchControl.RotationLockToggle"

    var body: some ControlWidgetConfiguration {
        StaticControlConfiguration(kind: Self.kind, provider: OPDRotationLockProvider()) { state in
            ControlWidgetToggle("方向锁定", isOn: state.locked, action: ToggleOPDRotationLockIntent()) { isOn in
                Label(
                    isOn ? "已锁 \(state.deg)°" : "方向锁定",
                    systemImage: isOn ? "lock.rotation" : "lock.open.rotation"
                )
            }
        }
        .displayName("OPD 方向锁定")
        .description("锁定当前 0°/90°/180°/270° 屏幕方向")
    }
}

// MARK: - 4. Auto Rotate

@available(macOS 26.0, *)
struct ToggleOPDAutoRotateIntent: SetValueIntent {
    static var title: LocalizedStringResource = "切换自动旋转"
    static var description = IntentDescription("开启或关闭 IMU 四向重力自动旋屏。")

    @Parameter(title: "自动旋转")
    var value: Bool

    func perform() async throws -> some IntentResult {
        let v = value ? "1" : "0"
        postAction(action: "auto_rotate", value: v)
        return .result()
    }
}

@available(macOS 26.0, *)
struct OPDAutoRotateProvider: ControlValueProvider {
    var previewValue: Bool { true }
    func currentValue() async throws -> Bool { readControlState().autoRotate }
}

@available(macOS 26.0, *)
struct OPDAutoRotateControlWidget: ControlWidget {
    static let kind: String = "org.unixnu.OPDTouchControl.AutoRotateToggle"

    var body: some ControlWidgetConfiguration {
        StaticControlConfiguration(kind: Self.kind, provider: OPDAutoRotateProvider()) { enabled in
            ControlWidgetToggle("自动旋转", isOn: enabled, action: ToggleOPDAutoRotateIntent()) { isOn in
                Label(
                    isOn ? "自动旋转" : "手动旋转",
                    systemImage: "arrow.trianglehead.2.clockwise.rotate.90"
                )
            }
        }
        .displayName("OPD 自动旋转")
        .description("开启或关闭 IMU 传感器四向自动旋转")
    }
}

// MARK: - 5. Auto Brightness (ALS)

@available(macOS 26.0, *)
struct ToggleOPDAutoBrightnessIntent: SetValueIntent {
    static var title: LocalizedStringResource = "切换自动亮度"
    static var description = IntentDescription("开启或关闭屏下 STK6B9X 环境光自动亮度调节。")

    @Parameter(title: "自动亮度")
    var value: Bool

    func perform() async throws -> some IntentResult {
        let v = value ? "1" : "0"
        postAction(action: "als_enable", value: v)
        return .result()
    }
}

@available(macOS 26.0, *)
struct OPDAutoBrightnessProvider: ControlValueProvider {
    var previewValue: Bool { false }
    func currentValue() async throws -> Bool { readControlState().alsEnable }
}

@available(macOS 26.0, *)
struct OPDAutoBrightnessControlWidget: ControlWidget {
    static let kind: String = "org.unixnu.OPDTouchControl.AutoBrightnessToggle"

    var body: some ControlWidgetConfiguration {
        StaticControlConfiguration(kind: Self.kind, provider: OPDAutoBrightnessProvider()) { enabled in
            ControlWidgetToggle("自动亮度", isOn: enabled, action: ToggleOPDAutoBrightnessIntent()) { isOn in
                Label(
                    isOn ? "自动亮度" : "手动亮度",
                    systemImage: isOn ? "sun.max.fill" : "sun.max"
                )
            }
        }
        .displayName("OPD 自动亮度")
        .description("控制屏下环境光传感器自动调光")
    }
}

@available(macOS 26.0, *)
struct TorchIntent: SetValueIntent {
    static var title: LocalizedStringResource = "手电筒"
    @Parameter(title: "手电筒") var value: Bool
    func perform() async throws -> some IntentResult {
        postAction(action: "torch", value: value ? "1" : "0")
        return .result()
    }
}

@available(macOS 26.0, *)
struct TorchControl: ControlWidget {
    struct Provider: ControlValueProvider {
        var previewValue: Bool { false }
        func currentValue() async throws -> Bool { readControlState().torch ?? false }
    }

    var body: some ControlWidgetConfiguration {
        StaticControlConfiguration(kind: "org.unixnu.OPDTouchControl.Torch", provider: Provider()) { enabled in
            ControlWidgetToggle("手电筒", isOn: enabled, action: TorchIntent()) { _ in
                Label("手电筒", systemImage: "flashlight.on.fill")
            }
        }
        .displayName("手电筒")
    }
}

@available(macOS 26.0, *)
struct DoubleTapIntent: SetValueIntent {
    static var title: LocalizedStringResource = "双击亮屏"
    @Parameter(title: "双击亮屏") var value: Bool
    func perform() async throws -> some IntentResult {
        postAction(action: "doubleTap", value: value ? "1" : "0")
        return .result()
    }
}

@available(macOS 26.0, *)
struct DoubleTapControl: ControlWidget {
    struct Provider: ControlValueProvider {
        var previewValue: Bool { false }
        func currentValue() async throws -> Bool { readControlState().doubleTap ?? false }
    }

    var body: some ControlWidgetConfiguration {
        StaticControlConfiguration(kind: "org.unixnu.OPDTouchControl.DoubleTap", provider: Provider()) { enabled in
            ControlWidgetToggle("双击亮屏", isOn: enabled, action: DoubleTapIntent()) { _ in
                Label("双击亮屏", systemImage: "hand.tap")
            }
        }
        .displayName("双击亮屏")
    }
}

@available(macOS 26.0, *)
struct PenIntent: SetValueIntent {
    static var title: LocalizedStringResource = "手写笔"
    @Parameter(title: "手写笔") var value: Bool
    func perform() async throws -> some IntentResult {
        postAction(action: "pen", value: value ? "1" : "0")
        return .result()
    }
}

@available(macOS 26.0, *)
struct PenControl: ControlWidget {
    struct Provider: ControlValueProvider {
        var previewValue: Bool { false }
        func currentValue() async throws -> Bool { readControlState().pen ?? false }
    }

    var body: some ControlWidgetConfiguration {
        StaticControlConfiguration(kind: "org.unixnu.OPDTouchControl.Pen", provider: Provider()) { enabled in
            ControlWidgetToggle("手写笔", isOn: enabled, action: PenIntent()) { _ in
                Label("手写笔", systemImage: "pencil.tip")
            }
        }
        .displayName("手写笔")
    }
}

@available(macOS 26.0, *)
struct KeepAwakeIntent: SetValueIntent {
    static var title: LocalizedStringResource = "熄屏保持联网"
    @Parameter(title: "熄屏保持联网") var value: Bool
    func perform() async throws -> some IntentResult {
        postAction(action: "keepAwake", value: value ? "1" : "0")
        return .result()
    }
}

@available(macOS 26.0, *)
struct KeepAwakeControl: ControlWidget {
    struct Provider: ControlValueProvider {
        var previewValue: Bool { false }
        func currentValue() async throws -> Bool { readControlState().keepAwake ?? false }
    }

    var body: some ControlWidgetConfiguration {
        StaticControlConfiguration(kind: "org.unixnu.OPDTouchControl.KeepAwake", provider: Provider()) { enabled in
            ControlWidgetToggle("熄屏保持联网", isOn: enabled, action: KeepAwakeIntent()) { _ in
                Label("熄屏保持联网", systemImage: "moon.zzz")
            }
        }
        .displayName("熄屏保持联网")
    }
}

// MARK: - Widget Bundle

@available(macOS 26.0, *)
@main
struct OPDTouchControlWidgetBundle: WidgetBundle {
    var body: some Widget {
        OPDTouchModeControlWidget()
        OPDKeyboardControlWidget()
        OPDRotationLockControlWidget()
        OPDAutoRotateControlWidget()
        OPDAutoBrightnessControlWidget()
        TorchControl()
        DoubleTapControl()
        PenControl()
        KeepAwakeControl()
    }
}
