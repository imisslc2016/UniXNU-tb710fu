// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real AppKit offscreen render, layout geometry, top-bar decoupling, non-blocking audio,
// CALayer highlight isolation, and IPC round-trip test.
// Links directly against production OPDKeyboardEngine, OPDKeyboardIPC, OPDKeyboardLayout,
// OPDQuickTypeEngine, OPDTopBarView, and OPDMultiTouchKeyView!

import AppKit
import AVFoundation
import CoreText
import Foundation
import QuartzCore

// Minimal shims for OPDTouchBridge / opdKbdPerfLog
func opdKbdPerfLog(_ msg: String) { _ = msg }

final class OPDTouchBridge {
    var sentReports: [(mods: UInt8, keys: [UInt8])] = []
    @discardableResult func sendKeyStateMods(_ mods: UInt8, keys: UnsafePointer<UInt8>?, count: UInt32) -> Bool {
        var arr: [UInt8] = []
        if let keys, count > 0 {
            for i in 0..<Int(count) { arr.append(keys[i]) }
        }
        sentReports.append((mods, arr))
        return true
    }
    @discardableResult func clearAllKeys() -> Bool {
        sentReports.append((0, []))
        return true
    }
    func emittedUsages() -> [UInt8] {
        var out: [UInt8] = []
        for r in sentReports {
            for k in r.keys where k != 0 { out.append(k) }
        }
        return out
    }
}

@MainActor
final class MockKeyboardDelegate: OPDKeyboardViewDelegate {
    var callouts: [(text: String, isFlick: Bool)] = []
    var bulkDeleteCount: Int = 0
    var typedUnicode: [String] = []
    var variantChoices: [OPDKeyVariant] = []
    var typedContexts: [String] = []
    func keyboardViewDidRequestDismiss() {}
    func keyboardViewDidRequestModeMenu(anchorRectInScreen: NSRect) {}
    func keyboardViewDidRequestGlobeTap() {}
    func keyboardViewDidRequestGlobePicker(anchorRectInScreen: NSRect) {}
    func keyboardViewDidRequestEmoji() {}
    func keyboardViewDidRequestDictation() {}
    func keyboardViewDidRequestPinchMorph(shrink: Bool) {}
    func keyboardViewDidUpdateTypedContext(_ text: String) { typedContexts.append(text) }
    func keyboardViewDidBulkDelete() { bulkDeleteCount += 1 }
    func keyboardViewDidTypeUnicodeText(_ text: String) { typedUnicode.append(text) }
    func keyboardViewDidShowVariants(_ variants: [OPDKeyVariant], selectedIndex: Int, anchorRectInScreen: NSRect) {
        variantChoices = variants
    }
    func keyboardViewDidHideVariants() { variantChoices.removeAll() }
    func keyboardViewDidShowCallout(text: String, isFlick: Bool, anchorRectInScreen: NSRect) {
        callouts.append((text, isFlick))
    }
    func keyboardViewDidHideCallout() {}
    func keyboardViewDidDragFloating(deltaScreen: NSPoint, ended: Bool) {}
}

func check(_ cond: Bool, _ msg: String) {
    if !cond {
        fputs("FAIL: \(msg)\n", stderr)
        exit(1)
    }
}

/// Pump main RunLoop in short slices until `pred()` holds or `timeout` expires.
/// Exits immediately on fast hosts while remaining immune to shared CI VM timer jitter.
@MainActor
func drainRunLoop(timeout: TimeInterval = 0.5, until pred: () -> Bool) {
    let deadline = Date().addingTimeInterval(timeout)
    while !pred() && Date() < deadline {
        RunLoop.current.run(mode: .default, before: Date().addingTimeInterval(0.005))
    }
}

@MainActor
func renderSnapshot(
    topBar: OPDTopBarView,
    keyView: OPDMultiTouchKeyView,
    size: NSSize,
    isDark: Bool,
    isFloating: Bool,
    backdropColor: NSColor,
    outPath: String
) {
    let container = NSView(frame: NSRect(origin: .zero, size: size))
    container.wantsLayer = true
    container.layer?.backgroundColor = backdropColor.cgColor

    let pal = OPDKeyboardPalette.resolve(isDark: isDark, isFloating: isFloating)
    let card = NSView(frame: NSRect(origin: .zero, size: size).insetBy(dx: 4, dy: 4))
    card.wantsLayer = true
    card.layer?.cornerRadius = isFloating ? 22 : 20
    card.layer?.backgroundColor = NSColor(srgbRed: pal.backdropTint.r, green: pal.backdropTint.g, blue: pal.backdropTint.b, alpha: pal.backdropTint.a).cgColor

    let tbH: CGFloat = isFloating ? 38 : 44
    let kvH = card.bounds.height - tbH
    topBar.frame = NSRect(x: 0, y: kvH, width: card.bounds.width, height: tbH)
    keyView.frame = NSRect(x: 0, y: 0, width: card.bounds.width, height: kvH)
    topBar.syncLayerNow()
    keyView.syncAllLayersNow()
    card.addSubview(topBar)
    card.addSubview(keyView)
    container.addSubview(card)

    guard let rep = container.bitmapImageRepForCachingDisplay(in: container.bounds) else {
        fatalError("Failed to allocate bitmapImageRep")
    }
    container.cacheDisplay(in: container.bounds, to: rep)
    guard let png = rep.representation(using: .png, properties: [:]) else {
        fatalError("Failed to encode PNG")
    }
    try! png.write(to: URL(fileURLWithPath: outPath))
}

