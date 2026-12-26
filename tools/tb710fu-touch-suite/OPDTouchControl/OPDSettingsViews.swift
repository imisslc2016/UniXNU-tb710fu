// SPDX-License-Identifier: BSD-2-Clause-Patent
// Phase M4.4: Native macOS 27 grouped Form settings pages (migrated from bloated popover):
//   1. OPDTouchSettingsView
//   2. OPDKeyboardSettingsView
//   3. OPDDisplaySensorsSettingsView (with integrated HiDPI scale switcher)
//   4. OPDPowerSystemSettingsView (charge limit, unlock/autologin, menu bar metrics, dual-OS reboot)

import AppKit
import CoreGraphics
import SwiftUI

// MARK: - 1. Touch & Gestures

@available(macOS 26.0, *)
struct OPDTouchSettingsView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var kbd: OPDKeyboardController

    var body: some View {
        Form {
            Section("交互模式") {
                if !store.hidConnected {
                    Label("触控控制器未连接，暂时无法切换模式。", systemImage: "exclamationmark.triangle")
                } else if store.mode == 3 {
                    // Show the active debug mode without adding it to the picker.
                    LabeledContent("直触与鼠标双报（调试）") {
                        HStack {
                            Button("直触") { store.selectMode(1) }
                            Button("触控板") { store.selectMode(4) }
                            Button("绝对鼠标") { store.selectMode(2) }
                        }
                    }
                } else {
                    Picker("当前模式", selection: Binding(
                        get: { store.mode },
                        set: { store.selectMode($0) }
                    )) {
                        Text("直触模式（原生多点）").tag(UInt32(1))
                        Text("虚拟触控板（多指指针）").tag(UInt32(4))
                        Text("绝对鼠标（兼容模式）").tag(UInt32(2))
                    }
                    .pickerStyle(.segmented)
                }
                if store.hidConnected && (store.mode == 2 || store.mode == 3) {
                    Text(store.mode == 2
                         ? "屏幕键盘保持直触，其他区域按触点位置控制鼠标。"
                         : "屏幕键盘保持直触，其他区域同时发送触控和鼠标事件，可能触发两次操作。")
                        .foregroundStyle(.secondary)
                    if let hint = store.fourFingerHint {
                        Text("在键盘外\(hint)，重复同一手势回到直触。")
                    }
                }
            }

            Section("指针与滚动速度") {
                HStack {
                    Text("跟踪速度")
                    Slider(value: $store.trackingScale, in: 0.0...3.0) { _ in
                        store.bridge.setTrackingScaleValue(store.trackingScale)
                    }
                    .onChange(of: store.trackingScale) { _, v in
                        store.bridge.setTrackingScaleValue(v)
                    }
                    Text(String(format: "%.2fx", store.gainMultiplier))
                        .monospacedDigit()
                        .foregroundStyle(.secondary)
                        .frame(width: 48, alignment: .trailing)
                }
                HStack {
                    Text("滚动速度")
                    Slider(value: $store.scrollScale, in: 0.0...1.0)
                        .onChange(of: store.scrollScale) { _, v in
                            store.bridge.setScrollScaleValue(v)
                        }
                    Text(store.scrollScale < 0.25 ? "细腻" : (store.scrollScale < 0.65 ? "适中" : "快速"))
                        .foregroundStyle(.secondary)
                        .frame(width: 48, alignment: .trailing)
                }
            }

            Section("基础触控开关") {
                Toggle("自然滚动", isOn: Binding(get: { store.naturalScroll }, set: { store.bridge.setNaturalScrollValue($0) }))
                LabeledContent("轻点点按", value: "虚拟触控板始终开启")
                Toggle("双指右键", isOn: Binding(get: { store.twoFingerRightClick }, set: { store.bridge.setTwoFingerRightClickValue($0) }))
                Toggle("虚拟触控板双击拖移", isOn: Binding(get: { store.tapDrag }, set: { store.bridge.setTapDragValue($0) }))
            }

            Section("拖移与辅助点按") {
                Toggle("三指拖移（调度中心自动让位四指）", isOn: Binding(get: { store.threeFingerDrag }, set: { store.bridge.setThreeFingerDragValue($0) }))
                Toggle("双击拖移锁定（420ms 接力）", isOn: Binding(get: { store.dragLock }, set: { store.bridge.setDragLockValue($0) }))
                Toggle("三指轻点查询（词典 / 预览）", isOn: Binding(get: { store.threeFingerLookup }, set: { store.bridge.setThreeFingerLookupValue($0) }))
                Picker("角落点按右键", selection: Binding(
                    get: { store.cornerSecondaryClick },
                    set: { store.bridge.setCornerSecondaryClickValue($0) }
                )) {
                    Text("关").tag(UInt8(0))
                    Text("左下角").tag(UInt8(1))
                    Text("右下角").tag(UInt8(2))
                }
            }

            Section("缩放与页面导航") {
                Toggle("双指捏合缩放（Cmd +/-）", isOn: Binding(get: { store.twoFingerPinch }, set: { store.bridge.setTwoFingerPinchValue($0) }))
                Toggle("双指轻扫前进 / 后退", isOn: Binding(get: { store.swipeNav }, set: { store.bridge.setSwipeNavValue($0) }))
                Toggle("双指轻点两下智能缩放", isOn: Binding(get: { store.smartZoom }, set: { store.bridge.setSmartZoomValue($0) }))
                Toggle("双指惯性滚动", isOn: Binding(get: { store.inertiaScroll }, set: { store.bridge.setInertiaScrollValue($0) }))
            }

            Section("系统多指手势") {
                Toggle("右边缘双指左滑 · 通知中心（需设备控制权限）", isOn: Binding(get: { store.rightEdgeNotif }, set: { store.bridge.setRightEdgeNotifValue($0) }))
                Toggle("四~五指张开/捏合 · 桌面/启动台", isOn: Binding(get: { store.showDesktopPinch }, set: { store.bridge.setShowDesktopPinchValue($0) }))
                Toggle("触控板三指上下 · 调度中心", isOn: Binding(get: { store.threeFingerVert }, set: { store.bridge.setThreeFingerVertValue($0) }))
                Toggle("触控板三指左右 · 切换空间", isOn: Binding(get: { store.threeFingerHoriz }, set: { store.bridge.setThreeFingerHorizValue($0) }))
                Toggle("触控板四指上下 · 调度中心", isOn: Binding(get: { store.fourFingerVert }, set: { store.bridge.setFourFingerVertValue($0) }))
                Toggle("触控板四指左右 · 切换空间", isOn: Binding(get: { store.fourFingerHoriz }, set: { store.bridge.setFourFingerHorizValue($0) }))
            }

            Section("模式切换与防误触") {
                Toggle("四指切换交互模式", isOn: Binding(get: { store.fourFingerToggle }, set: { store.bridge.setFourFingerToggleValue($0) }))
                Picker("四指切换触发方式", selection: Binding(
                    get: { store.fourFingerSingleTapToggle },
                    set: { store.bridge.setFourFingerSingleTapToggleValue($0) }
                )) {
                    Text("双击").tag(false)
                    Text("轻点").tag(true)
                }
                .pickerStyle(.segmented)
                .disabled(!store.fourFingerToggle)
                Toggle("左右边缘防误触", isOn: Binding(get: { store.edgeFilter }, set: { store.bridge.setEdgeFilterValue($0) }))
                Toggle("直触长按右键精点辅助（520ms）", isOn: $kbd.precisionLongPressRightClick)
            }

            Section {
                HStack {
                    Button("打开系统触控板设置…") {
                        store.openNativeTrackpadSettings()
                    }
                    Spacer()
                    Button("恢复默认设置", role: .destructive) {
                        store.bridge.resetDefaults()
                    }
                }
            }
        }
        .formStyle(.grouped)
    }
}

