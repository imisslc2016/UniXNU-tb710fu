// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import QuartzCore

// A display change still needs the old visible frame, even when there is
// no window we are allowed to resize. Consult AX only for eligible peers.
enum TBRotationWindowSource {
    case none, local, external

    static func choose(pid: pid_t, ownPID: pid_t, regular: Bool, ignored: Bool,
                       trusted: @autoclosure () -> Bool) -> Self {
        guard pid > 0, regular, !ignored else { return .none }
        if pid == ownPID { return .local }
        return trusted() ? .external : .none
    }
}

// The display turns clockwise according to CGDisplayRotation. On a stationary
// panel the desktop moves counterclockwise in AppKit's y-up coordinates.
struct TBRotationTurn {
    let degrees: Int
    var halfAngle: CGFloat { CGFloat(degrees) * .pi / 360 }
    var closeDuration: TimeInterval { abs(degrees) == 180 ? 0.185 : 0.145 }
    var openDuration: TimeInterval { closeDuration + 0.055 }

    init?(from: Int, to: Int, reduceMotion: Bool) {
        guard !reduceMotion, from % 90 == 0, to % 90 == 0 else { return nil }
        let delta = (to % 360 - from % 360 + 720) % 360
        guard delta != 0 else { return nil }
        degrees = delta == 270 ? -90 : delta
    }

    func ready(previous: CGSize, current: CGSize, display: CGSize) -> Bool {
        // NSScreen may still have the old frame on the first main-queue turn.
        // A scale change can alter both dimensions, so compare orientation and
        // the live CG bounds in points instead of guessing the new frame.
        guard min(current.width, current.height) > 0,
              abs(current.width - display.width) < 1,
              abs(current.height - display.height) < 1 else { return false }
        let swapped = (previous.width > previous.height) != (current.width > current.height)
        return swapped == (abs(degrees) == 90)
    }

    // The same central square must fit in both orientations at the mode switch.
    static func aperture(in bounds: CGRect, closed: Bool) -> CGRect {
        let side = min(bounds.width, bounds.height) * 0.64
        if !closed { return bounds.insetBy(dx: -24, dy: -24) }
        return CGRect(x: bounds.midX - side / 2, y: bounds.midY - side / 2,
                      width: side, height: side)
    }
}

// Animate a cutout over live content. No desktop capture, blur, CPU pixel
// conversion or display link. Only the midpoint covers the complete surface.
@MainActor
final class TBRotationCurtain: NSPanel {
    private let shade = CALayer()
    private let rim = CAShapeLayer()

    init(frame: CGRect) {
        super.init(contentRect: frame, styleMask: [.borderless, .nonactivatingPanel],
                   backing: .buffered, defer: false)
        isOpaque = false
        hasShadow = false
        hidesOnDeactivate = false
        ignoresMouseEvents = true
        backgroundColor = .clear
        level = .popUpMenu
        collectionBehavior = [.canJoinAllSpaces, .transient, .fullScreenAuxiliary, .ignoresCycle]
        animationBehavior = .none
        isReleasedWhenClosed = false
        let view = NSView(frame: CGRect(origin: .zero, size: frame.size))
        let host = CALayer()
        view.layer = host
        view.wantsLayer = true
        contentView = view
        host.addSublayer(shade)
        host.addSublayer(rim)
        shade.backgroundColor = NSColor(srgbRed: 0.105, green: 0.125, blue: 0.16, alpha: 1).cgColor
        rim.fillColor = NSColor(srgbRed: 0.025, green: 0.031, blue: 0.047, alpha: 1).cgColor
        rim.strokeColor = NSColor.white.withAlphaComponent(0.55).cgColor
        rim.lineWidth = 1.5
        rim.fillRule = .evenOdd
    }

