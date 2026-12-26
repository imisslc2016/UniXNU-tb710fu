// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-side real-source Swift unit tests for OPDInteractionCore.swift:
//   1. Rotation normalization & Quartz <-> AppKit rect conversion
//   2. Adaptable window filtering (resizable, non-minimized, non-fullscreen, standard window)
//   3. Rotation window adaptation geometry (near-full, single-axis full, proportional, same-orientation, min floor)
//   4. Post-resize origin clamping when app enforces a larger minSize
//   5. Double-tap detector (native clickCount == 2, touch-synthesized clickCount == 1, jitter/timeout/triple-tap)
//   6. Focused input hit-testing with tolerance and empty-frame fallback
//   7. Multi-display orientation and window scoping
//   8. TB710FU pen Hall transitions and opt-in battery validity

import CoreGraphics
import Foundation

private var failures = 0

private func check(_ cond: Bool, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    if !cond {
        fputs("FAIL [\(file):\(line)]: \(msg)\n", stderr)
        failures += 1
    }
}

private func checkRect(_ a: CGRect?, _ b: CGRect, tol: CGFloat = 1.5, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    guard let a else {
        fputs("FAIL [\(file):\(line)]: \(msg) — got nil, expected \(b)\n", stderr)
        failures += 1
        return
    }
    let ok = abs(a.minX - b.minX) <= tol
        && abs(a.minY - b.minY) <= tol
        && abs(a.width - b.width) <= tol
        && abs(a.height - b.height) <= tol
    if !ok {
        fputs("FAIL [\(file):\(line)]: \(msg) — got \(a), expected \(b)\n", stderr)
        failures += 1
    }
}

@main
struct InteractionCoreSwiftTest {
    static func main() {
        testRotationAndCoords()
        testAdaptableWindowFilter()
        testWindowAdaptGeometry()
        testClampOriginAfterResize()
        testDoubleTapDetector()
        testPointMatchesFocusedInput()
        testMultiDisplayOrientationAndWindowScoping()
        testPenStatus()

        if failures > 0 {
            fputs("FAILED: interaction_core_swift_test (\(failures) failures)\n", stderr)
            exit(1)
        }
        print("PASS: interaction_core_swift_test (8/8 suites: rotation/coords + AX filter + adapt geometry + clamp + double-tap + hit-test + multi-display + pen)")
    }

    private static func testPenStatus() {
        let legacy = TBPenStatus("enabled=1 battery_source=nvt battery=87 charging=unknown")
        check(!legacy.hasHall && legacy.mask == nil && legacy.strokes == nil, "legacy pen status")
        let dual = TBPenStatus("hall_age_ms=500 hall_mask=3 tip_down=9 tip_up=8 light_down=2")
        check(dual.mask == 3 && dual.strokes != nil, "dual magnet and stroke counters")
        for line in ["hall_mask=3", "hall_mask=0 hall_age_ms=501", "hall_mask=2 hall_age_ms=-1",
                     "hall_mask=4 hall_age_ms=5", "hall_mask=-1 hall_age_ms=-1"] {
            check(TBPenStatus(line).mask == nil, "reject invalid Hall reading \(line)")
        }
        var notices = TBPenNotice()
        check(notices.update(mask: 3, charging: nil) == nil, "silent first reading")
        check(notices.update(mask: 0, charging: nil) != nil, "detach")
        check(notices.update(mask: 1, charging: nil) == "手写笔已吸附", "single sensor")
        for channel in 1...3 {
            let status = TBPenStatus("hall_age_ms=30 hall_mask=\(channel)")
            check(status.position == "已吸附", "either contact is enough for the docked indication")
            let power = TBPenPower(enabled: true, connected: true, level: 47, charging: nil, mask: channel)
            check(power.charging == nil && power.summary == "47%", "Hall is not a charging indication")
        }
        let stale = TBPenPower(enabled: true, connected: true, level: 47, charging: true, mask: nil)
        check(stale.charging == nil, "unknown magnetic state hides stale charging indications")
        check(notices.update(mask: 2, charging: nil) == nil, "no repeated attachment")
        check(notices.update(mask: 3, charging: nil) == nil, "settling does not repeat")
        check(notices.update(mask: 3, charging: true) == "手写笔正在充电", "late charging signal")
        check(notices.update(mask: 3, charging: true) == nil, "no repeated charge")
        check(notices.update(mask: nil, charging: nil) == nil, "missing is not detached")
        check(notices.update(mask: 0, charging: nil) == nil, "silent recovery")
        check(notices.update(mask: 3, charging: nil) == "手写笔已吸附", "dual attachment")
        for (enabled, connected) in [(false, true), (true, false)] {
            let power = TBPenPower(enabled: enabled, connected: connected, level: 72, charging: true, mask: 3)
            check(power.level == nil && power.charging == nil, "ignore stale battery after opt-out or disconnect")
        }
        for level in [nil, -1, 101, 255] as [Int?] {
            let power = TBPenPower(enabled: true, connected: true, level: level, charging: nil, mask: 3)
            check(power.summary == "电量未知", "invalid battery cannot imply empty or charging")
        }
        let empty = TBPenPower(enabled: true, connected: true, level: 0, charging: true, mask: 0)
        check(empty.summary == "0%", "real zero, no lingering charge after detach")
        let full = TBPenPower(enabled: true, connected: true, level: 100, charging: nil, mask: 3)
        check(full.summary == "100%", "full battery alone cannot imply active charging")
        testPenBatterySources()
    }