// Exercise handleContactDown/Move/Up, not just the six-slot report composer.
// Only the final bridge is simulated. The keyboard, engine, layout, timers,
// held-state reconciliation and queued pulse callbacks are production code.
@MainActor
func testKeyboardContacts(_ view: OPDMultiTouchKeyView, _ bridge: OPDTouchBridge, _ delegate: MockKeyboardDelegate) {
    func point(_ key: String) -> NSPoint {
        guard let c = view.cells.first(where: { $0.spec.id == key }) else { fatalError("Missing key \(key)") }
        return NSPoint(x: c.frame.midX, y: c.frame.midY)
    }
    func down(_ id: Int, _ key: String) { view.injectSyntheticTouchDown(id: id, point: point(key)) }
    func up(_ id: Int, cancel: Bool = false) { view.injectSyntheticTouchUp(id: id, cancelled: cancel) }
    func fresh() {
        view.resetAllInputState(sendClear: false)
        view.clearTypedContext()
        bridge.sentReports.removeAll()
        delegate.typedUnicode.removeAll()
        delegate.typedContexts.removeAll()
    }
    func keyDowns() -> [UInt8] {
        var result: [UInt8] = [], previous: [UInt8] = []
        for report in bridge.sentReports {
            check(report.keys.count <= 6 && Set(report.keys).count == report.keys.count &&
                  !report.keys.contains(0), "Invalid non-modifier usage list \(report.keys)")
            result += report.keys.filter { !previous.contains($0) }
            previous = report.keys
        }
        return result
    }
    let names = ["a", "s", "d", "f", "g", "h"]
    let six: [UInt8] = [0x04, 0x16, 0x07, 0x09, 0x0A, 0x0B]
    view.inputSourceID = "test.english"
    view.isChineseActive = false
    view.keySoundEnabled = false
    fresh()
    for (index, name) in names.enumerated() { down(index, name) }
    check(bridge.sentReports.last?.keys == six && keyDowns() == six, "G7: six usages must coexist in one report")
    check(view.currentTypedContext == "asdfgh", "G7: held context must commit in arrival order")
    let count = bridge.sentReports.count
    down(6, "j")
    down(8, "bs")
    up(8)
    check(bridge.sentReports.count == count, "G7: seventh character evicted a held key")
    var remaining = six
    for index in [2, 5, 1, 0, 4, 3] {
        up(index, cancel: index == 2)
        remaining.removeAll { $0 == six[index] }
        check(bridge.sentReports.last?.keys == remaining, "G7: lift or cancellation dropped unrelated keys")
        if index == 2 {
            view.injectSyntheticTouchMove(id: 6, point: point("k"))
            up(6)
        }
    }
    check(keyDowns() == six && view.currentTypedContext == "asdfgh" && !view.hasActiveDirectContacts,
          "G7: duplicate key, seventh-key replay or leaked contact")
    down(7, "j")
    up(7)
    drainRunLoop { bridge.sentReports.last?.keys.isEmpty == true }
    check(keyDowns() == six + [0x0D] && view.currentTypedContext == "asdfghj", "G7: a new tap must work after overflow")

    fresh()
    down(20, "lshift")
    for (index, name) in names.enumerated() { down(index + 21, name) }
    check(bridge.sentReports.last?.keys == six && bridge.sentReports.last?.mods == OPDHidMod.shift,
          "G8: physical Shift consumed one of the six slots")
    up(20, cancel: true)
    check(bridge.sentReports.last?.keys == six && bridge.sentReports.last?.mods == 0,
          "G8: Shift cancellation released held letters")
    view.sendComboTap(mods: OPDHidMod.cmd, usage: OPDHidKey.space)
    check(bridge.sentReports.last?.keys == six && bridge.sentReports.last?.mods == 0,
          "G8: full-chord shortcut displaced a key or leaked Cmd")
    up(21)
    let five = Array(six.dropFirst())
    drainRunLoop { bridge.sentReports.last?.keys == five && bridge.sentReports.last?.mods == 0 }
    check(keyDowns() == six + [OPDHidKey.space], "G8: failed to drain shortcut after a slot opened")
    for id in 22...26 { up(id) }
    check(bridge.sentReports.last?.keys == [], "G8: shortcut or letter stuck down")

    // Enter a chord while the previous pulse is still queued. A cancelled
    // pending key may not appear when the transport becomes available.
    fresh()
    view.sendComboTap(mods: OPDHidMod.cmd, usage: OPDHidKey.space)
    for (index, name) in names.enumerated() { down(index + 80, name) }
    up(80, cancel: true)
    down(86, "j")
    let queuedSix = five + [0x0D]
    drainRunLoop { bridge.sentReports.last?.keys == queuedSix }
    check(bridge.sentReports.last?.keys == queuedSix && keyDowns() == [OPDHidKey.space] + queuedSix,
          "G8: pending pulse displaced a hold or a cancelled key leaked into the chord")
    for id in 81...86 { up(id) }
    fresh()
    down(90, "cmd_l")
    for (index, name) in names.enumerated() { down(index + 91, name) }
    check(bridge.sentReports.last?.keys == six && bridge.sentReports.last?.mods == OPDHidMod.cmd,
          "G8: hardware-style Cmd chord lost keys")
    for id in 90...96 { up(id) }
    check(bridge.sentReports.last?.keys == [] && bridge.sentReports.last?.mods == 0,
          "G8: Cmd chord failed to release")

    fresh()
    down(30, "a")
    up(30, cancel: true)
    check(bridge.sentReports.isEmpty && view.currentTypedContext.isEmpty, "G9: cancelled key typed a character")
    down(31, "a")
    up(31)
    up(31)
    drainRunLoop { bridge.sentReports.last?.keys.isEmpty == true }
    check(keyDowns() == [0x04] && view.currentTypedContext == "a", "G9: a single tap committed twice")

    fresh()
    for (index, name) in names.enumerated() { down(index + 100, name) }
    check(view.hasActiveHeartbeat, "G9b: missing held-key renewal")
    view.inputSuspended = true
    check(!view.hasActiveHeartbeat && bridge.sentReports.last?.keys == [], "G9b: heartbeat survived sleep")
    view.sendComboTap(mods: OPDHidMod.ctrl, usage: OPDHidKey.c)
    down(106, "n")
    up(106)
    view.inputSuspended = false
    for id in 100...105 { up(id) }
    down(107, "i")
    up(107)
    drainRunLoop { bridge.sentReports.last?.keys.isEmpty == true }
    check(keyDowns() == six + [0x0C], "G9b: stale key replay or first wake tap lost")
    fresh()
    down(110, "ret")
    down(111, "n")
    up(111)
    view.inputSuspended = true
    view.inputSuspended = false
    up(110)
    check(keyDowns().isEmpty, "G9b: reconnect committed a deferred Return")

    // A palm cancels Return and a character already queued by rollover.
    // AppKit can enumerate Return before the other cancelled fingers.
    fresh()
    down(112, "ret")
    down(113, "n")
    down(114, "i")
    down(115, "bs")
    view.injectSyntheticTouchCancellation(ids: [112, 115, 114, 113])
    check(keyDowns().isEmpty && view.currentTypedContext.isEmpty, "G9c: palm cancellation typed or deleted")
    down(116, "ret")
    down(117, "n")
    down(118, "i")
    up(118)
    view.injectSyntheticTouchCancellation(ids: [116, 117])
    drainRunLoop { bridge.sentReports.last?.keys.isEmpty == true }
    check(keyDowns() == [0x0C] && view.currentTypedContext == "i", "G9c: partial cancel lost confirmed text")

    fresh()
    for (index, name) in names.enumerated() { down(index + 40, name) }
    view.inputSourceID = "test.chinese"
    view.isChineseActive = true
    check(bridge.sentReports.last?.keys == [] && view.currentTypedContext.isEmpty, "G10: IME switch leaked held state")
    for id in 40...45 {
        view.injectSyntheticTouchMove(id: id, point: point("x"))
        up(id)
    }
    check(keyDowns() == six, "G10: old finger release committed into the new IME")
    fresh()
    down(46, "n")
    down(47, "i")
    up(46)
    up(47)
    drainRunLoop { bridge.sentReports.last?.keys.isEmpty == true }
    check(keyDowns() == [0x11, 0x0C] && bridge.sentReports.allSatisfy { $0.mods == 0 } &&
          delegate.typedContexts.isEmpty, "G10: pinyin order, capitalization or QuickType changed")
    down(48, "q")
    view.inputSourceID = "test.other-chinese"
    up(48)
    check(keyDowns() == [0x11, 0x0C], "G10: pending key crossed a same-language IME switch")

    fresh()
    down(485, "ret")
    down(486, "n")
    up(486)
    view.inputSourceID = "test.third-chinese"
    up(485)
    check(keyDowns().isEmpty, "G10: pending Return or letter crossed the IME switch")

    view.inputSourceID = "test.english"
    view.isChineseActive = false
    fresh()
    down(50, "space")
    drainRunLoop(timeout: 1.0) { view.cursorTrackpadActive }
    check(view.cursorTrackpadActive, "G11: long press did not enter cursor mode")
    down(51, "a")
    up(51, cancel: true)
    up(50, cancel: true)
    check(!view.cursorTrackpadActive && keyDowns().isEmpty, "G11: cancelled cursor gesture typed a letter or space")
    for id in [52, 53] {
        down(id, "e")
        drainRunLoop(timeout: 1.2) { !delegate.variantChoices.isEmpty }
        guard let index = delegate.variantChoices.firstIndex(where: { $0.unicodeText == "é" }) else {
            fatalError("G11: long press did not show e accents")
        }
        let start = point("e")
        view.injectSyntheticTouchMove(id: id, point: NSPoint(x: start.x + CGFloat(index) * 40, y: start.y))
        up(id, cancel: id == 52)
        check(delegate.typedUnicode.count == id - 52 && keyDowns().isEmpty,
              "G11: accent leaked a base key or committed on cancellation")
    }
    check(delegate.typedUnicode == ["é"], "G11: incorrect accent selection")
    fresh()
    view.replaceTrailingPartialWord(charsToDelete: 2, with: "chosen")
    drainRunLoop { !delegate.typedUnicode.isEmpty }
    check(keyDowns() == [OPDHidKey.backspace, OPDHidKey.backspace] && delegate.typedUnicode == ["chosen "],
          "G12: candidate replacement did not wait for the two key releases")
    fresh()
    view.replaceTrailingPartialWord(charsToDelete: 1, with: "stale")
    drainRunLoop { bridge.sentReports.last?.keys.isEmpty == true }
    view.inputSourceID = "test.other-english"
    drainRunLoop(timeout: 0.06) { !delegate.typedUnicode.isEmpty }
    check(delegate.typedUnicode.isEmpty, "G12: delayed candidate replacement crossed IME boundary")
}

