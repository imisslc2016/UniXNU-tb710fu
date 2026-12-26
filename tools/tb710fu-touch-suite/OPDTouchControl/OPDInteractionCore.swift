// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure, zero-AppKit geometry & interaction logic shared by:
//   - OPDRotationWindowAdapter (auto-adapt active resizable window after rotation)
//   - OPDFocusMonitor (double-tap focused input area to show virtual keyboard)
//   - Host-side Gate C unit tests (tests/interaction_core_swift_test.swift)

import CoreGraphics
import Foundation

// MARK: - Display Rotation & Coordinate Helpers

public func opdNormalizeRotationDeg(_ deg: Int) -> Int {
    let m = ((deg % 360) + 360) % 360
    switch m {
    case 45..<135:  return 90
    case 135..<225: return 180
    case 225..<315: return 270
    default:        return 0
    }
}

public func opdIsLandscapeRotation(_ deg: Int) -> Bool {
    opdNormalizeRotationDeg(deg) % 180 == 0
}

/// Converts a Quartz global top-left-origin rect to AppKit global bottom-left-origin coordinates.
/// `primaryScreenMaxY` is the height (`frame.maxY`) of the primary display (`NSScreen.screens.first`).
public func opdQuartzToAppKitRect(_ quartzRect: CGRect, primaryScreenMaxY: CGFloat) -> CGRect {
    guard !quartzRect.isNull else { return .zero }
    return CGRect(
        x: quartzRect.origin.x,
        y: primaryScreenMaxY - quartzRect.origin.y - quartzRect.size.height,
        width: quartzRect.size.width,
        height: quartzRect.size.height
    )
}

/// Converts an AppKit global bottom-left-origin rect to Quartz global top-left-origin coordinates.
public func opdAppKitToQuartzRect(_ appKitRect: CGRect, primaryScreenMaxY: CGFloat) -> CGRect {
    guard !appKitRect.isNull else { return .zero }
    return CGRect(
        x: appKitRect.origin.x,
        y: primaryScreenMaxY - appKitRect.origin.y - appKitRect.size.height,
        width: appKitRect.size.width,
        height: appKitRect.size.height
    )
}

/// Touch coordinates arrive top-down relative to the panel. AppKit positions
/// are global and can be negative when an external display is the main one.
public func opdTouchPosition(x: Double, y: Double, screen: CGRect) -> CGPoint {
    CGPoint(x: screen.minX + x * screen.width, y: screen.maxY - y * screen.height)
}

/// Preserve windows on an external monitor when the tablet rotates or when
/// the keyboard moves. Both rectangles must use the same AppKit coordinates.
public func opdShouldAdaptWindowOnBuiltinRotation(
    windowFrameAppKit: CGRect, builtinScreenFrame: CGRect
) -> Bool {
    guard !windowFrameAppKit.isEmpty, !builtinScreenFrame.isEmpty else { return false }
    let visible = windowFrameAppKit.intersection(builtinScreenFrame)
    guard !visible.isEmpty else { return false }
    let ratio = visible.width * visible.height / (windowFrameAppKit.width * windowFrameAppKit.height)
    if ratio != 0.5 { return ratio > 0.5 }
    return builtinScreenFrame.contains(CGPoint(x: windowFrameAppKit.midX, y: windowFrameAppKit.midY))
}

// MARK: - Active Window Rotation Adaptation

public func opdIsAdaptableWindow(
    role: String,
    subrole: String,
    isMinimized: Bool,
    isFullScreen: Bool,
    isSizeSettable: Bool
) -> Bool {
    guard isSizeSettable, !isMinimized, !isFullScreen else { return false }
    if !role.isEmpty && role != "AXWindow" { return false }
    if !subrole.isEmpty && subrole != "AXStandardWindow" { return false }
    return true
}

public func opdShouldTriggerRotationAdapt(
    oldDeg: Int,
    newDeg: Int,
    oldVisible: CGRect,
    newVisible: CGRect
) -> Bool {
    guard oldVisible.width >= 200, oldVisible.height >= 200,
          newVisible.width >= 200, newVisible.height >= 200 else {
        return false
    }
    return opdNormalizeRotationDeg(oldDeg) != opdNormalizeRotationDeg(newDeg)
}