    private static func testPenBatterySources() {
        let start = ContinuousClock.now
        func frame(_ samples: Int, _ value: Int, type: Int? = nil, age: Int = 0,
                   source: String = "nvt", visible: Int = 1, mask: Int = 0) -> TBPenStatus {
            let model = type.map { " pen_type=\($0)" } ?? ""
            return TBPenStatus("enabled=1 in_range=\(visible) samples=\(samples) age_ms=\(age) " +
                "battery_source=\(source) battery=\(value) hall_mask=\(mask) hall_age_ms=1" + model)
        }
        for type in [1, 2, 3, 5, 6] {
            var nvt = TBPenNVT()
            nvt.observe(frame(1, 1, type: type, age: 39), at: start)
            check(nvt.current(at: start)?.level == 1, "identified Bluetooth model may report one percent")
        }
        for bad in [frame(1, 0, type: 5), frame(1, 101, type: 5), frame(1, 70, type: 5, age: 40),
                    frame(1, 70, type: 5, source: "unknown"), frame(1, 70, type: 5, visible: 0),
                    TBPenStatus("enabled=0 pen_type=5 battery_source=nvt battery=70 age_ms=1 in_range=1")] {
            var nvt = TBPenNVT()
            nvt.observe(bad, at: start)
            check(nvt.current(at: start) == nil, "reject absent, stale, disabled or invalid readings")
        }
        for type in [4, 7, 0, 8, 255] {
            var nvt = TBPenNVT()
            nvt.observe(frame(1, 70, type: type), at: start)
            nvt.observe(frame(2, 70, type: type), at: start + .seconds(1))
            check(nvt.current(at: start + .seconds(1)) == nil, "exclude non-percentage pen type \(type)")
        }
        for type in [nil, -1] as [Int?] {
            var nvt = TBPenNVT()
            nvt.observe(frame(1, 1, type: type), at: start)
            nvt.observe(frame(2, 1, type: type), at: start + .seconds(1))
            check(nvt.current(at: start + .seconds(1)) == nil, "do not turn a low flag into one percent")
            nvt.observe(frame(3, 70, type: type), at: start + .seconds(2))
            nvt.observe(frame(3, 70, type: type), at: start + .seconds(2))
            check(nvt.current(at: start + .seconds(2)) == nil, "same packet is not a second observation")
            nvt.observe(frame(4, 69, type: type), at: start + .seconds(3))
            check(nvt.current(at: start + .seconds(3)) == nil, "changed level restarts confirmation")
            nvt.observe(frame(5, 69, type: type), at: start + .seconds(4))
            let estimate = nvt.current(at: start + .seconds(4))
            check(estimate?.level == 69 && estimate?.source == "触控估计", "confirmed legacy estimate")
            nvt.observe(frame(1, 69, type: type), at: start + .seconds(5))
            check(nvt.current(at: start + .seconds(5)) == nil, "counter reset clears the old reading")
        }
        var nvt = TBPenNVT()
        nvt.observe(frame(10, 70, type: 5), at: start)
        let live = nvt.current(at: start)
        let ble = TBPenPower(enabled: true, connected: true, level: 0, charging: nil, mask: 0, nvt: live)
        check(ble.detail == "0% · 蓝牙", "valid Bluetooth zero takes precedence")
        let fallback = TBPenPower(enabled: true, connected: true, level: nil, charging: nil, mask: 0, nvt: live)
        check(fallback.detail == "70% · 笔上报" && fallback.charging == nil, "fresh panel fallback")
        var duplicate = nvt
        duplicate.observe(frame(10, 70, type: 5), at: start + .seconds(4))
        check(duplicate.current(at: start + .seconds(4)) == nil, "repeat polling cannot refresh the same sample")
        var switched = nvt
        switched.observe(frame(11, 70, type: -1), at: start + .seconds(1))
        check(switched.current(at: start + .seconds(1)) == nil, "do not inherit confidence after losing type")
        switched.observe(frame(12, 70, type: -1), at: start + .seconds(2))
        check(switched.current(at: start + .seconds(2))?.source == "触控估计", "unknown type needs new evidence")
        nvt.observe(frame(10, 0, type: -1, visible: 0), at: start + .seconds(1))
        check(nvt.current(at: start + .seconds(1)) == nil, "hide a departed pen while away from the dock")
        nvt.observe(frame(10, 0, type: -1, visible: 0, mask: 1), at: start + .seconds(3))
        let past = TBPenPower(enabled: false, connected: false, level: 5, charging: true, mask: 1,
                              nvt: nvt.current(at: start + .seconds(119)))
        check(past.detail == "上次 70% · 笔上报" && past.charging == nil, "dock uses labelled history")
        check(nvt.current(at: start + .seconds(120)) == nil, "history age includes time before docking")
        var replaced = nvt
        replaced.observe(frame(11, 0, type: 6, visible: 0, mask: 1), at: start + .seconds(4))
        check(replaced.current(at: start + .seconds(4)) == nil, "different model invalidates history")
        nvt.observe(frame(10, 0, visible: 0), at: start + .seconds(4))
        nvt.observe(frame(10, 0, visible: 0, mask: 3), at: start + .seconds(5))
        check(nvt.current(at: start + .seconds(5)) == nil, "redocking cannot revive a detached pen")

        var notice = TBPenNotice()
        _ = notice.update(mask: 0, charging: nil, now: start)
        _ = notice.update(mask: 1, charging: nil, now: start)
        check(notice.update(mask: 3, charging: nil, hasLevel: true, now: start + .seconds(2)) == "手写笔电量",
              "allow one delayed battery reading")
        check(notice.update(mask: 3, charging: nil, hasLevel: true, now: start + .seconds(3)) == nil,
              "no repeated battery notifications")
        _ = notice.update(mask: 0, charging: nil, now: start + .seconds(4))
        check(notice.update(mask: 0, charging: nil, hasLevel: true, now: start + .seconds(15)) == nil,
              "no surprise notice far from a transition")
    }