func testDirectTouchFrames() {
    let screen = CGRect(x: -1200, y: 60, width: 1200, height: 750)
    let panel = CGRect(x: -1100, y: 60, width: 1000, height: 300)
    let capsule = CGRect(x: -54, y: 160, width: 48, height: 48)
    func zones(_ visible: Bool, _ split: Bool, _ trigger: CGRect?) -> (primary: CGRect, secondary: CGRect)? {
        OPDKeyboardLayoutBuilder.directTouchFrames(
            panel: panel, visible: visible, split: split, capsule: trigger, screen: screen)
    }
    check(zones(false, true, nil) == nil, "hidden keyboard retained a split touch zone")
    let hidden = zones(false, true, capsule)
    check(hidden?.primary == capsule && hidden?.secondary == CGRect.zero, "capsule must own only its own frame")
    let docked = zones(true, false, capsule)
    check(docked?.primary == panel && docked?.secondary == CGRect.zero, "single keyboard retained a second wing")
    let split = zones(true, true, nil)
    check(split?.primary == CGRect(x: -1100, y: 60, width: 405, height: 300) &&
          split?.secondary == CGRect(x: -505, y: 60, width: 405, height: 300), "wrong split zones after wake")
    check(OPDKeyboardLayoutBuilder.directTouchFrames(panel: panel, visible: true, split: false,
          capsule: nil, screen: screen.offsetBy(dx: 1200, dy: 0)) == nil, "external screen claimed the keyboard")
}

@MainActor
private final class CandidateDelegate: OPDTopBarDelegate {
    var selected: [UInt64] = []
    func topBarDidSelectCandidate(index: Int, generation: UInt64) { selected.append(generation) }
    func topBarDidTriggerAction(_ action: OPDTopBarAction, anchorRectInScreen: NSRect) {}
    func topBarDidTapPreeditRaw() {}
    func topBarDidToggleCandidateGrid() {}
    var pageRequests = 0
    func topBarDidRequestMoreCandidates() { pageRequests += 1 }
}

@MainActor
private func testSplitCandidateRouting() {
    for width in [CGFloat(668), CGFloat(1588)] {
        let view = OPDMultiTouchKeyView(frame: NSRect(x: 0, y: 0, width: width, height: 235))
        let bridge = OPDTouchBridge()
        view.keySoundEnabled = false
        view.bridge = bridge
        view.isSplitLayout = true
        let top = OPDTopBarView(frame: NSRect(x: 0, y: 0, width: width, height: 44))
        top.contextKind = .terminal
        top.isSplitLayout = true
        let wings = OPDKeyboardLayoutBuilder.splitWings(in: view.bounds)
        let grid = OPDCandidateGridView(frame: wings.right)
        let delegate = CandidateDelegate()
        top.delegate = delegate
        grid.delegate = delegate
        func inWing(_ frame: CGRect) -> Bool {
            wings.left.contains(frame) || wings.right.contains(frame)
        }
        check(wings.left.width <= 405 && view.cells.allSatisfy { inWing($0.frame) },
              "Split keys overlap the pointer gap")
        let items = top.debugItemSnapshots()
        check(items.contains { $0.id == "tm_cc" } && items.allSatisfy { inWing($0.frame) },
              "Terminal shortcuts fell outside the two HID zones")
        func snapshot(_ generation: UInt64, page: Int = 0, last: Bool = true) -> OPDCandidateSnapshot {
            OPDCandidateSnapshot(isComposing: true, isAsciiMode: false, preedit: "ni", caretIndex: 2,
                                 candidates: ["你", "尼"], highlightedIndex: 0, page: page,
                                 isLastPage: last, generation: generation)
        }
        top.candidateState = snapshot(1)
        grid.candidateState = snapshot(1)
        guard let candidate = top.debugCandidateSnapshots().first else { fatalError("Missing split candidate") }
        check(wings.right.contains(candidate.frame), "First candidate is outside the right HID zone")
        let point = NSPoint(x: candidate.frame.midX, y: candidate.frame.midY)
        let gridPoint = NSPoint(x: 25, y: 25)
        top.injectCandidateDown(point)
        grid.injectCandidateDown(gridPoint)
        top.candidateState = snapshot(2)
        grid.candidateState = snapshot(2)
        top.injectCandidateUp(point)
        grid.injectCandidateUp(gridPoint)
        check(delegate.selected.isEmpty, "Stale candidate finger selected the new generation")
        top.injectCandidateDown(point)
        top.injectCandidateUp(point)
        grid.injectCandidateDown(gridPoint)
        grid.injectCandidateUp(gridPoint)
        check(delegate.selected == [2, 2], "Current candidates could not be selected")
        // A short page fits without scrolling. Reverse drags must not turn
        // it, and forward moves can request just one page per contact.
        for step in 0...3 {
            let last = step == 3
            let reverse = step == 0
            top.candidateState = snapshot(UInt64(3 + step), page: step, last: last)
            grid.candidateState = top.candidateState
            top.injectCandidateDown(point)
            grid.injectCandidateDown(gridPoint)
            for move in 1...4 {
                let delta = CGFloat(move * (reverse ? 10 : -10))
                top.injectCandidateMove(NSPoint(x: point.x + delta, y: point.y))
                grid.injectCandidateMove(NSPoint(x: gridPoint.x, y: gridPoint.y + delta))
                if move == 2 && !reverse && !last {
                    top.candidateState = snapshot(UInt64(10 + step), page: step + 1, last: false)
                    grid.candidateState = top.candidateState
                }
            }
            top.injectCandidateUp(point)
            grid.injectCandidateUp(gridPoint)
            check(delegate.pageRequests == [0, 2, 4, 4][step], "Wrong Rime page request count")
            check(delegate.selected == [2, 2], "Dragging committed a candidate")
        }
        view.rightWingCovered = true
        for (id, key) in ["p", "a"].enumerated() {
            guard let cell = view.cells.first(where: { $0.spec.id == key }) else { fatalError("Missing split key") }
            view.injectSyntheticTouchDown(id: id, point: NSPoint(x: cell.frame.midX, y: cell.frame.midY))
            view.injectSyntheticTouchUp(id: id)
        }
        drainRunLoop { bridge.sentReports.last?.keys.isEmpty == true }
        check(bridge.emittedUsages() == [0x04], "Candidate grid obscured left keys or leaked a right key")
    }
}

