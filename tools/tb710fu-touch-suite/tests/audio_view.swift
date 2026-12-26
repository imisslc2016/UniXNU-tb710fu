// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise the shipping settings page with simulated endpoints. No HAL writes.
import AppKit
import SwiftUI
import CoreAudio

@main
struct TBAudioViewTest {
    @MainActor static func main() throws {
        precondition(CommandLine.arguments.count == 2)
        _ = NSApplication.shared
        let board = TBAudioOutput(id: 1, uid: "Tb710fuSpeakersUID", name: "Internal", transport: 0)
        let usb = TBAudioOutput(id: 2, uid: "mock", name: "USB-C DAC", transport: kAudioDeviceTransportTypeUSB)
        let status = "stage=5 edid=(sink_lpcm48=1) bist=0 scanout=(active=1) audio=(ctrl=1 route=2 done=21)"
        for (theme, width, selected) in [("light", 525, 1), ("dark", 410, 2)] {
            let dp = TBDpSound(preferred: true, status: status)
            let mock = TBAudioSnapshot(devices: [board, usb], selection: UInt32(selected), dp: dp)
            let view = NSHostingView(rootView: TBOutputPanel(model: TBOutputModel(snapshot: mock)))
            let rect = NSRect(x: 0, y: 0, width: width, height: 530)
            view.appearance = NSAppearance(named: theme == "light" ? .aqua : .darkAqua)
            let window = NSWindow(contentRect: rect, styleMask: .borderless, backing: .buffered, defer: false)
            window.appearance = view.appearance
            window.contentView = view
            window.setContentSize(rect.size)
            view.frame = rect
            view.layoutSubtreeIfNeeded()
            RunLoop.main.run(until: Date().addingTimeInterval(0.15))
            view.layoutSubtreeIfNeeded()
            guard let rep = view.bitmapImageRepForCachingDisplay(in: view.bounds) else { fatalError("bitmap") }
            view.cacheDisplay(in: view.bounds, to: rep)
            let data = rep.representation(using: .png, properties: [:])!
            precondition(data.count > 8000 && rep.pixelsWide >= width)
            let path = URL(fileURLWithPath: CommandLine.arguments[1]).appendingPathComponent("audio-\(theme).png")
            try data.write(to: path)
        }
        print("PASS audio settings render with simulated DP and USB outputs")
    }
}