    private static func testRotationAndCoords() {
        check(opdNormalizeRotationDeg(0) == 0, "norm 0")
        check(opdNormalizeRotationDeg(90) == 90, "norm 90")
        check(opdNormalizeRotationDeg(180) == 180, "norm 180")
        check(opdNormalizeRotationDeg(270) == 270, "norm 270")
        check(opdNormalizeRotationDeg(-90) == 270, "norm -90")
        check(opdNormalizeRotationDeg(450) == 90, "norm 450")

        check(opdIsLandscapeRotation(0), "0 is landscape")
        check(!opdIsLandscapeRotation(90), "90 is portrait")
        check(opdIsLandscapeRotation(180), "180 is landscape")
        check(!opdIsLandscapeRotation(270), "270 is portrait")

        let q = CGRect(x: 100, y: 24, width: 1000, height: 700)
        let ak = opdQuartzToAppKitRect(q, primaryScreenMaxY: 840)
        checkRect(ak, CGRect(x: 100, y: 116, width: 1000, height: 700), "quartz -> appkit")
        let back = opdAppKitToQuartzRect(ak, primaryScreenMaxY: 840)
        checkRect(back, q, "appkit -> quartz roundtrip")

        let landVF = CGRect(x: 0, y: 60, width: 1260, height: 756)
        let portVF = CGRect(x: 0, y: 60, width: 840, height: 1176)
        check(opdShouldTriggerRotationAdapt(oldDeg: 0, newDeg: 90, oldVisible: landVF, newVisible: portVF), "0->90 triggers")
        check(!opdShouldTriggerRotationAdapt(oldDeg: 0, newDeg: 0, oldVisible: landVF, newVisible: CGRect(x: 0, y: 50, width: 1008, height: 600)), "same deg scale change ignored")
    }