@MainActor
func runAll() {
    testDirectTouchFrames()
    testSplitCandidateRouting()
    let outDir = CommandLine.arguments.count > 1 ? CommandLine.arguments[1] : "/tmp/opd-kbd-verify"
    try? FileManager.default.createDirectory(atPath: outDir, withIntermediateDirectories: true)

    let topBar = OPDTopBarView()
    let keyView = OPDMultiTouchKeyView()
    let bridge = OPDTouchBridge()
    let mockDelegate = MockKeyboardDelegate()
    keyView.bridge = bridge
    keyView.delegate = mockDelegate

    // D6: Portrait Docked (660 x 336)
    keyView.isDarkAppearance = true
    keyView.isCompactFloating = false
    keyView.isSplitLayout = false
    keyView.isPortrait = true
    keyView.isChineseActive = true
    keyView.currentSourceName = "OPD 拼音"
    keyView.inputContextKind = .normal
    topBar.isDarkAppearance = true
    topBar.isFloating = false
    topBar.isChineseActive = true
    topBar.contextKind = .normal

    renderSnapshot(
        topBar: topBar, keyView: keyView,
        size: NSSize(width: 668, height: 336),
        isDark: true, isFloating: false,
        backdropColor: .black,
        outPath: "\(outDir)/portrait-dark-normal.png"
    )

    let ids = Set(keyView.cells.map { $0.spec.id })
    check(!ids.contains("tab"), "Portrait docked must NOT have Tab")
    check(!ids.contains("caps"), "Portrait docked must NOT have CapsLock")
    check(!ids.contains("arr_l") && !ids.contains("arr_r") && !ids.contains("arr_u") && !ids.contains("arr_d"), "Portrait docked must NOT have 4 arrow keys")
    let spaceCell = keyView.cells.first(where: { $0.spec.id == "space" })!
    let spaceRatio = spaceCell.frame.width / keyView.bounds.width
    check(spaceRatio >= 0.40, "Portrait spacebar width ratio \(spaceRatio) < 0.40")
    let aCell = keyView.cells.first(where: { $0.spec.id == "a" })!
    check(aCell.frame.width >= 50.0, "Portrait letter 'a' width \(aCell.frame.width) < 50 pt")

    // D5: Candidate bar updates MUST cause 0 keyplane rebuilds!
    let rebuildsBefore = keyView.keyplaneRebuildCount
    let snap = OPDCandidateSnapshot(
        isComposing: true, isAsciiMode: false, preedit: "ni hao", caretIndex: 6,
        candidates: ["你好", "的", "了", "拟好", "泥嚎", "你号", "尼豪", "霓虹"],
        highlightedIndex: 0, page: 0, isLastPage: false, generation: 1
    )
    topBar.candidateState = snap
    renderSnapshot(
        topBar: topBar, keyView: keyView,
        size: NSSize(width: 668, height: 336),
        isDark: true, isFloating: false,
        backdropColor: .black,
        outPath: "\(outDir)/portrait-dark-composing.png"
    )
    let rebuildsAfterCand = keyView.keyplaneRebuildCount
    check(rebuildsAfterCand == rebuildsBefore, "Candidate update rebuilt keyplane! \(rebuildsBefore) -> \(rebuildsAfterCand)")

    // K5.1: 50-iteration Chinese candidate snapshot + redraw stress benchmark (RC3 anti-regression)
    let stressWords: [(String, [String])] = [
        ("n", ["你", "那", "能", "年", "女", "呢", "内", "南"]),
        ("ni", ["你", "拟", "泥", "尼", "逆", "腻", "匿", "妮"]),
        ("ni h", ["你好", "你和", "你很", "你会", "你话", "你喝", "你画", "你回"]),
        ("ni ha", ["你好", "你哈", "你喊", "你害", "你海", "你汉", "你航", "你汗"]),
        ("ni hao", ["你好", "拟好", "泥嚎", "你号", "尼豪", "霓虹", "你好呀", "你好吗"]),
    ]
    // Warm all 5 stress snapshots so CoreText CJK fallback tables & chip/symbol caches are primed
    // for steady-state measurement (avoids cold font-cache variance on headless CI VMs).
    for (idx, entry) in stressWords.enumerated() {
        topBar.candidateState = OPDCandidateSnapshot(
            isComposing: true, isAsciiMode: false, preedit: entry.0, caretIndex: entry.0.count,
            candidates: entry.1, highlightedIndex: 0, page: 0, isLastPage: false, generation: UInt64(10 + idx)
        )
        topBar.syncLayerNow()
    }

    let symMissBefore = topBar.symbolCacheMissCount
    let chipMissBefore = topBar.chipCacheMissCount
    let rebuildsBeforeStress = keyView.keyplaneRebuildCount
    // Use per-thread CPU time (CLOCK_THREAD_CPUTIME_ID) so parallel Gate C compilation on shared
    // 3-vCPU CI VMs cannot cause false wall-clock preemption failures while still catching any real CPU regression.
    let tCpuStartNs = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)
    for i in 0..<50 {
        let entry = stressWords[i % stressWords.count]
        topBar.candidateState = OPDCandidateSnapshot(
            isComposing: true, isAsciiMode: false, preedit: entry.0, caretIndex: entry.0.count,
            candidates: entry.1, highlightedIndex: 0, page: 0, isLastPage: false, generation: UInt64(100 + i)
        )
        topBar.syncLayerNow()
    }
    let avgTopBarMs = Double(clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) &- tCpuStartNs) / (1_000_000.0 * 50.0)
    let symMissDelta = topBar.symbolCacheMissCount - symMissBefore
    let chipMissDelta = topBar.chipCacheMissCount - chipMissBefore
    check(keyView.keyplaneRebuildCount == rebuildsBeforeStress, "50x candidate stress rebuilt keyplane!")
    check(keyView.fullViewDrawCount == 0, "OPDMultiTouchKeyView must NOT invoke full-view draw(_:): got \(keyView.fullViewDrawCount)")
    check(symMissDelta == 0, "OPDTopBarView rebuilt SF Symbol during 50x candidate redraws (misses=\(symMissDelta))")
    check(chipMissDelta == 0, "OPDTopBarView missed chipImageCache during 50x steady-state redraws (misses=\(chipMissDelta))")
    check(avgTopBarMs < 2.5, String(format: "OPDTopBarView 50x avg CPU layout+draw too slow: %.3f ms >= 2.5 ms", avgTopBarMs))

    // Unchanged visual snapshot (generation bump only) MUST skip layoutComposingStrip
    let layoutBeforeNoop = topBar.layoutComposingCount
    let lastSnap = topBar.candidateState
    topBar.candidateState = OPDCandidateSnapshot(
        isComposing: lastSnap.isComposing, isAsciiMode: lastSnap.isAsciiMode,
        preedit: lastSnap.preedit, caretIndex: lastSnap.caretIndex,
        candidates: lastSnap.candidates, highlightedIndex: lastSnap.highlightedIndex,
        page: lastSnap.page, isLastPage: lastSnap.isLastPage, generation: lastSnap.generation + 1
    )
    check(topBar.layoutComposingCount == layoutBeforeNoop, "No-op candidate snapshot needlessly triggered layoutComposingStrip")

    // K5.1: Verify real OPDKeySoundEngine resume()/play()/suspend() never block @MainActor (RC1 anti-regression)
    // Measure per-thread CPU time (CLOCK_THREAD_CPUTIME_ID) so shared CI VM preemption cannot flake the check.
    let sound = OPDKeySoundEngine()
    sound.enabled = true
    let tAudioCpuStartNs = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)
    sound.warmUp()
    sound.resume()
    sound.play(.letter)
    sound.suspend()
    let audioMainThreadMs = Double(clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) &- tAudioCpuStartNs) / 1_000_000.0
    check(audioMainThreadMs < 25.0, String(format: "OPDKeySoundEngine blocked @MainActor for %.2f ms (>= 25.0 ms)!", audioMainThreadMs))

    // D5: Context pruning across all contexts
    let pwItems = OPDKeyboardLayoutBuilder.topBarItems(context: .password, isChinese: false, quickTypeCandidates: ["secret"], compact: false)
    check(pwItems.allSatisfy { if case .quickType = $0.action { return false }; return true }, "Password field must hide QuickType")
    let urlItems = OPDKeyboardLayoutBuilder.topBarItems(context: .url, isChinese: true, quickTypeCandidates: ["abc"], compact: false)
    check(urlItems.contains(where: { $0.action == .pasteAndGo }) && urlItems.contains(where: { $0.label == ".com" }), "URL bar missing .com / pasteAndGo")
    check(urlItems.allSatisfy { if case .quickType = $0.action { return false }; return true }, "URL bar must suppress predictions")
    let termItems = OPDKeyboardLayoutBuilder.topBarItems(context: .terminal, isChinese: false, quickTypeCandidates: ["ls"], compact: false)
    check(termItems.contains(where: { $0.label == "Esc" }) && termItems.contains(where: { $0.label == "⌃C" }) && termItems.contains(where: { $0.label == "~" }), "Terminal bar missing keys")
    let normItems = OPDKeyboardLayoutBuilder.topBarItems(context: .normal, isChinese: false, quickTypeCandidates: [], compact: false).filter { $0.action != .spacer }
    check(normItems.count >= 3 && normItems.count <= 6, "Normal idle top bar count \(normItems.count) outside 3..6")
    check(!normItems.contains(where: { $0.label == "⌃C" }), "Normal bar must NOT show Terminal ⌃C")

    // D6: Landscape Comfort vs Pro (Light appearance)
    topBar.candidateState = .empty
    keyView.isPortrait = false
    keyView.landscapeStyle = .comfort
    keyView.isDarkAppearance = false
    topBar.isDarkAppearance = false
    renderSnapshot(topBar: topBar, keyView: keyView, size: NSSize(width: 980, height: 260), isDark: false, isFloating: false, backdropColor: .white, outPath: "\(outDir)/landscape-light-comfort.png")
    let comfortIDs = Set(keyView.cells.map { $0.spec.id })
    check(!comfortIDs.contains("arr_l") && !comfortIDs.contains("cmd_r") && !comfortIDs.contains("tab"), "Landscape comfort must omit arrows/tab")

    keyView.landscapeStyle = .pro
    keyView.inputContextKind = .terminal
    topBar.contextKind = .terminal
    keyView.isDarkAppearance = true
    topBar.isDarkAppearance = true
    renderSnapshot(topBar: topBar, keyView: keyView, size: NSSize(width: 980, height: 260), isDark: true, isFloating: false, backdropColor: .darkGray, outPath: "\(outDir)/landscape-dark-pro-terminal.png")
    let proIDs = Set(keyView.cells.map { $0.spec.id })
    check(proIDs.contains("arr_l") && proIDs.contains("tab") && proIDs.contains("cmd_l"), "Landscape pro must retain arrows/tab/cmd")

    // D8: Floating Dark over pure white backdrop + prominent Grabber
    keyView.isCompactFloating = true
    topBar.isFloating = true
    keyView.inputContextKind = .url
    topBar.contextKind = .url
    keyView.isDarkAppearance = true
    topBar.isDarkAppearance = true
    renderSnapshot(topBar: topBar, keyView: keyView, size: NSSize(width: 352, height: 258), isDark: true, isFloating: true, backdropColor: .white, outPath: "\(outDir)/floating-dark-over-white-url.png")
    check(keyView.grabberRect.height >= 20.0, "Floating grabber rect height \(keyView.grabberRect.height) < 20 pt")

    // K5.4 Touch Gesture Trajectory & Overlay Anti-Regression Suite (G1-G6)
    // Switch to English Landscape Pro so all gesture keys (q, w, e, r, t, space, backspace, cmd_l, c, n, i) are present.
    keyView.isPortrait = false
    keyView.landscapeStyle = .pro
    keyView.isCompactFloating = false
    keyView.isSplitLayout = false
    keyView.isDarkAppearance = true
    keyView.isChineseActive = false
    keyView.inputContextKind = .normal
    topBar.isDarkAppearance = true
    topBar.isFloating = false
    topBar.isChineseActive = false
    topBar.contextKind = .normal
    topBar.candidateState = .empty
    renderSnapshot(
        topBar: topBar, keyView: keyView,
        size: NSSize(width: 980, height: 260),
        isDark: true, isFloating: false,
        backdropColor: .black,
        outPath: "\(outDir)/landscape-dark-gesture-base.png"
    )

    func centerOf(_ id: String) -> NSPoint {
        guard let c = keyView.cells.first(where: { $0.spec.id == id }) else {
            fatalError("Missing key cell '\(id)' for gesture trajectory test")
        }
        return NSPoint(x: c.frame.midX, y: c.frame.midY)
    }

    // G1: QuickPath glide trajectory — upright geometry + pixel verification + 0 full draws + 0 keyplane rebuilds
    keyView.quickPathEnabled = true
    let qPt = centerOf("q")
    let tPt = centerOf("t")
    let rebuildsBeforeG1 = keyView.keyplaneRebuildCount
    let drawsBeforeG1 = keyView.fullViewDrawCount
    let qpUpdatesBefore = keyView.quickPathLayerUpdateCount
    keyView.injectSyntheticTouchDown(id: 101, point: qPt)
    for step in 1...24 {
        let frac = CGFloat(step) / 24.0
        let pt = NSPoint(x: qPt.x + (tPt.x - qPt.x) * frac, y: qPt.y + (tPt.y - qPt.y) * frac)
        keyView.injectSyntheticTouchMove(id: 101, point: pt)
    }
    check(!keyView.quickPathTrailGeometryFlipped, "G1: quickPathLayer MUST NOT set isGeometryFlipped=true (would double-flip under flipped NSView!)")
    check(keyView.isQuickPathTrailVisible, "G1: QuickPath trail failed to become visible during 24-pt glide")
    check(keyView.quickPathLayerUpdateCount > qpUpdatesBefore, "G1: quickPathLayer did not update during glide")
    let trailBox = keyView.quickPathTrailBoundingBox
    check(abs(trailBox.midY - qPt.y) < 12.0, "G1: QuickPath path Y mismatch (got \(trailBox.midY), expected ~\(qPt.y))")
    check(keyView.keyplaneRebuildCount == rebuildsBeforeG1, "G1: QuickPath glide rebuilt static keyplane!")
    check(keyView.fullViewDrawCount == drawsBeforeG1, "G1: QuickPath glide invoked full-view draw(_:)!")

    // Render mid-glide PNG and pixel-sample to prove blue stroke renders on TOP row (not vertically inverted to bottom row!)
    guard let qpRep = keyView.bitmapImageRepForCachingDisplay(in: keyView.bounds) else {
        fatalError("G1: failed to allocate bitmapImageRep")
    }
    keyView.cacheDisplay(in: keyView.bounds, to: qpRep)
    if let qpPng = qpRep.representation(using: .png, properties: [:]) {
        try! qpPng.write(to: URL(fileURLWithPath: "\(outDir)/quickpath-glide-trail.png"))
    }
    let scaleX = CGFloat(qpRep.pixelsWide) / keyView.bounds.width
    let scaleY = CGFloat(qpRep.pixelsHigh) / keyView.bounds.height
    var blueHitsExpected = 0
    var blueHitsInverted = 0
    for step in 4...20 {
        let frac = CGFloat(step) / 24.0
        let lx = qPt.x + (tPt.x - qPt.x) * frac
        let ly = qPt.y + (tPt.y - qPt.y) * frac
        let px = min(qpRep.pixelsWide - 1, max(0, Int(round(lx * scaleX))))
        let pyTop = min(qpRep.pixelsHigh - 1, max(0, Int(round(ly * scaleY))))
        let pyInv = min(qpRep.pixelsHigh - 1, max(0, Int(round((keyView.bounds.height - ly) * scaleY))))
        if let col = qpRep.colorAt(x: px, y: pyTop)?.usingColorSpace(.sRGB),
           col.blueComponent > col.redComponent + 0.12 {
            blueHitsExpected += 1
        }
        if let col = qpRep.colorAt(x: px, y: pyInv)?.usingColorSpace(.sRGB),
           col.blueComponent > col.redComponent + 0.12 {
            blueHitsInverted += 1
        }
    }
    check(blueHitsExpected >= 8 && blueHitsInverted == 0,
          "G1: QuickPath trail pixels inverted or missing! expectedRowHits=\(blueHitsExpected) invertedRowHits=\(blueHitsInverted)")

    keyView.injectSyntheticTouchUp(id: 101)
    check(!keyView.isQuickPathTrailVisible, "G1: QuickPath trail did not hide cleanly on touch-up")
    keyView.quickPathEnabled = false

    // G2: Spacebar 2D cursor trackpad trajectory + cached HUD + 2nd-finger selection + warm keyplane reuse
    let spPt = centerOf("space")
    bridge.sentReports.removeAll()
    keyView.injectSyntheticTouchDown(id: 201, point: spPt)
    // Wait > 180 ms so early horizontal spacebar glide enters 2D cursor trackpad mode
    Thread.sleep(forTimeInterval: 0.20)
    keyView.injectSyntheticTouchMove(id: 201, point: NSPoint(x: spPt.x + 22, y: spPt.y))
    check(keyView.cursorTrackpadActive && keyView.isCursorHudVisible, "G2: Spacebar glide failed to enter 2D cursor trackpad")
    let hudMissAfterEnter = keyView.cursorHudCacheMissCount
    // Drag right -> down -> left -> up (first pass populates 4 dir HUD bitmaps)
    keyView.injectSyntheticTouchMove(id: 201, point: NSPoint(x: spPt.x + 56, y: spPt.y))
    keyView.injectSyntheticTouchMove(id: 201, point: NSPoint(x: spPt.x + 56, y: spPt.y + 30))
    keyView.injectSyntheticTouchMove(id: 201, point: NSPoint(x: spPt.x + 20, y: spPt.y + 30))
    keyView.injectSyntheticTouchMove(id: 201, point: NSPoint(x: spPt.x + 20, y: spPt.y - 8))
    let hudMissAfterFirstCycle = keyView.cursorHudCacheMissCount
    // Repeat exact same 4 directions: MUST hit cursorHudImageCache (0 extra misses!)
    keyView.injectSyntheticTouchMove(id: 201, point: NSPoint(x: spPt.x + 56, y: spPt.y - 8))
    keyView.injectSyntheticTouchMove(id: 201, point: NSPoint(x: spPt.x + 56, y: spPt.y + 26))
    keyView.injectSyntheticTouchMove(id: 201, point: NSPoint(x: spPt.x + 20, y: spPt.y + 26))
    keyView.injectSyntheticTouchMove(id: 201, point: NSPoint(x: spPt.x + 20, y: spPt.y - 8))
    check(keyView.cursorHudCacheMissCount == hudMissAfterFirstCycle,
          "G2: cursorHudImageCache missed on repeated directions (\(hudMissAfterFirstCycle) -> \(keyView.cursorHudCacheMissCount))")
    // 2nd finger tap engages selection mode and releases cleanly
    keyView.injectSyntheticTouchDown(id: 202, point: centerOf("f"))
    keyView.injectSyntheticTouchMove(id: 201, point: NSPoint(x: spPt.x + 50, y: spPt.y - 8))
    keyView.injectSyntheticTouchUp(id: 202)
    check(keyView.lastCursorStepsEmitted >= 4, "G2: expected >= 4 cursor steps, got \(keyView.lastCursorStepsEmitted)")
    let rebuildsBeforeCursorExit = keyView.keyplaneRebuildCount
    keyView.injectSyntheticTouchUp(id: 201)
    check(!keyView.cursorTrackpadActive && !keyView.isCursorHudVisible, "G2: cursor trackpad did not exit cleanly")
    // Exiting back to already-cached normal keyplane must cause 0 rebuilds!
    check(keyView.keyplaneRebuildCount == rebuildsBeforeCursorExit,
          "G2: exiting cursor trackpad rebuilt already-cached normal keyplane (\(rebuildsBeforeCursorExit) -> \(keyView.keyplaneRebuildCount))")
    check(keyView.fullViewDrawCount == drawsBeforeG1, "G2: cursor trackpad invoked full-view draw(_:)!")
    _ = hudMissAfterEnter

    // G3: Key Flick-down trajectory (q -> flick '1') — preview callout + zero-Backspace commit + 0 rebuilds
    mockDelegate.callouts.removeAll()
    bridge.sentReports.removeAll()
    let rebuildsBeforeG3 = keyView.keyplaneRebuildCount
    keyView.injectSyntheticTouchDown(id: 301, point: qPt)
    keyView.injectSyntheticTouchMove(id: 301, point: NSPoint(x: qPt.x, y: qPt.y + 11.0))
    keyView.injectSyntheticTouchMove(id: 301, point: NSPoint(x: qPt.x, y: qPt.y + 22.0))
    keyView.injectSyntheticTouchUp(id: 301)
    drainRunLoop(timeout: 0.5) {
        mockDelegate.callouts.contains(where: { $0.isFlick }) && !bridge.emittedUsages().isEmpty
    }
    check(mockDelegate.callouts.contains(where: { $0.isFlick }), "G3: Key Flick preview callout did not fire")
    let g3Usages = bridge.emittedUsages()
    check(!g3Usages.contains(OPDHidKey.backspace), "G3: Key Flick must NEVER emit Backspace hack")
    check(keyView.keyplaneRebuildCount == rebuildsBeforeG3, "G3: Key Flick rebuilt keyplane!")
    check(keyView.fullViewDrawCount == drawsBeforeG1, "G3: Key Flick invoked full-view draw(_:)!")

    // G4: Backspace left-swipe bulk-delete trajectory
    let bsPt = centerOf("bs")
    let bulkBefore = mockDelegate.bulkDeleteCount
    let rebuildsBeforeG4 = keyView.keyplaneRebuildCount
    keyView.injectSyntheticTouchDown(id: 401, point: bsPt)
    keyView.injectSyntheticTouchMove(id: 401, point: NSPoint(x: bsPt.x - 18.0, y: bsPt.y))
    keyView.injectSyntheticTouchMove(id: 401, point: NSPoint(x: bsPt.x - 42.0, y: bsPt.y))
    keyView.injectSyntheticTouchUp(id: 401)
    check(mockDelegate.bulkDeleteCount == bulkBefore + 1, "G4: Expected one bulk-delete callback per word")
    keyView.injectSyntheticTouchDown(id: 402, point: bsPt)
    for _ in 0..<4 {
        keyView.injectSyntheticTouchMove(id: 402, point: NSPoint(x: bsPt.x - 8, y: bsPt.y))
        keyView.injectSyntheticTouchMove(id: 402, point: bsPt)
    }
    keyView.injectSyntheticTouchUp(id: 402)
    check(mockDelegate.bulkDeleteCount == bulkBefore + 1, "G4: Backspace jitter triggered a bulk delete")
    func deleteModifiers() -> [UInt8] {
        bridge.sentReports.filter { $0.keys.contains(OPDHidKey.backspace) }.map { $0.mods }
    }
    drainRunLoop { deleteModifiers().count >= 3 && bridge.sentReports.last?.keys.isEmpty == true }
    check(deleteModifiers() == [0, OPDHidMod.opt, 0], "G4: Expected Delete, Option+Delete, then only Delete for jitter")
    check(keyView.keyplaneRebuildCount == rebuildsBeforeG4, "G4: Backspace swipe rebuilt keyplane!")
    check(keyView.fullViewDrawCount == drawsBeforeG1, "G4: Backspace swipe invoked full-view draw(_:)!")

    // G5: Modifier chord-slide trajectory (cmd_l -> c)
    let cmdPt = centerOf("cmd_l")
    let cPt = centerOf("c")
    bridge.sentReports.removeAll()
    keyView.injectSyntheticTouchDown(id: 501, point: cmdPt)
    keyView.injectSyntheticTouchMove(id: 501, point: cPt)
    check(keyView.activeChordSlideTargetID == "c", "G5: Cmd chord-slide did not target 'c'")
    keyView.injectSyntheticTouchUp(id: 501)
    drainRunLoop(timeout: 0.5) {
        bridge.sentReports.contains(where: { ($0.mods & OPDHidMod.cmd) != 0 && $0.keys.contains(OPDHidKey.c) })
    }
    check(bridge.sentReports.contains(where: { ($0.mods & OPDHidMod.cmd) != 0 && $0.keys.contains(OPDHidKey.c) }),
          "G5: Cmd->C chord-slide did not emit Cmd+C HID report")
    check(keyView.fullViewDrawCount == drawsBeforeG1, "G5: chord-slide invoked full-view draw(_:)!")

    // G6: Overlapping 2-finger rollover trajectory ('n' down -> 'i' down -> 'n' up -> 'i' up)
    let nPt = centerOf("n")
    let iPt = centerOf("i")
    bridge.sentReports.removeAll()
    let rebuildsBeforeG6 = keyView.keyplaneRebuildCount
    keyView.injectSyntheticTouchDown(id: 601, point: nPt)
    keyView.injectSyntheticTouchDown(id: 602, point: iPt)
    keyView.injectSyntheticTouchUp(id: 601)
    keyView.injectSyntheticTouchUp(id: 602)
    drainRunLoop(timeout: 0.5) {
        let u = bridge.emittedUsages()
        return u.contains(OPDHidKey.n) && u.contains(0x0C)
    }
    let g6Usages = bridge.emittedUsages()
    let idxN = g6Usages.firstIndex(of: OPDHidKey.n)
    let idxI = g6Usages.firstIndex(of: 0x0C) // HID usage for 'i'
    check(idxN != nil && idxI != nil && idxN! < idxI!, "G6: 2-finger rollover order broken: \(g6Usages)")

    // G6b: The second finger lifts first. Verify actual reports, including
    // the key-up between pulses, for both cancellation and confirmation.
    let returnPt = centerOf("ret")
    drainRunLoop { bridge.sentReports.last?.keys.isEmpty == true }
    for cancel in [true, false] {
        bridge.sentReports.removeAll()
        keyView.injectSyntheticTouchDown(id: 603, point: returnPt)
        keyView.injectSyntheticTouchDown(id: 604, point: nPt)
        keyView.injectSyntheticTouchUp(id: 604)
        check(bridge.emittedUsages().isEmpty, "G6b: Input escaped before Return lifted")
        keyView.injectSyntheticTouchUp(id: 603, cancelled: cancel)
        let expected = cancel ? [OPDHidKey.n] : [OPDHidKey.enter, OPDHidKey.n]
        drainRunLoop { bridge.emittedUsages().count >= expected.count && bridge.sentReports.last?.keys.isEmpty == true }
        check(bridge.sentReports.map { $0.keys } == expected.flatMap { [[$0], []] },
              "G6b: Lost, duplicated or reordered input after Return")
        let letterMods = bridge.sentReports.first { $0.keys.contains(OPDHidKey.n) }?.mods
        check(letterMods == (cancel ? 0 : OPDHidMod.shift), "G6b: Wrong capitalization after Return")
    }
    // Missing touch-up followed by reuse of the same contact ID.
    bridge.sentReports.removeAll()
    keyView.injectSyntheticTouchDown(id: 605, point: returnPt)
    keyView.injectSyntheticTouchDown(id: 605, point: nPt)
    keyView.injectSyntheticTouchUp(id: 605)
    drainRunLoop { bridge.sentReports.last?.keys.isEmpty == true }
    check(bridge.emittedUsages() == [OPDHidKey.n], "G6b: Stale Return submitted or blocked the next key")
    bridge.sentReports.removeAll()
    keyView.injectSyntheticTouchDown(id: 606, point: returnPt)
    keyView.injectSyntheticTouchUp(id: 606, point: NSPoint(x: returnPt.x - 100, y: returnPt.y))
    check(bridge.emittedUsages().isEmpty, "G6b: Coalesced slide-off submitted Return")
    // The second overlapping letter would normally promote the first
    // letter to a held HID usage. It must still wait behind Return.
    keyView.injectSyntheticTouchDown(id: 607, point: returnPt)
    keyView.injectSyntheticTouchDown(id: 608, point: nPt)
    keyView.injectSyntheticTouchDown(id: 609, point: iPt)
    keyView.injectSyntheticTouchUp(id: 609)
    keyView.injectSyntheticTouchUp(id: 608)
    check(bridge.emittedUsages().isEmpty, "G6b: 6KRO bypassed the pending Return")
    keyView.injectSyntheticTouchUp(id: 607, cancelled: true)
    drainRunLoop { bridge.emittedUsages().count >= 2 && bridge.sentReports.last?.keys.isEmpty == true }
    check(bridge.emittedUsages() == [OPDHidKey.n, 0x0C], "G6b: Deferred rollover order changed")
    check(keyView.keyplaneRebuildCount == rebuildsBeforeG6, "G6: 2-finger rollover rebuilt keyplane!")
    check(keyView.fullViewDrawCount == drawsBeforeG1, "G6: 2-finger rollover invoked full-view draw(_:)!")

    testKeyboardContacts(keyView, bridge, mockDelegate)

    // D9: IPC round-trip test
    let kbdSock = "/tmp/opd-test-kbd-\(getpid()).sock"
    let imSock  = "/tmp/opd-test-im-\(getpid()).sock"
    let kbdEP = OPDDatagramEndpoint(localPath: kbdSock, peerPath: imSock, queueLabel: "t.kbd")
    let imEP  = OPDDatagramEndpoint(localPath: imSock, peerPath: kbdSock, queueLabel: "t.im")
    let sem = DispatchSemaphore(value: 0)
    var gotPong = false
    var gotSnap: OPDCandidateSnapshot?
    var gotToggle = false
    var gotExtKbd: Bool?
    imEP.onMessage = { msg in
        switch msg {
        case .imePing: imEP.send(.imePong)
        case .externalKeyboardState(let c): gotExtKbd = c; sem.signal()
        default: break
        }
    }
    kbdEP.onMessage = { msg in
        switch msg {
        case .imePong: gotPong = true; sem.signal()
        case .candidateUpdate(let s): gotSnap = s; sem.signal()
        case .toggleVirtualKeyboard: gotToggle = true; sem.signal()
        default: break
        }
    }
    check(kbdEP.start() && imEP.start(), "IPC endpoints failed to bind")
    kbdEP.send(.imePing)
    check(sem.wait(timeout: .now() + 3.0) == .success && gotPong, "IPC ping/pong failed")
    imEP.send(.candidateUpdate(snap))
    check(sem.wait(timeout: .now() + 3.0) == .success && gotSnap == snap, "IPC candidateUpdate mismatch")
    kbdEP.send(.externalKeyboardState(connected: true))
    check(sem.wait(timeout: .now() + 3.0) == .success && gotExtKbd == true, "IPC externalKeyboardState(true) mismatch")
    kbdEP.send(.externalKeyboardState(connected: false))
    check(sem.wait(timeout: .now() + 3.0) == .success && gotExtKbd == false, "IPC externalKeyboardState(false) mismatch")
    imEP.send(.toggleVirtualKeyboard)
    check(sem.wait(timeout: .now() + 3.0) == .success && gotToggle, "IPC toggleVirtualKeyboard failed")
    kbdEP.stop()
    imEP.stop()

    print(String(format: "PASS: kbd_ui_render_test (portrait space=%.1f%%, a=%.1fpt, candRebuilds=%d->%d, topBar50x=%.3fms/iter cpu symMiss=%d chipMiss=%d, fullDraw=%d, audioMain=%.3fms, gestures=G1..G12 OK [qpHits=%d/0, hudCacheOK], 7 PNGs rendered to %@, IPC round-trip OK)",
                 spaceRatio * 100.0, aCell.frame.width, rebuildsBefore, rebuildsAfterCand, avgTopBarMs, symMissDelta, chipMissDelta, keyView.fullViewDrawCount, audioMainThreadMs, blueHitsExpected, outDir))
}

@main
struct KbdUIRenderTestMain {
    static func main() {
        let _ = NSApplication.shared
        MainActor.assumeIsolated {
            runAll()
        }
    }
}
