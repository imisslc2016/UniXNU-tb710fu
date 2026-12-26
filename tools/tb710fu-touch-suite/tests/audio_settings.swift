// SPDX-License-Identifier: BSD-2-Clause-Patent
import CoreAudio
import Foundation

private final class Fake: TBOutputBackend {
    var state: TBAudioSnapshot
    var fail: TBAudioError?
    var writes = 0
    init(_ state: TBAudioSnapshot) { self.state = state }
    func snapshot() throws -> TBAudioSnapshot { state }
    func changeDefault(_ id: AudioDeviceID) throws {
        if let fail { throw fail }
        writes += 1
        state = TBAudioSnapshot(devices: state.devices, selection: id, dp: state.dp)
    }
    func changeDpPreference(_ on: Bool) throws {
        if let fail { throw fail }
        writes += 1
        state = TBAudioSnapshot(devices: state.devices, selection: state.selection,
                                dp: TBDpSound(preferred: on, status: nil))
    }
}

@main
enum AudioTests {
    static func main() throws {
        let status = "stage=5 err=0 edid=(sink_lpcm48=1 name=Mock) bist=0 scanout=(en=1 active=1) audio=(en=1 ctrl=1 route=2 done=420)"
        let dp = TBDpSound(preferred: true, status: status)
        precondition(dp.operating && dp.completed == 420)
        for key in ["stage=5", "sink_lpcm48=1", "active=1", "bist=0", "route=2", "ctrl=1"] {
            let missing = status.replacingOccurrences(of: key, with: "")
            precondition(!TBDpSound(preferred: true, status: missing).operating)
        }
        precondition(!TBDpSound(preferred: true, status: status + " route=2").operating)
        for name in ["TV route=2", "TV (ctrl=0)", "A active=0", "X stage=1", "V bist=1", "A done=1"] {
            let named = status.replacingOccurrences(of: "Mock", with: name)
            precondition(TBDpSound(preferred: true, status: named) == dp)
        }
        let missing = status.replacingOccurrences(of: "route=2", with: "").replacingOccurrences(of: "Mock", with: "TV route=2")
        precondition(TBDpSound(preferred: true, status: missing).route == nil)
        for malformed in [status + " garbage", String(status.dropLast()),
                          status.replacingOccurrences(of: "route=2", with: "route=2 route=2")] {
            precondition(!TBDpSound(preferred: true, status: malformed).operating)
        }
        let board = TBAudioOutput(id: 9, uid: "Tb710fuSpeakersUID", name: "TB710FU", transport: 0)
        let usb = TBAudioOutput(id: 7, uid: "usb.a", name: "DAC", transport: kAudioDeviceTransportTypeUSB)
        let stale = TBAudioOutput(id: 7, uid: "usb.b", name: "DAC", transport: kAudioDeviceTransportTypeUSB)
        let io = Fake(TBAudioSnapshot(devices: [board, usb], selection: 9, dp: dp))
        func reject(_ cmd: TBAudioCommand, as wanted: TBAudioError) {
            let count = io.writes
            do { _ = try cmd.run(io); preconditionFailure("unexpected write") }
            catch { precondition((error as? TBAudioError) == wanted && io.writes == count) }
        }
        _ = try TBAudioCommand.refresh.run(io)
        _ = try TBAudioCommand.select(board).run(io)
        _ = try TBAudioCommand.preferDp(true).run(io)
        precondition(io.writes == 0 && io.state.onBoard)
        reject(.select(stale), as: .deviceGone)
        _ = try TBAudioCommand.select(usb).run(io)
        precondition(io.writes == 1 && !io.state.onBoard && io.state.selection == 7)
        reject(.preferDp(false), as: .denied)
        io.fail = .writeFailed(-1)
        reject(.select(board), as: .writeFailed(-1))
        io.fail = nil
        _ = try TBAudioCommand.select(board).run(io)
        _ = try TBAudioCommand.preferDp(false).run(io)
        precondition(io.writes == 3 && io.state.onBoard && io.state.dp.preferred == false)
        io.state = TBAudioSnapshot(devices: [board], selection: board.id, dp: TBDpSound(preferred:nil, status:nil))
        reject(.preferDp(true), as: .denied)
        reject(.select(usb), as: .deviceGone)
        print("PASS system audio selection, USB ID reuse, disconnect, DP fallback and read-only defaults")
        if CommandLine.arguments.contains("--read-only") {
            let actual = try TBAudioCommand.refresh.run(TBSystemOutput())
            print("Read-only CoreAudio: \(actual.devices.count) outputs, \(actual.selection == nil ? 0 : 1) default")
        }
    }
}