    private func path(in bounds: CGRect, closed: Bool) -> CGPath {
        // Overscan keeps the outer corners opaque throughout the turn.
        let radius = hypot(bounds.width, bounds.height)
        let shape = CGMutablePath()
        shape.addRect(bounds.insetBy(dx: -radius, dy: -radius))
        let hole = TBRotationTurn.aperture(in: bounds, closed: closed)
        shape.addRoundedRect(in: hole, cornerWidth: 32, cornerHeight: 32)
        return shape
    }

    func animate(_ turn: TBRotationTurn, in screenFrame: CGRect, closing: Bool) {
        let bounds = CGRect(origin: .zero, size: screenFrame.size)
        let duration = closing ? turn.closeDuration : turn.openDuration
        func move(_ layer: CALayer, _ key: String, _ from: Any, _ to: Any) {
            let animation = CABasicAnimation(keyPath: key)
            animation.fromValue = from
            animation.toValue = to
            animation.duration = duration
            animation.timingFunction = CAMediaTimingFunction(name: closing ? .easeIn : .easeOut)
            layer.add(animation, forKey: key)
        }

        CATransaction.begin()
        CATransaction.setDisableActions(true)
        setFrame(screenFrame, display: true)
        shade.frame = bounds
        // Reset the transform before changing geometry at the midpoint.
        rim.transform = CATransform3DIdentity
        rim.frame = bounds
        shade.contentsScale = backingScaleFactor
        rim.contentsScale = backingScaleFactor
        shade.opacity = closing ? 1 : 0
        let finalPath = path(in: bounds, closed: closing)
        rim.path = finalPath
        let angle = closing ? turn.halfAngle : 0
        rim.transform = CATransform3DMakeRotation(angle, 0, 0, 1)
        move(shade, "opacity", closing ? 0.0 : 1.0, shade.opacity)
        move(rim, "path", path(in: bounds, closed: !closing), finalPath)
        move(rim, "transform.rotation.z", closing ? 0 : -turn.halfAngle, angle)
        CATransaction.commit()
    }
}

@MainActor
final class OPDRotationTransitionController {
    private var curtain: TBRotationCurtain?

    func dismiss() {
        curtain?.orderOut(nil)
        curtain = nil
    }

    // The bridge serializes the complete turn, including the reveal, and
    // checks the original session again before changing modes. Never rely
    // on an animation callback to release that gate.
    func performTransition(displayID: CGDirectDisplayID, targetDegrees: Int,
                           screen: @escaping (CGDirectDisplayID) -> NSScreen?,
                           commit: @escaping () -> Void, finish: @escaping () -> Void) {
        dismiss()
        guard displayID != kCGNullDirectDisplay,
              let before = screen(displayID),
              let turn = TBRotationTurn(from: Int(CGDisplayRotation(displayID).rounded()),
                                        to: targetDegrees,
                                        reduceMotion: NSWorkspace.shared.accessibilityDisplayShouldReduceMotion)
        else { commit(); finish(); return }

        let original = before.frame
        let window = TBRotationCurtain(frame: original)
        curtain = window
        window.animate(turn, in: original, closing: true)
        window.orderFrontRegardless()
        let done: () -> Void = { [weak self] in
            window.orderOut(nil)
            if self?.curtain === window { self?.curtain = nil }
            finish()
        }
        @MainActor func reveal(_ tries: Int) {
            guard curtain === window else { done(); return }
            if let frame = screen(displayID)?.frame,
               Int(CGDisplayRotation(displayID).rounded()) == targetDegrees,
               turn.ready(previous: original.size, current: frame.size,
                          display: CGDisplayBounds(displayID).size) {
                window.animate(turn, in: frame, closing: false)
                DispatchQueue.main.asyncAfter(deadline: .now() + turn.openDuration) { done() }
            } else if tries > 0 {
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.016) { reveal(tries - 1) }
            } else {
                done()
            }
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + turn.closeDuration) { [weak self] in
            guard self?.curtain === window, screen(displayID) != nil else { done(); return }
            commit()
            DispatchQueue.main.async { reveal(8) }
        }
    }
}