    private static func testAdaptableWindowFilter() {
        check(opdIsAdaptableWindow(role: "AXWindow", subrole: "AXStandardWindow", isMinimized: false, isFullScreen: false, isSizeSettable: true), "standard resizable")
        check(opdIsAdaptableWindow(role: "AXWindow", subrole: "", isMinimized: false, isFullScreen: false, isSizeSettable: true), "empty subrole resizable")
        check(!opdIsAdaptableWindow(role: "AXWindow", subrole: "AXStandardWindow", isMinimized: false, isFullScreen: false, isSizeSettable: false), "fixed size rejected")
        check(!opdIsAdaptableWindow(role: "AXWindow", subrole: "AXStandardWindow", isMinimized: true, isFullScreen: false, isSizeSettable: true), "minimized rejected")
        check(!opdIsAdaptableWindow(role: "AXWindow", subrole: "AXStandardWindow", isMinimized: false, isFullScreen: true, isSizeSettable: true), "fullscreen rejected")
        check(!opdIsAdaptableWindow(role: "AXWindow", subrole: "AXDialog", isMinimized: false, isFullScreen: false, isSizeSettable: true), "dialog rejected")
        check(!opdIsAdaptableWindow(role: "AXWindow", subrole: "AXFloatingWindow", isMinimized: false, isFullScreen: false, isSizeSettable: true), "floating rejected")
        check(!opdIsAdaptableWindow(role: "AXSheet", subrole: "AXStandardWindow", isMinimized: false, isFullScreen: false, isSizeSettable: true), "sheet rejected")
    }

