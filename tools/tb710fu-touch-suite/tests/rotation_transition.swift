// SPDX-License-Identifier: BSD-2-Clause-Patent
// Inspect the actual animation objects on a hidden panel. Never rotate the Mac.
import AppKit
import QuartzCore

@main
struct TBRotationTransitionTests {
    @MainActor static func main() throws {
        var checks = 0
        func trusted(_ result: Bool) -> Bool { checks += 1; return result }
        for pid: pid_t in [-1, 0, 1, 2] {
            for regular in [false, true] {
                for ignored in [false, true] {
                    for granted in [false, true] {
                        let before = checks
                        let source = TBRotationWindowSource.choose(pid: pid, ownPID: 1, regular: regular,
                            ignored: ignored, trusted: trusted(granted))
                        let eligible = pid > 0 && regular && !ignored
                        precondition(checks - before == (eligible && pid == 2 ? 1 : 0))
                        precondition((source == .external) == (eligible && pid == 2 && granted))
                        precondition((source == .local) == (eligible && pid == 1))
                    }
                }
            }
        }
        precondition(checks == 2)
        let angles = [0, 90, 180, 270]
        let turns = [[0,90,180,-90], [-90,0,90,180], [180,-90,0,90], [90,180,-90,0]]
        for (i, from) in angles.enumerated() {
            for (j, to) in angles.enumerated() {
                let turn = TBRotationTurn(from: from, to: to, reduceMotion: false)
                precondition((turn?.degrees ?? 0) == turns[i][j])
                precondition(TBRotationTurn(from: from, to: to, reduceMotion: true) == nil)
            }
        }
        precondition(TBRotationTurn(from: 45, to: 90, reduceMotion: false) == nil)
        precondition(TBRotationTurn(from: -90, to: 360, reduceMotion: false)?.degrees == 90)
        _ = NSApplication.shared
        var callbacks = [String]()
        let controller = OPDRotationTransitionController()
        controller.performTransition(displayID: kCGNullDirectDisplay, targetDegrees: 90,
                                     screen: { _ in nil }, commit: { callbacks.append("commit") },
                                     finish: { callbacks.append("finish") })
        precondition(callbacks == ["commit", "finish"])

        let wide = CGRect(x: -1600, y: -200, width: 1600, height: 1000)
        let tall = CGRect(x: -1000, y: -800, width: 1000, height: 1600)
        let quarter = TBRotationTurn(from: 270, to: 0, reduceMotion: false)!
        let half = TBRotationTurn(from: 270, to: 90, reduceMotion: false)!
        precondition(!quarter.ready(previous: wide.size, current: wide.size, display: wide.size))
        precondition(!quarter.ready(previous: wide.size, current: tall.size, display: wide.size))
        precondition(quarter.ready(previous: wide.size, current: tall.size, display: tall.size))
        precondition(!half.ready(previous: wide.size, current: tall.size, display: tall.size))
        precondition(half.ready(previous: wide.size, current: wide.size, display: wide.size))
        let panel = TBRotationCurtain(frame: wide)
        precondition(panel.ignoresMouseEvents && !panel.isVisible && !panel.canBecomeKey)
        for target in [90, 270, 180] {
            let turn = TBRotationTurn(from: 0, to: target, reduceMotion: false)!
            for closing in [true, false] {
                let frame = closing || target == 180 ? wide : tall
                panel.animate(turn, in: frame, closing: closing)
                let host = panel.contentView!.layer!
                let rim = host.sublayers!.compactMap { $0 as? CAShapeLayer }.first!
                let rotation = rim.animation(forKey: "transform.rotation.z") as! CABasicAnimation
                let from = (rotation.fromValue as! NSNumber).doubleValue
                let to = (rotation.toValue as! NSNumber).doubleValue
                precondition(abs(to - from - turn.halfAngle) < 1e-6)
                precondition(rotation.duration > 0.1 && rotation.duration < 0.25)
                precondition(rim.bounds.size == frame.size && rim.fillRule == .evenOdd)
                let path = rim.path!
                let center = CGPoint(x: rim.bounds.midX, y: rim.bounds.midY)
                precondition(!path.contains(center, using: .evenOdd))
                precondition(path.contains(.zero, using: .evenOdd) == closing)
                precondition(!panel.isVisible)
            }
        }
        print("PASS rotation: 16 angle pairs, reduced motion, absent panel, 6 hidden phases")
    }
}
