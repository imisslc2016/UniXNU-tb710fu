// SPDX-License-Identifier: BSD-2-Clause-Patent
// Model names and the legacy charging byte are based on the TB710FU Android
// PenController.java (sungwon1002/android_device_lenovo_TB710FU@c7417afe).
import Combine
import CoreBluetooth
import Foundation

// Keep the policy independent of CoreBluetooth objects. Nothing in this
// type starts Bluetooth, records an identifier, or reads the tablet battery.
enum TBPenBAS {
    private static func supported(_ name: String?) -> Bool {
        switch name?.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() {
        case "lenovo tab pen pro", "lenovo tab pen pro 2",
             "lenovo tab pen plus", "lenovo precision pen 3": return true
        default: return false
        }
    }

    enum Match: Equatable { case none, one(Int), multiple }
    static func select(_ names: [String?]) -> Match {
        var selected: Int?
        for index in names.indices where supported(names[index]) {
            guard selected == nil else { return .multiple }
            selected = index
        }
        if let selected { return .one(selected) }
        return .none
    }

    static func level(_ data: Data?) -> Int? {
        guard let data, data.count == 1, let byte = data.first, byte <= 100 else { return nil }
        return Int(byte)
    }

    static func charging(_ data: Data?, legacy: Bool) -> Bool? {
        guard let data else { return nil }
        // 2A1A is not the BAS 1.1 Battery Level Status. Only the exact
        // charging value is evidenced by the same-board Lenovo implementation.
        if legacy { return data.count == 1 && data.first == 0x30 ? true : nil }

        // BAS 1.1 §3.2.1 / GSS Battery Level Status (2BED). Flags, a
        // little-endian Power State, then zero or more optional fields.
        guard (3...7).contains(data.count) else { return nil }
        let b = Array(data)
        let flags = b[0]
        let idBytes = flags & 1 == 0 ? 0 : 2
        let hasLevel = flags & 2 != 0
        let extraBytes = flags & 4 == 0 ? 0 : 1
        guard flags & 0xf8 == 0, b.count == 3 + idBytes + (hasLevel ? 1 : 0) + extraBytes,
              b[1] & 1 != 0, b[2] & 0x80 == 0,
              !hasLevel || b[3 + idBytes] <= 100 else { return nil }
        switch (b[1] >> 5) & 3 {
        case 1: return true
        case 2, 3: return false
        default: return nil
        }
    }
}

// Expire each field independently, including time spent asleep. Receiving
// a new percentage must never refresh an old charging indication.
struct TBPenReading<Value> {
    private var sample: (Value, ContinuousClock.Instant)?
    mutating func set(_ value: Value?, at now: ContinuousClock.Instant) {
        sample = value.map { ($0, now) }
    }
    mutating func current(at now: ContinuousClock.Instant) -> Value? {
        guard let (value, time) = sample, time <= now, now < time + .seconds(60) else {
            sample = nil
            return nil
        }
        return value
    }
}

@MainActor
final class TBPenBattery: ObservableObject {
    static let shared = TBPenBattery()
    @Published private(set) var level: Int?
    @Published private(set) var charging: Bool?
    @Published private(set) var connected: Bool = false
    @Published private(set) var stateText: String = "未开启"
    private var session: TBPenSession?

    private init() {}

    func start() {
        guard session == nil else { return }
        update("正在检查蓝牙")
        let reader = TBPenSession()
        session = reader
        reader.start(self)
    }

    func stop() {
        session?.stop()
        session = nil
        update("未开启")
    }

    fileprivate func update(_ text: String, linked: Bool = false, percent: Int? = nil, charge: Bool? = nil) {
        if level != percent { level = percent }
        if charging != charge { charging = charge }
        if connected != linked { connected = linked }
        if stateText != text { stateText = text }
    }
}