// MARK: - 2. Virtual Keyboard

@available(macOS 26.0, *)
struct OPDKeyboardSettingsView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var kbd: OPDKeyboardController

    var body: some View {
        Form {
            Section("状态") {
                HStack {
                    Label(kbd.isVisible ? "虚拟键盘当前已显示" : "虚拟键盘已收起",
                          systemImage: kbd.isVisible ? "keyboard.fill" : "keyboard")
                    Spacer()
                    Button(kbd.isVisible ? "收起键盘" : "呼出键盘") {
                        kbd.toggle()
                    }
                }
                if store.hasExternalHardwareKeyboard {
                    Label("检测到外接物理键盘在线", systemImage: "keyboard.badge.ellipsis")
                        .foregroundStyle(.secondary)
                }
            }

            Section("外观与形态") {
                Picker("键盘外观", selection: $kbd.themeMode) {
                    ForEach(OPDKeyboardThemeMode.allCases, id: \.rawValue) { tm in
                        Label(tm.label, systemImage: tm.symbol).tag(tm)
                    }
                }
                .pickerStyle(.segmented)

                Picker("键盘形态", selection: $kbd.presentationMode) {
                    ForEach(OPDKeyboardPresentationMode.allCases, id: \.rawValue) { pm in
                        Label(pm.label, systemImage: pm.symbol).tag(pm)
                    }
                }
                .pickerStyle(.segmented)

                Picker("横屏布局", selection: $kbd.landscapeLayoutStyle) {
                    ForEach(OPDLandscapeLayoutStyle.allCases, id: \.rawValue) { ls in
                        Text(ls.label).tag(ls)
                    }
                }
                .pickerStyle(.segmented)
            }

            Section("输入与弹出行为") {
                Toggle("按键敲击音效", isOn: $kbd.keySoundEnabled)
                Toggle("QuickType 候选预测栏（英文）", isOn: $kbd.quickTypeEnabled)
                Toggle("QuickPath 滑行输入（实验性）", isOn: $kbd.quickPathEnabled)
                Toggle("动态相邻热区偏移（实验性）", isOn: $kbd.dynamicHitBiasEnabled)
                Toggle("输入框防遮挡自动避让", isOn: $kbd.viewportAvoidanceEnabled)
                Toggle("屏幕边缘呼出胶囊", isOn: $kbd.showEdgeCapsule)
                Toggle("输入框自动弹出（设备控制权限）", isOn: $kbd.autoPopupEnabled)
                Toggle("双击已聚焦输入框呼出键盘", isOn: $kbd.doubleTapToShowEnabled)
                Toggle("外接物理键盘时自动静默", isOn: $kbd.silenceOnExternalKeyboard)

                let trusted = AXIsProcessTrusted()
                HStack {
                    Label(trusted ? "设备控制已授权 · 自动弹出就绪" : "自动弹出需开启「设备控制和数据访问」",
                          systemImage: trusted ? "checkmark.shield.fill" : "exclamationmark.shield")
                        .foregroundStyle(trusted ? .green : .orange)
                    Spacer()
                    if !trusted {
                        Button("去授权…") {
                            store.openAccessibilitySettings()
                        }
                    }
                }
            }

            Section("自定义快捷组合键（3 槽）") {
                ForEach(0..<min(kbd.customShortcuts.count, 3), id: \.self) { idx in
                    let slot = kbd.customShortcuts[idx]
                    HStack {
                        Text("槽位 \(idx + 1)")
                        Spacer()
                        Button {
                            let presets = OPDCustomShortcut.presets
                            let curIdx = presets.firstIndex(where: { $0.id == slot.id }) ?? 0
                            var next = kbd.customShortcuts
                            next[idx] = presets[(curIdx + 1) % presets.count]
                            kbd.customShortcuts = next
                        } label: {
                            HStack(spacing: 4) {
                                if let sym = slot.symbol {
                                    Image(systemName: sym)
                                }
                                Text(slot.label)
                            }
                        }
                    }
                }
            }
        }
        .formStyle(.grouped)
    }
}