    private static func testWindowAdaptGeometry() {
        let landVF = CGRect(x: 0, y: 60, width: 1260, height: 756)
        let portVF = CGRect(x: 0, y: 60, width: 840, height: 1176)

        // 1. Near-full window fills new visible frame in both directions
        let nearFullLand = CGRect(x: 8, y: 66, width: 1244, height: 740)
        checkRect(opdComputeAdaptedWindowFrame(current: nearFullLand, oldVisible: landVF, newVisible: portVF), portVF, "near-full land -> port")
        checkRect(opdComputeAdaptedWindowFrame(current: portVF, oldVisible: portVF, newVisible: landVF), landVF, "full port -> land")

        // 2. Same-orientation (90 <-> 270): in-bounds stays nil, out-of-bounds clamps
        let mid = CGRect(x: 200, y: 120, width: 600, height: 500)
        check(opdComputeAdaptedWindowFrame(current: mid, oldVisible: landVF, newVisible: landVF) == nil, "same orient in-bounds unchanged")
        let oob = CGRect(x: 900, y: 120, width: 600, height: 500)
        checkRect(opdComputeAdaptedWindowFrame(current: oob, oldVisible: landVF, newVisible: landVF), CGRect(x: 660, y: 120, width: 600, height: 500), "same orient oob clamped")

        // 3. Single-axis near-full width: stays full width, height scales proportionally
        let wideOnly = CGRect(x: 0, y: 400, width: 1260, height: 378) // ratioH = 0.5
        if let adapted = opdComputeAdaptedWindowFrame(current: wideOnly, oldVisible: landVF, newVisible: portVF) {
            check(abs(adapted.width - 840) <= 1, "wideOnly stays full width: \(adapted)")
            check(abs(adapted.height - 588) <= 2, "wideOnly scales height to 50%: \(adapted)")
            check(adapted.minX >= portVF.minX && adapted.maxX <= portVF.maxX && adapted.minY >= portVF.minY && adapted.maxY <= portVF.maxY, "wideOnly inside portVF")
        } else {
            check(false, "wideOnly should adapt")
        }

        // 4. Centered non-full window preserves centered alignment and scales cleanly
        let centered = CGRect(x: 315, y: 249, width: 630, height: 378) // 50% x 50%, centered
        if let adapted = opdComputeAdaptedWindowFrame(current: centered, oldVisible: landVF, newVisible: portVF) {
            check(abs(adapted.width - 420) <= 2 && abs(adapted.height - 588) <= 2, "centered 50% scaled: \(adapted)")
            check(abs(adapted.midX - portVF.midX) <= 2 && abs(adapted.midY - portVF.midY) <= 2, "centered stays centered: \(adapted)")
        } else {
            check(false, "centered should adapt")
        }

        // 5. Left-docked window stays left-docked
        let leftWin = CGRect(x: 0, y: 60, width: 630, height: 756) // 50% x 100%, left
        if let adapted = opdComputeAdaptedWindowFrame(current: leftWin, oldVisible: landVF, newVisible: portVF) {
            check(abs(adapted.minX - 0) <= 1, "leftWin stays left: \(adapted)")
            check(abs(adapted.height - 1176) <= 1, "leftWin stays full height: \(adapted)")
        } else {
            check(false, "leftWin should adapt")
        }

        // 6. Small window avoids getting crushed below min floor (360x320)
        let smallPort = CGRect(x: 170, y: 400, width: 500, height: 400) // ratioH = 400/1176 = 0.34 -> 257 < 320
        if let adapted = opdComputeAdaptedWindowFrame(current: smallPort, oldVisible: portVF, newVisible: landVF) {
            check(adapted.height >= 320, "small window height floor respected: \(adapted)")
        } else {
            check(false, "smallPort should adapt")
        }
    }

    private static func testClampOriginAfterResize() {
        let vf = CGRect(x: 0, y: 60, width: 672, height: 924)
        // Fits cleanly -> nil
        check(opdClampOriginAfterResize(actual: CGRect(x: 10, y: 100, width: 600, height: 500), targetVisible: vf) == nil, "fits cleanly -> nil")
        // Overflows right edge due to minSize
        if let pt = opdClampOriginAfterResize(actual: CGRect(x: 200, y: 100, width: 600, height: 500), targetVisible: vf) {
            check(abs(pt.x - 72) <= 1 && abs(pt.y - 100) <= 1, "right overflow pushed left: \(pt)")
        } else {
            check(false, "right overflow should clamp")
        }
        // Wider than visible frame -> pin left edge at minX
        if let pt = opdClampOriginAfterResize(actual: CGRect(x: 50, y: 100, width: 720, height: 500), targetVisible: vf) {
            check(abs(pt.x - 0) <= 1, "wider than screen pinned left: \(pt)")
        } else {
            check(false, "wider than screen should clamp")
        }
    }

