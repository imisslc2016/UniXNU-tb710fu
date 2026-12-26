// SPDX-License-Identifier: BSD-2-Clause-Patent
// No permission prompt or Bluetooth manager. Never call start() in this test.
import Foundation

@main
enum PenBatteryTests {
    @MainActor static func main() {
        let reader = TBPenBattery.shared
        reader.stop()
        reader.stop()
        precondition(!reader.connected && reader.level == nil && reader.charging == nil)

        let pro = "Lenovo Tab Pen Pro"
        let plus = "Lenovo Tab Pen Plus"
        precondition(TBPenBAS.select([]) == .none)
        precondition(TBPenBAS.select([nil, "", "Pen", "Lenovo", "Lenovo Tab Pen",
                                     "OPPO Pencil 3", "Wireless " + pro, plus + " case"]) == .none)
        for name in [pro, plus, pro + " 2", "Lenovo Precision Pen 3", "  LENOVO TAB PEN PLUS "] {
            precondition(TBPenBAS.select(["Keyboard", nil, name]) == .one(2))
        }
        precondition(TBPenBAS.select([pro, plus]) == .multiple)
        precondition(TBPenBAS.select([pro, pro]) == .multiple)

        for n in 0...255 {
            let raw = Data([UInt8(n)])
            precondition(TBPenBAS.level(raw) == (n <= 100 ? n : nil))
            precondition(TBPenBAS.charging(raw, legacy: true) == (n == 0x30 ? true : nil))
        }
        for bad in [nil, Data(), Data([0x30, 0])] as [Data?] {
            precondition(TBPenBAS.level(bad) == nil)
            precondition(TBPenBAS.charging(bad, legacy: true) == nil)
            precondition(TBPenBAS.charging(bad, legacy: false) == nil)
        }
        func charge(_ bytes: [UInt8]) -> Bool? {
            TBPenBAS.charging(Data(bytes), legacy: false)
        }
        precondition(charge([0, 0x21, 0]) == true)
        precondition(charge([0, 0x41, 0]) == false)
        precondition(charge([0, 0x61, 0]) == false)
        precondition(charge([0, 1, 0]) == nil)       // present, state unknown
        precondition(charge([0, 0x20, 0]) == nil)    // absent
        precondition(charge([0, 0x21, 0x80]) == nil) // reserved power bit
        precondition(charge([8, 0x21, 0]) == nil)    // unknown format
        precondition(charge([2, 0x21, 0, 101]) == nil)
        for flags in 0...7 {
            var frame: [UInt8] = [UInt8(flags), 0x21, 0]
            if flags & 1 != 0 { frame += [0, 1] }
            if flags & 2 != 0 { frame += [75] }
            if flags & 4 != 0 { frame += [0] }
            precondition(charge(frame) == true)
            precondition(charge(Array(frame.dropLast())) == nil)
            precondition(charge(frame + [0]) == nil)
        }

        let t = ContinuousClock.now
        var level = TBPenReading<Int>()
        var charging = TBPenReading<Bool>()
        level.set(0, at: t)
        charging.set(false, at: t)
        precondition(level.current(at: t) == 0)
        level.set(64, at: t + .seconds(30))
        precondition(charging.current(at: t + .seconds(59)) == false)
        precondition(charging.current(at: t + .seconds(60)) == nil)
        precondition(level.current(at: t + .seconds(60)) == 64)
        precondition(level.current(at: t + .seconds(90)) == nil)
        level.set(100, at: t)
        level.set(nil, at: t + .seconds(1))
        precondition(level.current(at: t + .seconds(2)) == nil)
        print("PASS Lenovo pen selection, BAS readings, independent expiry and idle stop")
    }
}
