// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

import Foundation

// Presence on disk is only a hint. An existing process can still have an older image mapped.
struct Installation {
    enum Backend: String {
        case external = "rn-m2v", inTree = "RedNaviMTL", unknown = "未辨識"
    }

    var version: String?
    var backend: Backend = .unknown
    var hasVideo = false
    var hasFX = false

    static func inspect(_ contents: URL = URL(fileURLWithPath:
        "/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents")) -> Self {
        func present(_ path: String) -> Bool {
            FileManager.default.isReadableFile(atPath: contents.appendingPathComponent(path).path)
        }
        guard let data = try? Data(contentsOf: contents.appendingPathComponent("Info.plist")),
              let plist = try? PropertyListSerialization.propertyList(from: data, format: nil) as? [String: Any],
              plist["CFBundleIdentifier"] as? String == "org.rednavi.RedNaviMTLDriver",
              present("MacOS/RedNaviMTLDriver") else { return Self() }
        let external = present("MacOS/librn_m2v.dylib")
        let air = present("Resources/vk/librn_air2spirv.dylib")
        let backend: Backend = external ? .external : (air ? .inTree : .unknown)
        return Self(version: plist["CFBundleVersion"] as? String, backend: backend,
                    hasVideo: external ? present("MacOS/librn_vcn.dylib") : air,
                    hasFX: backend != .unknown && plist["RNMetalFXVersion"] as? String == "3.1.4")
    }

    var label: String { [backend.rawValue, version].compactMap { $0 }.joined(separator: "  ") }
}

struct LaunchProfile: Codable, Equatable {
    var hud = false
    var requestMetal = false
    var metal4 = false
    var disableDecoder = false
    // Optional to preserve profiles written before per-game MetalFX routing.
    var fx: FXMode?

    // Only pass known settings on an explicit new launch. The driver still owns admission.
    func environment(for installation: Installation, canRequestMetal4: Bool, executable: URL? = nil) -> [String: String] {
        var result: [String: String] = [:]
        if hud { result["MTL_HUD_ENABLED"] = "1" }
        if installation.hasVideo && disableDecoder { result["RN_VT_DECODER_REGISTER"] = "0" }
        if installation.backend == .inTree {
            if requestMetal { result["RN_METAL_REQUEST"] = "1" }
            if metal4 && canRequestMetal4 { result["RN_MTL_EXPERIMENTAL_METAL4"] = "1" }
        }
        if let fx, fx != .off, canRequestMetal4, installation.hasFX,
           let executable, executable.isFileURL, executable.path.hasPrefix("/") {
            result["RN_METALFX_EXECUTABLE"] = executable.resolvingSymlinksInPath().path
            result["RN_METALFX_FSR314"] = fx.rawValue
            if installation.backend == .inTree { result["RN_MTL_EXPERIMENTAL_METAL4"] = "1" }
        }
        return result
    }
}

enum FXMode: String, Codable { case off, scale, generate }

enum ScaleMode: String, CaseIterable {
    case native = "Native AA", quality = "Quality", balanced = "Balanced"
    case performance = "Performance", ultra = "Ultra Performance"

    var ratio: Double {
        switch self {
        case .native: return 1
        case .quality: return 1.5
        case .balanced: return 1.7
        case .performance: return 2
        case .ultra: return 3
        }
    }

    // ffxFsr3UpscalerGetRenderResolutionFromQualityMode uses Float and truncates.
    func estimate(_ pixels: Int) -> Int { Int(Float(pixels) / Float(ratio)) }

    func jitterPhases(outputWidth: Int) -> Int {
        let input = estimate(outputWidth)
        guard input > 0 else { return 0 }
        let scale = Float(outputWidth) / Float(input)
        return Int(8 * (scale * scale))
    }

    func pixelFraction(width: Int, height: Int) -> Double {
        guard width > 0 && height > 0 else { return 0 }
        return Double(estimate(width)) / Double(width) * Double(estimate(height)) / Double(height)
    }
}

// A missing field must never appear as an idle engine, a stopped fan or a cold GPU.
private func counter(_ value: Any?) -> Int? {
    guard let n = value as? NSNumber, CFGetTypeID(n) != CFBooleanGetTypeID(),
          let count = Int(exactly: n), count >= 0 else { return nil }
    return count
}

struct GPUClient: Identifiable {
    let id: UInt64
    let creator: String
    let memory, graphics, video, copy: Int?

    init?(id: UInt64, fields: [String: Any]) {
        guard let creator = fields["IOUserClientCreator"] as? String else { return nil }
        self.id = id
        self.creator = creator
        memory = counter(fields["vramUsedBytes"])
        graphics = counter(fields["gfxSubmits"])
        video = counter(fields["vcnSubmits"])
        copy = counter(fields["sdmaSubmits"])
    }
}

struct GPU: Identifiable {
    let id: UInt64
    let device: Int?
    let gate: Int?
    let utilization, core, memoryClock, temperature, power, fan, used, free: Int?
    var clients: [GPUClient] = []

    init(id: UInt64, device: Int?, gate: Any?, stats: [String: Any]) {
        self.id = id
        self.device = device
        self.gate = counter(gate)
        let pct = counter(stats["GPU Activity(%)"]) ?? counter(stats["Device Utilization %"])
        utilization = pct.flatMap { $0 <= 100 ? $0 : nil }
        core = counter(stats["Core Clock(MHz)"])
        memoryClock = counter(stats["Memory Clock(MHz)"])
        temperature = counter(stats["Temperature(C)"])
        power = counter(stats["Total Power(W)"])
        fan = counter(stats["Fan Speed(RPM)"])
        used = counter(stats["vramUsedBytes"])
        free = counter(stats["vramFreeBytes"])
    }

    var name: String {
        switch device {
        case 0x7480: return "Radeon RX 7600"
        case 0x747e: return "Radeon RX 7800 XT"
        default: return "RedNaviAccel2"
        }
    }

    var chip: String {
        guard let device else { return "PCI ID 未提供" }
        let family = device == 0x7480 ? "Navi 33  ·  " : device == 0x747e ? "Navi 32  ·  " : ""
        return family + String(format: "1002:%04X", device)
    }

    var gateLabel: String {
        switch gate {
        case 0: return "0  ·  關閉"
        case 1: return "1  ·  允許清單"
        case 2: return "2  ·  全域"
        default: return "未知"
        }
    }

    var poolGiB: String {
        guard let used, let free, used > 0 || free > 0 else { return "—" }
        return String(format: "%.2f / %.2f", Double(used) / 1073741824,
                      (Double(used) + Double(free)) / 1073741824)
    }
}