/// Computes the adapted frame for a resizable window (in a uniform coordinate space such as AppKit)
/// when the display rotates from `oldVisible` to `newVisible`.
/// Returns `nil` if the window already matches the target within `2 pt` on every edge.
public func opdComputeAdaptedWindowFrame(
    current: CGRect,
    oldVisible: CGRect,
    newVisible: CGRect
) -> CGRect? {
    guard current.width >= 40, current.height >= 40,
          oldVisible.width >= 200, oldVisible.height >= 200,
          newVisible.width >= 200, newVisible.height >= 200 else {
        return nil
    }

    let sameDims = abs(oldVisible.width - newVisible.width) <= 4.0
        && abs(oldVisible.height - newVisible.height) <= 4.0

    let targetW: CGFloat
    let targetH: CGFloat
    let targetX: CGFloat
    let targetY: CGFloat

    if sameDims {
        // Same-orientation rotation (e.g. 90 <-> 270 or 0 <-> 180): keep frame unless out of bounds.
        let tol: CGFloat = 2.0
        let fits = current.minX >= newVisible.minX - tol
            && current.maxX <= newVisible.maxX + tol
            && current.minY >= newVisible.minY - tol
            && current.maxY <= newVisible.maxY + tol
        if fits { return nil }
        targetW = round(min(current.width, newVisible.width))
        targetH = round(min(current.height, newVisible.height))
        targetX = round(min(max(current.minX, newVisible.minX), newVisible.maxX - targetW))
        targetY = round(min(max(current.minY, newVisible.minY), newVisible.maxY - targetH))
    } else {
        let ratioW = min(max(current.width / oldVisible.width, 0.0), 1.5)
        let ratioH = min(max(current.height / oldVisible.height, 0.0), 1.5)
        let nearFullW = ratioW >= 0.90 || current.width >= oldVisible.width - 24.0
        let nearFullH = ratioH >= 0.86 || current.height >= oldVisible.height - 24.0
        let nearFullBoth = (ratioW >= 0.88 && ratioH >= 0.82)
            || (current.width >= oldVisible.width - 24.0 && current.height >= oldVisible.height - 24.0)

        if nearFullBoth {
            targetW = round(newVisible.width)
            targetH = round(newVisible.height)
            targetX = round(newVisible.minX)
            targetY = round(newVisible.minY)
        } else {
            let minW = min(newVisible.width, min(current.width, 360.0))
            let minH = min(newVisible.height, min(current.height, 320.0))

            if nearFullW {
                targetW = round(newVisible.width)
                let scaledH = round(newVisible.height * min(ratioH, 1.0))
                targetH = min(round(newVisible.height), max(scaledH, round(minH)))
            } else if nearFullH {
                targetH = round(newVisible.height)
                let scaledW = round(newVisible.width * min(ratioW, 1.0))
                targetW = min(round(newVisible.width), max(scaledW, round(minW)))
            } else {
                let scaledW = round(newVisible.width * min(ratioW, 1.0))
                let scaledH = round(newVisible.height * min(ratioH, 1.0))
                targetW = min(round(newVisible.width), max(scaledW, round(minW)))
                targetH = min(round(newVisible.height), max(scaledH, round(minH)))
            }

            let oldSlackX = oldVisible.width - current.width
            let oldSlackY = oldVisible.height - current.height
            let relX: CGFloat = oldSlackX > 1.0
                ? min(max((current.minX - oldVisible.minX) / oldSlackX, 0.0), 1.0)
                : 0.5
            let relY: CGFloat = oldSlackY > 1.0
                ? min(max((current.minY - oldVisible.minY) / oldSlackY, 0.0), 1.0)
                : 0.5

            let newSlackX = max(0.0, newVisible.width - targetW)
            let newSlackY = max(0.0, newVisible.height - targetH)
            targetX = round(min(max(newVisible.minX + relX * newSlackX, newVisible.minX), newVisible.maxX - targetW))
            targetY = round(min(max(newVisible.minY + relY * newSlackY, newVisible.minY), newVisible.maxY - targetH))
        }
    }

    let result = CGRect(x: targetX, y: targetY, width: targetW, height: targetH)
    if abs(result.minX - current.minX) < 2.0
        && abs(result.minY - current.minY) < 2.0
        && abs(result.width - current.width) < 2.0
        && abs(result.height - current.height) < 2.0 {
        return nil
    }
    return result
}

/// After attempting to resize a window, an app may enforce a larger `minSize` than requested.
/// Returns a clamped origin (keeping the top-left / visible portion on screen) if `actual`
/// overflows `targetVisible` by more than `2 pt`.
public func opdClampOriginAfterResize(actual: CGRect, targetVisible: CGRect) -> CGPoint? {
    guard actual.width >= 1, actual.height >= 1,
          targetVisible.width >= 1, targetVisible.height >= 1 else {
        return nil
    }
    let clampedX: CGFloat
    if actual.width >= targetVisible.width {
        clampedX = targetVisible.minX
    } else {
        clampedX = min(max(actual.minX, targetVisible.minX), targetVisible.maxX - actual.width)
    }

    let clampedY: CGFloat
    if actual.height >= targetVisible.height {
        // In AppKit coords, maxY is the top edge (title bar); keep top edge pinned at visible maxY.
        clampedY = targetVisible.maxY - actual.height
    } else {
        clampedY = min(max(actual.minY, targetVisible.minY), targetVisible.maxY - actual.height)
    }

    let rx = round(clampedX)
    let ry = round(clampedY)
    if abs(rx - actual.minX) < 2.0 && abs(ry - actual.minY) < 2.0 {
        return nil
    }
    return CGPoint(x: rx, y: ry)
}