// MARK: - 3. Display & Sensors

@available(macOS 26.0, *)
struct OPDDisplaySensorsSettingsView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var telemetry: OPDTelemetryStore
    @State private var scaleStatus: String = ""

    var body: some View {
        Form {
            Section("屏幕旋转") {
                Picker("手动旋转角度", selection: Binding(
                    get: { store.displayRotationDeg },
                    set: { store.bridge.setDisplayRotationDeg($0, fromUser: true) }
                )) {
                    Text("0° 横屏").tag(Int32(0))
                    Text("90° 竖屏").tag(Int32(90))
                    Text("180° 倒置").tag(Int32(180))
                    Text("270° 反向").tag(Int32(270))
                }
                .pickerStyle(.segmented)

                Toggle("IMU 重力自动旋转", isOn: Binding(get: { store.autoRotateEnable }, set: { store.bridge.setAutoRotateEnableValue($0) }))
                Toggle("方向锁定", isOn: Binding(get: { store.rotationLocked }, set: { store.bridge.setRotationLockedValue($0) }))
                Toggle("动态音量键（随方向自动对齐）", isOn: Binding(get: { store.dynamicVolumeKeys }, set: { store.bridge.setDynamicVolumeKeysValue($0) }))
                Toggle("旋转过渡动画", isOn: Binding(get: { store.rotationAnimation }, set: { store.bridge.setRotationAnimationValue($0) }))
                    .help("沿转向收拢和展开画面。开启系统“减少动态效果”时直接切换。")
                Toggle("旋转后自动适应窗口大小", isOn: $store.autoResizeWindowOnRotation)
            }

            Section("HiDPI 缩放倍率（11.1\" 3200×2000）") {
                HStack(spacing: 10) {
                    Button("2.0× 标准") { applyHiDpiScale(2.0) }
                    Button("3.1× 更大") { applyHiDpiScale(3.125) }
                    Button("3.3× 特大") { applyHiDpiScale(3.333) }
                }
                if !scaleStatus.isEmpty {
                    Text(scaleStatus)
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }
            }

            Section("环境光与电源行为") {
                Toggle("STK6B9X 自动亮度", isOn: Binding(
                    get: { telemetry.alsEnable },
                    set: { telemetry.setAlsEnable($0) }
                ))
                Toggle("熄屏保持联网", isOn: Binding(
                    get: { !telemetry.hallEnable },
                    set: { telemetry.setHallEnable(!$0) }
                ))
                Text("短按电源键或合盖时只关闭屏幕，Wi-Fi 和远程登录可继续使用。待机耗电会增加。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }
        }
        .formStyle(.grouped)
        .onAppear {
            telemetry.refreshSwitchesFromKernel()
            refreshScaleStatus()
        }
    }

    private func refreshScaleStatus() {
        let d = OPDPanelDisplayID()
        guard d != kCGNullDirectDisplay, let cur = CGDisplayCopyDisplayMode(d) else {
            scaleStatus = "未识别到内置屏幕"
            return
        }
        let w = cur.width, h = cur.height
        let eff = min(w, h) > 0 ? 2000.0 / Double(min(w, h)) : 0
        scaleStatus = String(format: "当前：%zux%zu pt @ %.0f Hz（有效 %.2f×）", w, h, cur.refreshRate, eff)
    }

    private func applyHiDpiScale(_ factor: Double) {
        let d = OPDPanelDisplayID()
        guard d != kCGNullDirectDisplay, let cur = CGDisplayCopyDisplayMode(d) else {
            scaleStatus = "未识别到内置屏幕"
            return
        }
        let landscape = cur.width >= cur.height
        let (tw, th): (Int, Int)
        if abs(factor - 2.0) < 0.05 {
            (tw, th) = landscape ? (1600, 1000) : (1000, 1600)
        } else if abs(factor - 3.125) < 0.05 {
            (tw, th) = landscape ? (1024, 640) : (640, 1024)
        } else {
            (tw, th) = landscape ? (960, 600) : (600, 960)
        }
        let opts = [kCGDisplayShowDuplicateLowResolutionModes: kCFBooleanTrue as Any] as CFDictionary
        guard let modes = CGDisplayCopyAllDisplayModes(d, opts) as? [CGDisplayMode] else { return }
        let targetHz = cur.refreshRate
        let best = modes.first { $0.width == tw && $0.height == th &&
            $0.pixelWidth == tw * 2 && $0.pixelHeight == th * 2 && abs($0.refreshRate - targetHz) < 0.5 }
        guard let best else {
            scaleStatus = "未找到 \(tw)×\(th) HiDPI 模式"
            return
        }
        var cfg: CGDisplayConfigRef?
        guard CGBeginDisplayConfiguration(&cfg) == .success, let cfg else { return }
        guard CGConfigureDisplayWithDisplayMode(cfg, d, best, nil) == .success else {
            CGCancelDisplayConfiguration(cfg)
            scaleStatus = "无法应用该显示模式"
            return
        }
        let err = CGCompleteDisplayConfiguration(cfg, .permanently)
        scaleStatus = err == .success ? String(format: "已切换至 %zux%zu pt @ %.0f Hz", tw, th, best.refreshRate) : "切换失败 err=\(err.rawValue)"
    }
}

// MARK: - 4. Power & System

@available(macOS 26.0, *)
struct TBPenAccessoryView: View {
    @ObservedObject var telemetry: OPDTelemetryStore
    var compact = false
    @ObservedObject var battery = TBPenBattery.shared

    var body: some View {
        let status = telemetry.penStatus
        let power = telemetry.penPower(battery)
        let reading = telemetry.readPenBattery
        HStack(spacing: 6) {
            Label(compact ? "手写笔" : status.position, systemImage: "pencil.tip")
            if compact {
                Text(!status.hasHall && !reading && power.level == nil ? telemetry.sample.tbPenText : status.position)
            }
            Spacer(minLength: 2)
            if reading || power.level != nil || !compact {
                if power.charging == true {
                    Image(systemName: "bolt.fill").foregroundStyle(.green).accessibilityLabel("正在充电")
                }
                Text(power.detail ?? "电量未知").monospacedDigit().layoutPriority(1)
            } else if compact && status.hasHall {
                Text(telemetry.pen ? "已开启" : "已关闭")
            }
            if compact { Image(systemName: "chevron.right").accessibilityHidden(true) }
        }
        .accessibilityElement(children: .combine)
        if !compact {
            if let strokes = status.strokes {
                Text(strokes).font(.caption.monospacedDigit()).foregroundStyle(.secondary)
            }
            Toggle("磁吸提示", isOn: $telemetry.penNotices)
                .toggleStyle(.switch).controlSize(.small)
            Toggle("读取蓝牙笔电量", isOn: $telemetry.readPenBattery)
                .toggleStyle(.switch).controlSize(.small)
            Text(reading ? "蓝牙 · \(battery.stateText)" : "用笔时可通过触控读取电量。开启后优先使用蓝牙，可能需要蓝牙权限。")
                .font(.caption).foregroundStyle(.secondary)
                .fixedSize(horizontal: false, vertical: true)
        }
    }
}

@available(macOS 26.0, *)
struct OPDPowerSystemSettingsView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var telemetry: OPDTelemetryStore
    @State private var unlockExpanded = true

    var body: some View {
        Form {
            Section("设备控制") {
                Toggle("手电筒", isOn: Binding(get: { telemetry.torch }, set: { telemetry.setAccessory("torch", $0) }))
                Toggle("双击亮屏", isOn: Binding(get: { telemetry.doubleTap }, set: { telemetry.setAccessory("doubleTap", $0) }))
                Toggle("手写笔", isOn: Binding(get: { telemetry.pen }, set: { telemetry.setAccessory("pen", $0) }))
                Toggle("熄屏保持联网", isOn: Binding(get: { !telemetry.hallEnable }, set: { telemetry.setHallEnable(!$0) }))
            }

            Section("手写笔") {
                TBPenAccessoryView(telemetry: telemetry)
            }

            Section("菜单栏状态指示") {
                Toggle("菜单栏显示精简功耗与温度", isOn: $telemetry.showMenuBarMetrics)
                Text("开启后每 3 秒采样一次功耗和温度，息屏时暂停。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }

            Section("触控锁屏与冷启自动登录") {
                HStack {
                    Text("冷开机自动登录（opd-unlockd）")
                    Spacer()
                    Text(store.unlockStore.autoLoginEnabled ? "已开启" : "未开启")
                        .foregroundStyle(store.unlockStore.autoLoginEnabled ? .green : .secondary)
                }
                Text("修改冷启自动登录请在终端执行 `sudo opd-unlock-ctl autologin on|off`。")
                    .font(.caption)
                    .foregroundStyle(.secondary)

                OPDUnlockControlCard(
                    unlockStore: store.unlockStore,
                    expanded: $unlockExpanded,
                    onDismissPanel: {}
                )
                .background(Color.black.opacity(0.62), in: RoundedRectangle(cornerRadius: 22, style: .continuous))
                .environment(\.colorScheme, .dark)
                .padding(.vertical, 4)
            }

        }
        .formStyle(.grouped)
        .onAppear {
            telemetry.refreshSwitchesFromKernel()
            store.unlockStore.refresh()
        }
    }
}