// The manager and both delegates run on the main queue. Each opt-in owns
// a fresh session so a delayed callback cannot repopulate a stopped reader.
@MainActor
private final class TBPenSession: NSObject, @preconcurrency CBCentralManagerDelegate,
                                 @preconcurrency CBPeripheralDelegate {
    private let bas = CBUUID(string: "180F")
    private let percent = CBUUID(string: "2A19")
    private let power = CBUUID(string: "2BED")
    private let legacy = CBUUID(string: "2A1A")
    private weak var owner: TBPenBattery?
    private var manager: CBCentralManager?
    private var pen: CBPeripheral?
    private var battery: CBService?
    private var levelChar: CBCharacteristic?
    private var chargeChar: CBCharacteristic?
    private var level = TBPenReading<Int>()
    private var charging = TBPenReading<Bool>()
    private var timer: Task<Void, Never>?
    private var deadline: ContinuousClock.Instant?
    private var nextRead: ContinuousClock.Instant?
    private var retryAfter: ContinuousClock.Instant?

    func start(_ owner: TBPenBattery) {
        self.owner = owner
        manager = CBCentralManager(delegate: self, queue: .main,
                                   options: [CBCentralManagerOptionShowPowerAlertKey: false])
    }

    func stop() {
        owner = nil
        timer?.cancel()
        timer = nil
        manager?.delegate = nil
        releasePen()
        manager = nil
    }

    private func releasePen() {
        let prior = pen
        pen = nil
        prior?.delegate = nil
        if let prior, manager?.state == .poweredOn, prior.state != .disconnected {
            manager?.cancelPeripheralConnection(prior)
        }
        battery = nil
        levelChar = nil
        chargeChar = nil
        level = TBPenReading()
        charging = TBPenReading()
        deadline = nil
        nextRead = nil
    }

    private func failed(_ text: String) {
        releasePen()
        retryAfter = ContinuousClock.now + .seconds(30)
        owner?.update(text)
    }

    func centralManagerDidUpdateState(_ central: CBCentralManager) {
        guard central === manager else { return }
        timer?.cancel()
        timer = nil
        retryAfter = nil
        guard central.state == .poweredOn else {
            releasePen()
            switch central.state {
            case .unauthorized: owner?.update("未获蓝牙权限")
            case .poweredOff: owner?.update("蓝牙已关闭")
            case .unsupported: owner?.update("蓝牙不可用")
            default: owner?.update("正在检查蓝牙")
            }
            return
        }
        poll()
        timer = Task { @MainActor [weak self] in
            while !Task.isCancelled {
                do { try await Task.sleep(for: .seconds(5)) } catch { return }
                self?.poll()
            }
        }
    }

    private func selectedPen() -> CBPeripheral? {
        guard let manager, manager.state == .poweredOn else { return nil }
        let devices = manager.retrieveConnectedPeripherals(withServices: [bas])
        let match = TBPenBAS.select(devices.map { $0.name })
        switch match {
        case .one(let index): return devices[index]
        case .none, .multiple:
            releasePen()
            retryAfter = nil
            if case .multiple = match { owner?.update("连接了多支联想笔") }
            else { owner?.update("未发现已连接的联想笔") }
            return nil
        }
    }

    // Recheck at asynchronous boundaries as well as at the periodic refresh.
    // A second pen may have appeared during discovery or before a read returns.
    private func current(_ peripheral: CBPeripheral) -> Bool {
        guard peripheral === pen, peripheral.state == .connected,
              let candidate = selectedPen() else { return false }
        guard candidate.identifier == peripheral.identifier else {
            releasePen()
            owner?.update("手写笔已变更")
            return false
        }
        return true
    }

    private func poll() {
        guard let manager, let candidate = selectedPen() else { return }
        let now = ContinuousClock.now
        if let pen, pen.identifier != candidate.identifier { releasePen() }
        if pen == nil {
            if let retryAfter, now < retryAfter { return }
            // Apple requires a local GATT connection even for an existing
            // system connection. Never initiate one from a stored identifier.
            pen = candidate
            candidate.delegate = self
            deadline = now + .seconds(10)
            owner?.update("正在读取手写笔")
            manager.connect(candidate, options: nil)
            return
        }
        if let deadline {
            if now >= deadline { failed("读取手写笔超时") }
            return
        }
        guard let pen, pen.state == .connected else { failed("手写笔已断开"); return }
        if let nextRead, now >= nextRead { readBattery(pen) }
        publish()
    }

    func centralManager(_ central: CBCentralManager, didConnect peripheral: CBPeripheral) {
        guard central === manager, current(peripheral) else { return }
        owner?.update("正在读取电量", linked: true)
        peripheral.discoverServices([bas])
    }

    func centralManager(_ central: CBCentralManager, didFailToConnect peripheral: CBPeripheral, error: Error?) {
        if central === manager && peripheral === pen { failed("无法读取手写笔") }
    }

    func centralManager(_ central: CBCentralManager, didDisconnectPeripheral peripheral: CBPeripheral, error: Error?) {
        if central === manager && peripheral === pen { failed("手写笔已断开") }
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverServices error: Error?) {
        guard current(peripheral) else { return }
        let services = peripheral.services?.filter { $0.uuid == bas } ?? []
        guard error == nil, services.count == 1, let service = services.first else {
            failed("无法确认手写笔电池"); return
        }
        battery = service
        peripheral.discoverCharacteristics([percent, power, legacy], for: service)
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverCharacteristicsFor service: CBService, error: Error?) {
        guard service === battery, current(peripheral) else { return }
        let chars = service.characteristics ?? []
        func unique(_ uuid: CBUUID) -> CBCharacteristic? {
            let matches = chars.filter { $0.uuid == uuid }
            return matches.count == 1 ? matches.first : nil
        }
        guard error == nil, let value = unique(percent), value.properties.contains(.read) else {
            failed("手写笔未提供可读电量"); return
        }
        levelChar = value
        chargeChar = unique(power) ?? unique(legacy)
        deadline = nil
        // Some pens expose power state only through GATT notifications.
        // Do not request an encrypted subscription or write a vendor command.
        if let status = chargeChar, !status.properties.contains(.read),
           !status.properties.intersection([.notify, .indicate]).isEmpty,
           status.properties.intersection([.notifyEncryptionRequired, .indicateEncryptionRequired]).isEmpty {
            peripheral.setNotifyValue(true, for: status)
        }
        readBattery(peripheral)
    }

    private func readBattery(_ peripheral: CBPeripheral) {
        nextRead = ContinuousClock.now + .seconds(30)
        if let levelChar { peripheral.readValue(for: levelChar) }
        if let chargeChar, chargeChar.properties.contains(.read) { peripheral.readValue(for: chargeChar) }
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateValueFor characteristic: CBCharacteristic, error: Error?) {
        guard current(peripheral) else { return }
        let data = error == nil ? characteristic.value : nil
        if characteristic === levelChar {
            level.set(TBPenBAS.level(data), at: .now)
        } else if characteristic === chargeChar {
            charging.set(TBPenBAS.charging(data, legacy: characteristic.uuid == legacy), at: .now)
        } else { return }
        publish()
    }

    func peripheral(_ peripheral: CBPeripheral, didModifyServices invalidatedServices: [CBService]) {
        if peripheral === pen && invalidatedServices.contains(where: { $0 === battery }) {
            failed("手写笔服务已变更")
        }
    }

    private func publish() {
        let now = ContinuousClock.now
        let value = level.current(at: now)
        owner?.update(value == nil ? "暂无有效电量" : "已连接", linked: true,
                      percent: value, charge: charging.current(at: now))
    }
}
