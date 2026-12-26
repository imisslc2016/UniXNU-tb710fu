// SPDX-License-Identifier: BSD-2-Clause-Patent
// CoreAudio destination selection for TB710FU. The built-in HAL is a single
// device with two physical destinations. A USB DAC remains a separate device.
import CoreAudio
import Darwin
import Foundation

struct TBAudioOutput: Identifiable, Equatable, Sendable {
    let id: AudioDeviceID
    let uid: String
    let name: String
    let transport: UInt32

    var isBoard: Bool { uid == "Tb710fuSpeakersUID" }
    var kind: String {
        if isBoard { return "平板音频" }
        switch transport {
        case kAudioDeviceTransportTypeUSB: return "USB 数字音频"
        case kAudioDeviceTransportTypeBluetooth, kAudioDeviceTransportTypeBluetoothLE: return "蓝牙"
        case kAudioDeviceTransportTypeAirPlay: return "AirPlay"
        case kAudioDeviceTransportTypeDisplayPort: return "DisplayPort"
        case kAudioDeviceTransportTypeHDMI: return "HDMI"
        default: return "系统音频"
        }
    }
}

// Keep the preference, controller and actual audio route distinct.
struct TBDpSound: Equatable, Sendable {
    let preferred: Bool?
    let video: Bool
    let lpcm: Bool
    let enabled: Bool
    let route: Int?
    let completed: Int?