    private static func testDoubleTapDetector() {
        var det = OPDDoubleTapDetector()
        // Native clickCount == 2
        check(!det.recordMouseDown(timestamp: 1.00, location: CGPoint(x: 100, y: 200), clickCount: 1), "native 1st click")
        check(det.recordMouseDown(timestamp: 1.15, location: CGPoint(x: 102, y: 198), clickCount: 2), "native 2nd click")
        // Triple click does not re-trigger
        check(!det.recordMouseDown(timestamp: 1.28, location: CGPoint(x: 102, y: 198), clickCount: 3), "triple click ignored")

        // Touch-synthesized clickCount == 1 pair within interval & jitter tolerance
        check(!det.recordMouseDown(timestamp: 2.00, location: CGPoint(x: 300, y: 400), clickCount: 1), "touch 1st tap")
        check(det.recordMouseDown(timestamp: 2.22, location: CGPoint(x: 314, y: 412), clickCount: 1), "touch 2nd tap (18.4pt jitter)")
        // Immediate 3rd tap starts a fresh sequence (not another double tap)
        check(!det.recordMouseDown(timestamp: 2.38, location: CGPoint(x: 314, y: 412), clickCount: 1), "touch 3rd tap resets")

        // Too far apart in distance
        det.reset()
        check(!det.recordMouseDown(timestamp: 3.00, location: CGPoint(x: 100, y: 100), clickCount: 1), "far 1st")
        check(!det.recordMouseDown(timestamp: 3.15, location: CGPoint(x: 160, y: 100), clickCount: 1), "far 2nd rejected")

        // Too slow
        det.reset()
        check(!det.recordMouseDown(timestamp: 4.00, location: CGPoint(x: 100, y: 100), clickCount: 1, maxInterval: 0.40), "slow 1st")
        check(!det.recordMouseDown(timestamp: 4.55, location: CGPoint(x: 101, y: 100), clickCount: 1, maxInterval: 0.40), "slow 2nd rejected")

        // Reset cancels pending tap
        det.reset()
        check(!det.recordMouseDown(timestamp: 5.00, location: CGPoint(x: 100, y: 100), clickCount: 1), "reset 1st")
        det.reset()
        check(!det.recordMouseDown(timestamp: 5.10, location: CGPoint(x: 100, y: 100), clickCount: 1), "after reset 2nd")
    }

    private static func testPointMatchesFocusedInput() {
        let box = CGRect(x: 200, y: 600, width: 400, height: 36)
        check(opdPointMatchesFocusedInput(clickPoint: CGPoint(x: 350, y: 618), focusedFrame: box), "inside box")
        check(opdPointMatchesFocusedInput(clickPoint: CGPoint(x: 190, y: 644), focusedFrame: box, tolerance: 16), "within tolerance")
        check(!opdPointMatchesFocusedInput(clickPoint: CGPoint(x: 50, y: 100), focusedFrame: box, tolerance: 16), "outside box")
        check(opdPointMatchesFocusedInput(clickPoint: CGPoint(x: 50, y: 100), focusedFrame: .zero), "empty frame allowed")
    }

    private static func testMultiDisplayOrientationAndWindowScoping() {
        // Internal panel to the left and below the external main display.
        let panel = CGRect(x: -1600, y: -180, width: 1600, height: 1000)
        check(opdTouchPosition(x: 0, y: 0, screen: panel) == CGPoint(x: -1600, y: 820),
              "top-left origin must follow the internal panel")
        check(opdTouchPosition(x: 1, y: 1, screen: panel) == CGPoint(x: 0, y: -180),
              "bottom-right must retain the negative desktop origin")
        for deg in [0, 90, 180, 270] {
            let landscape = opdIsLandscapeRotation(deg)
            let frame = CGRect(x: landscape ? -1600 : -1000, y: -180,
                               width: landscape ? 1600 : 1000, height: landscape ? 1000 : 1600)
            let center = opdTouchPosition(x: 0.5, y: 0.5, screen: frame)
            check(center == CGPoint(x: frame.midX, y: frame.midY), "panel center")
            let quartz = opdAppKitToQuartzRect(frame, primaryScreenMaxY: 1080)
            checkRect(opdQuartzToAppKitRect(quartz, primaryScreenMaxY: 1080), frame,
                      "Quartz origin must be the external main screen")
            let inside = CGRect(x: -900, y: 100, width: 700, height: 500)
            let outside = CGRect(x: 100, y: 100, width: 1400, height: 900)
            let spanning = CGRect(x: -200, y: 100, width: 1200, height: 600)
            check(opdShouldAdaptWindowOnBuiltinRotation(windowFrameAppKit: inside, builtinScreenFrame: frame),
                  "tablet window must adapt")
            for other in [outside, spanning, CGRect.zero] {
                check(!opdShouldAdaptWindowOnBuiltinRotation(windowFrameAppKit: other, builtinScreenFrame: frame),
                      "external or empty window must stay unchanged")
            }
        }
    }
}