// MARK: - Double-Tap Focused Input Detection

/// Detects double-taps from both native `clickCount >= 2` mouse events and touch-synthesized
/// rapid `clickCount == 1` leftMouseDown pairs (with finger jitter tolerance).
public struct OPDDoubleTapDetector {
    private var lastDownTime: Double = -1.0
    private var lastDownLocation: CGPoint = .zero

    public init() {}

    public mutating func reset() {
        lastDownTime = -1.0
        lastDownLocation = .zero
    }

    public mutating func recordMouseDown(
        timestamp: Double,
        location: CGPoint,
        clickCount: Int,
        maxInterval: Double = 0.45,
        maxDistance: CGFloat = 28.0
    ) -> Bool {
        if clickCount >= 2 {
            reset()
            return clickCount == 2
        }
        let dt = timestamp - lastDownTime
        let dist = hypot(location.x - lastDownLocation.x, location.y - lastDownLocation.y)
        if lastDownTime >= 0.0 && dt >= 0.02 && dt <= maxInterval && dist <= maxDistance {
            reset()
            return true
        }
        lastDownTime = timestamp
        lastDownLocation = location
        return false
    }
}

/// Checks whether a click point lies inside (or within `tolerance` of) the focused input element frame.
/// If the element reports an empty/unknown frame, returns `true` so custom inputs without AX geometry still work.
public func opdPointMatchesFocusedInput(
    clickPoint: CGPoint,
    focusedFrame: CGRect,
    tolerance: CGFloat = 16.0
) -> Bool {
    if focusedFrame.isNull || focusedFrame.isEmpty || focusedFrame.width <= 1.0 || focusedFrame.height <= 1.0 {
        return true
    }
    return focusedFrame.insetBy(dx: -tolerance, dy: -tolerance).contains(clickPoint)
}

// Hall measures proximity. The tablet's PenService uses the touch-panel
// level for Bluetooth pen models and a different low flag for capacitive pens.
struct TBPenStatus: Equatable {
    let hasHall: Bool
    let mask: Int?
    let strokes: String?
    let enabled: Bool
    let inRange: Bool
    let penType: Int
    let samples: UInt32?
    let ageMs: Int
    let nvtLevel: Int?

    var supportsPercent: Bool { [1, 2, 3, 5, 6].contains(penType) }

    init(_ line: String = "") {
        var fields: [Substring: Substring] = [:]
        for token in line.split(whereSeparator: { $0.isWhitespace }) {
            let pair = token.split(separator: "=", maxSplits: 1, omittingEmptySubsequences: false)
            if pair.count == 2 { fields[pair[0]] = pair[1] }
        }
        enabled = fields["enabled"] == "1"
        inRange = fields["in_range"] == "1"
        penType = Int(fields["pen_type"] ?? "-1") ?? -2
        samples = UInt32(fields["samples"] ?? "")
        ageMs = Int(fields["age_ms"] ?? "") ?? -1
        if enabled, inRange, fields["battery_source"] == "nvt", (0..<40).contains(ageMs),
           let value = Int(fields["battery"] ?? ""), (1...100).contains(value) {
            nvtLevel = value
        } else {
            nvtLevel = nil
        }
        hasHall = fields["hall_mask"] != nil
        if let age = Int(fields["hall_age_ms"] ?? ""), (0...500).contains(age),
           let value = Int(fields["hall_mask"] ?? ""), (0...3).contains(value) {
            mask = value
        } else {
            mask = nil
        }
        if let down = UInt32(fields["tip_down"] ?? ""),
           let up = UInt32(fields["tip_up"] ?? ""),
           let light = UInt32(fields["light_down"] ?? "") {
            strokes = "落笔 \(down) · 抬笔 \(up) · 首帧低压 \(light)"
        } else {
            strokes = nil
        }
    }

    var position: String {
        switch mask {
        case 0: return "未吸附"
        // OOS7 HALL_DOCKED is true when either active-low sensor is near.
        // A single asserted channel is normal. It says nothing about charging.
        case 1, 2, 3: return "已吸附"
        default: return "磁吸状态未知"
        }
    }
}