    init(preferred: Bool?, status: String?) {
        self.preferred = preferred
        // EDID text can contain spaces, parentheses and key=value strings.
        // Read fixed fields before the name and only the complete tail after it.
        let line = (status ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
        let head = line[..<(line.range(of: " name=")?.lowerBound ?? line.endIndex)]
        let tail = line.firstMatch(of: #/ bist=([0-9]+) scanout=\(([^()]*)\) audio=\(([^()]*)\)$/#)
        func field(_ key: String, in group: Substring?) -> Int? {
            guard let group else { return nil }
            let words = group.split { $0 == " " || $0 == "(" || $0 == ")" }
            let prefix = key + "="
            let found = words.filter { $0.hasPrefix(prefix) }
            guard found.count == 1, let value = found.first else { return nil }
            return Int(value.dropFirst(prefix.count))
        }
        video = field("stage", in: head) == 5 && field("active", in: tail?.2) == 1 && tail?.1 == "0"
        lpcm = field("sink_lpcm48", in: head) == 1
        enabled = field("ctrl", in: tail?.3) == 1
        route = field("route", in: tail?.3)
        completed = field("done", in: tail?.3)
    }

    var operating: Bool { video && lpcm && enabled && route == 2 }
    var explanation: String {
        if preferred == nil { return "本次启动未开放 DP 音频切换" }
        if route == 3 { return "正在结束外屏音频" }
        if preferred == false { return operating ? "正在切回平板扬声器" : "平板扬声器" }
        if route == nil { return "无法读取外屏状态" }
        if !video { return "等待外屏画面" }
        if !lpcm { return "外屏尚未声明支持 48 kHz 立体声" }
        if route == 255 { return "等待平板音频服务" }
        if route == 4 { return "外屏音频未就绪，请检查音频服务或重新连接" }
        if operating { return "DisplayPort · 48 kHz 立体声" }
        return route == 1 ? "正在连接外屏音频" : "等待外屏音频路径"
    }
}

struct TBAudioSnapshot: Equatable, Sendable {
    let devices: [TBAudioOutput]
    let selection: AudioDeviceID?
    let dp: TBDpSound
    var onBoard: Bool { devices.contains { $0.isBoard && $0.id == selection } }
}

enum TBAudioError: Error, Equatable {
    case deviceGone, unavailable, denied, writeFailed(Int32)
    var message: String {
        switch self {
        case .deviceGone: return "输出设备已断开，请重新选择。"
        case .unavailable: return "当前无法读取音频设备。"
        case .denied: return "系统暂不允许更改这个输出。"
        case .writeFailed(let code): return "系统未完成切换，错误码 \(code)。"
        }
    }
}

protocol TBOutputBackend {
    func snapshot() throws -> TBAudioSnapshot
    func changeDefault(_ device: AudioDeviceID) throws
    func changeDpPreference(_ on: Bool) throws
}

enum TBAudioCommand: Equatable, Sendable {
    case refresh
    case select(TBAudioOutput)
    case preferDp(Bool)

    func run(_ io: TBOutputBackend) throws -> TBAudioSnapshot {
        let current = try io.snapshot()
        switch self {
        case .refresh: return current
        case .select(let choice):
            // Object IDs can be reused after a dock is unplugged.
            guard !choice.uid.isEmpty,
                  current.devices.contains(where: { $0.id == choice.id && $0.uid == choice.uid })
            else { throw TBAudioError.deviceGone }
            guard choice.id != current.selection else { return current }
            try io.changeDefault(choice.id)
        case .preferDp(let preferred):
            guard current.onBoard, let previous = current.dp.preferred else { throw TBAudioError.denied }
            guard preferred != previous else { return current }
            try io.changeDpPreference(preferred)
        }
        return try io.snapshot()
    }
}

struct TBSystemOutput: TBOutputBackend {
    private let system = AudioObjectID(kAudioObjectSystemObject)
    private let global = kAudioObjectPropertyScopeGlobal
    private let output = kAudioObjectPropertyScopeOutput
    private let dpKey = "kern.tb710fu_dp_audio"

    private func address(_ key: AudioObjectPropertySelector,
                         _ scope: AudioObjectPropertyScope) -> AudioObjectPropertyAddress {
        AudioObjectPropertyAddress(mSelector: key, mScope: scope, mElement: kAudioObjectPropertyElementMain)
    }

    private func number(_ id: AudioObjectID, _ key: AudioObjectPropertySelector,
                        _ scope: AudioObjectPropertyScope = kAudioObjectPropertyScopeGlobal) -> UInt32? {
        var a = address(key, scope)
        var data: UInt32 = 0
        var size: UInt32 = 4
        guard AudioObjectGetPropertyData(id, &a, 0, nil, &size, &data) == noErr,
              size == 4 else { return nil }
        return data
    }

    private func string(_ id: AudioObjectID, _ key: AudioObjectPropertySelector) -> String? {
        var a = address(key, global)
        var value: Unmanaged<CFString>?
        var size = UInt32(MemoryLayout<Unmanaged<CFString>?>.size)
        guard AudioObjectGetPropertyData(id, &a, 0, nil, &size, &value) == noErr,
              let value else { return nil }
        return value.takeRetainedValue() as String
    }

    private func outputs() throws -> [TBAudioOutput] {
        var a = address(kAudioHardwarePropertyDevices, global)
        for _ in 0..<2 {
            var size: UInt32 = 0
            guard AudioObjectGetPropertyDataSize(system, &a, 0, nil, &size) == noErr,
                  size <= 4096, size % 4 == 0 else { throw TBAudioError.unavailable }
            if size == 0 { return [] }
            var ids = [AudioDeviceID](repeating: 0, count: Int(size / 4))
            let capacity = size
            let status = ids.withUnsafeMutableBytes {
                AudioObjectGetPropertyData(system, &a, 0, nil, &size, $0.baseAddress!)
            }
            if status != noErr || size > capacity || size % 4 != 0 { continue }
            return ids.prefix(Int(size / 4)).compactMap { id in
                var streams = address(kAudioDevicePropertyStreams, output)
                var bytes: UInt32 = 0
                guard id != kAudioObjectUnknown,
                      number(id, kAudioDevicePropertyDeviceIsAlive) == 1,
                      number(id, kAudioDevicePropertyDeviceCanBeDefaultDevice, output) == 1,
                      AudioObjectGetPropertyDataSize(id, &streams, 0, nil, &bytes) == noErr,
                      bytes >= 4, let uid = string(id, kAudioDevicePropertyDeviceUID), !uid.isEmpty
                else { return nil }
                return TBAudioOutput(id: id, uid: uid, name: string(id, kAudioObjectPropertyName) ?? "音频输出",
                                     transport: number(id, kAudioDevicePropertyTransportType) ?? 0)
            }
        }
        throw TBAudioError.unavailable
    }

    private func status() -> TBDpSound {
        var val: Int32 = 0
        var n = MemoryLayout<Int32>.size
        var preference: Bool?
        if sysctlbyname(dpKey, &val, &n, nil, 0) == 0 && n == 4 && (val == 0 || val == 1) {
            preference = (val == 1)
        }
        var buf = [CChar](repeating: 0, count: 1024)
        n = buf.count - 1
        let rc = sysctlbyname("kern.tb710fu_dp_status", &buf, &n, nil, 0)
        let text = rc == 0 ? buf.withUnsafeBufferPointer { String(cString: $0.baseAddress!) } : nil
        return TBDpSound(preferred: preference, status: text)
    }

    func snapshot() throws -> TBAudioSnapshot {
        TBAudioSnapshot(devices: try outputs(), selection: number(system, kAudioHardwarePropertyDefaultOutputDevice),
                        dp: status())
    }

    func changeDefault(_ device: AudioDeviceID) throws {
        var a = address(kAudioHardwarePropertyDefaultOutputDevice, global)
        var writable: DarwinBoolean = false
        guard AudioObjectIsPropertySettable(system, &a, &writable) == noErr, writable.boolValue
        else { throw TBAudioError.denied }
        var target = device
        let rc = AudioObjectSetPropertyData(system, &a, 0, nil, 4, &target)
        if rc != noErr { throw TBAudioError.writeFailed(rc) }
    }

    func changeDpPreference(_ on: Bool) throws {
        var v: Int32 = on ? 1 : 0
        if sysctlbyname(dpKey, nil, nil, &v, MemoryLayout<Int32>.size) != 0 {
            throw TBAudioError.writeFailed(errno)
        }
    }
}
