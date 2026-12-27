// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

import Foundation

@main
struct PanelTest {
    static func main() throws {
        let empty = GPU(id: 11, device: nil, gate: nil, stats: [:])
        precondition(empty.name == "RedNaviAccel2" && empty.utilization == nil && empty.poolGiB == "—")
        let stats: [String: Any] = [
            "Device Utilization %": 45, "GPU Activity(%)": 0, "Fan Speed(RPM)": 0,
            "vramUsedBytes": 1 << 30, "vramFreeBytes": 7 << 30, "Temperature(C)": -2,
            "Total Power(W)": true, "Core Clock(MHz)": 1700
        ]
        let gpu = GPU(id: 4, device: 0x7480, gate: 2, stats: stats)
        precondition(gpu.name.contains("7600") && gpu.gate == 2 && gpu.core == 1700)
        precondition(gpu.poolGiB == "1.00 / 8.00" && gpu.utilization == 0 && gpu.fan == 0)
        precondition(gpu.temperature == nil && gpu.power == nil)
        let legacy = GPU(id: 3, device: 0x747e, gate: 0, stats: ["Device Utilization %": 101])
        precondition(legacy.name.contains("7800") && legacy.utilization == nil)
        precondition(GPUClient(id: 1, fields: [:]) == nil)
        let client = GPUClient(id: 1, fields: ["IOUserClientCreator": "pid 1, test", "gfxSubmits": 0])
        precondition(client?.graphics == 0 && client?.video == nil)
        precondition(ScaleMode.quality.estimate(1920) == 1280 && ScaleMode.performance.estimate(1080) == 540)
        precondition(ScaleMode.balanced.estimate(2560) == 1505 && ScaleMode.ultra.estimate(3840) == 1280)
        precondition(ScaleMode.quality.estimate(2560) == 1706 && ScaleMode.ultra.estimate(2560) == 853)
        precondition(ScaleMode.balanced.estimate(1080) == 635 && ScaleMode.native.estimate(2160) == 2160)
        precondition(ScaleMode.allCases.map { $0.jitterPhases(outputWidth: 1920) } == [8, 18, 23, 32, 72])
        precondition(ScaleMode.performance.pixelFraction(width: 1920, height: 1080) == 0.25)
        precondition(ScaleMode.quality.jitterPhases(outputWidth: 0) == 0)

        let fm = FileManager.default
        let root = fm.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        try fm.createDirectory(at: root.appendingPathComponent("MacOS"), withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: root) }
        precondition(Installation.inspect(root).backend == .unknown)
        let info = ["CFBundleIdentifier": "org.rednavi.RedNaviMTLDriver", "CFBundleVersion": "0.0.test"]
        try PropertyListEncoder().encode(info).write(to: root.appendingPathComponent("Info.plist"))
        try Data().write(to: root.appendingPathComponent("MacOS/RedNaviMTLDriver"))
        try fm.createDirectory(at: root.appendingPathComponent("Resources/vk"), withIntermediateDirectories: true)
        try Data().write(to: root.appendingPathComponent("Resources/vk/librn_air2spirv.dylib"))
        let local = Installation.inspect(root)
        precondition(local.backend == .inTree && local.version == "0.0.test")
        let request = LaunchProfile(hud: true, requestMetal: true, metal4: true, disableDecoder: true)
        let saved = try JSONDecoder().decode(LaunchProfile.self, from: JSONEncoder().encode(request))
        precondition(saved == request && LaunchProfile().environment(for: local, canRequestMetal4: true).isEmpty)
        let settings = saved.environment(for: local, canRequestMetal4: true)
        precondition(settings["RN_METAL_REQUEST"] == "1" && settings["RN_MTL_EXPERIMENTAL_METAL4"] == "1")
        precondition(saved.environment(for: local, canRequestMetal4: false)["RN_MTL_EXPERIMENTAL_METAL4"] == nil)
        try Data().write(to: root.appendingPathComponent("MacOS/librn_m2v.dylib"))
        let external = Installation.inspect(root)
        precondition(external.backend == .external)
        precondition(saved.environment(for: external, canRequestMetal4: true) == ["MTL_HUD_ENABLED": "1"])
        let game = URL(fileURLWithPath: "/Applications/Test.app/Contents/MacOS/Test")
        var fx = LaunchProfile()
        fx.fx = .generate
        precondition(fx.environment(for: external, canRequestMetal4: true, executable: game).isEmpty)
        var variant = info
        variant["RNMetalFXVersion"] = "3.1.4"
        try PropertyListEncoder().encode(variant).write(to: root.appendingPathComponent("Info.plist"))
        let capable = Installation.inspect(root)
        precondition(capable.hasFX)
        precondition(fx.environment(for: capable, canRequestMetal4: false, executable: game).isEmpty)
        precondition(fx.environment(for: capable, canRequestMetal4: true).isEmpty)
        precondition(fx.environment(for: capable, canRequestMetal4: true, executable: game)
                     == ["RN_METALFX_FSR314": "generate", "RN_METALFX_EXECUTABLE": game.path])
        try Data().write(to: root.appendingPathComponent("MacOS/librn_vcn.dylib"))
        precondition(saved.environment(for: Installation.inspect(root), canRequestMetal4: true)
                        == ["MTL_HUD_ENABLED": "1", "RN_VT_DECODER_REGISTER": "0"])
        print("RedNavi Panel model checks passed")
    }
}