struct TBPenNVT {
    struct Reading {
        let level: Int
        let type: Int
        let at: ContinuousClock.Instant
        var historical = false
        var source: String { type == -1 ? "触控估计" : "笔上报" }
    }

    private var previous = TBPenStatus()
    private var confirmed: Reading?
    private var candidate: Reading?
    private var docked = false

    // A new in-range session may belong to another pen of the same model.
    // Retain the last level across the short gap from leaving the surface
    // until docking. Never use this cache for a charging indication.
    mutating func observe(_ status: TBPenStatus, at now: ContinuousClock.Instant) {
        defer {
            previous = status
            if let mask = status.mask { docked = mask > 0 }
        }
        guard status.enabled, status.penType == -1 || status.supportsPercent else {
            confirmed = nil
            candidate = nil
            return
        }
        let detached = docked && status.mask == 0
        let restarted = (status.samples ?? UInt32.max) < (previous.samples ?? 0)
        if detached || restarted || (status.inRange && !previous.inRange) ||
            (status.penType != -1 && status.penType != previous.penType) {
            confirmed = nil
            candidate = nil
        }
        if let old = confirmed, now < old.at || now >= old.at + .seconds(120) { confirmed = nil }
        guard status.inRange else {
            candidate = nil
            return
        }
        guard let level = status.nvtLevel else {
            confirmed = nil
            candidate = nil
            return
        }
        if status.samples != nil, status.samples == previous.samples,
           status.penType == previous.penType, level == previous.nvtLevel { return }
        let next = Reading(level: level, type: status.penType, at: now - .milliseconds(status.ageMs))
        if status.supportsPercent {
            candidate = nil
            confirmed = next
            return
        }
        // Older builds may not identify the pen. A flag of 1 could mean
        // low battery on a capacitive pen. Re-reading one packet is not evidence.
        guard level >= 2, status.samples != nil else {
            candidate = nil
            confirmed = nil
            return
        }
        if let prior = candidate, prior.level == level,
           next.at >= prior.at, next.at < prior.at + .seconds(3) {
            confirmed = next
        } else {
            confirmed = nil
        }
        candidate = next
    }

    func current(at now: ContinuousClock.Instant) -> Reading? {
        guard var value = confirmed, value.at <= now, now < value.at + .seconds(120) else { return nil }
        if previous.inRange && now < value.at + .seconds(2) { return value }
        guard (previous.mask ?? 0) > 0 else { return nil }
        value.historical = true
        return value
    }
}

struct TBPenPower {
    let level: Int?
    let charging: Bool?
    let source: String?
    let historical: Bool

    init(enabled: Bool, connected: Bool, level: Int?, charging: Bool?, mask: Int?,
         nvt: TBPenNVT.Reading? = nil) {
        let valid = enabled && connected
        let ble: Int? = valid ? level.flatMap { (0...100).contains($0) ? $0 : nil } : nil
        self.level = ble ?? nvt?.level
        source = ble != nil ? "蓝牙" : nvt?.source
        historical = ble == nil && nvt?.historical == true
        self.charging = valid && (mask ?? 0) > 0 ? charging : nil
    }

    var detail: String? {
        guard let level, let source else { return nil }
        return (historical ? "上次 " : "") + "\(level)% · \(source)"
    }

    var summary: String {
        let value = level.map { "\($0)%" } ?? "电量未知"
        return charging == true ? "\(value) · 正在充电" : value
    }
}

struct TBPenNotice {
    private var previous: Int?
    private var wasCharging = false
    private var awaitingLevelUntil: ContinuousClock.Instant?

    // Establish a silent baseline on launch, wake, re-enable and after a stale
    // sample. The kernel has already debounced both sides of the attachment.
    mutating func update(mask: Int?, charging: Bool?, hasLevel: Bool = false,
                         now: ContinuousClock.Instant = ContinuousClock.now) -> String? {
        defer {
            self.previous = mask
            if charging != nil || (mask ?? 0) == 0 { wasCharging = charging == true }
        }
        guard let previous, let mask else {
            awaitingLevelUntil = nil
            return nil
        }
        if (previous == 0) != (mask == 0) {
            awaitingLevelUntil = hasLevel ? nil : now + .seconds(8)
            if mask == 0 { return "已取下手写笔" }
            return charging == true ? "手写笔正在充电" : "手写笔已吸附"
        }
        let late = hasLevel && awaitingLevelUntil.map { now < $0 } == true
        if hasLevel { awaitingLevelUntil = nil }
        if mask > 0 && charging == true && !wasCharging { return "手写笔正在充电" }
        return late ? "手写笔电量" : nil
    }
}
