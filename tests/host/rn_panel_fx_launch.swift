// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Optional macOS GUI-session test. A background app loads the local candidate
// and checks process selection only. Never instantiate an accelerator or GPU.
import AppKit

@main
struct PanelFXLaunch {
    enum CheckFailure: Error { case clientSelection(String) }
    static let identifier = "org.rednavi.panel.fxlaunchcheck"
    static let candidate = "M2V/RedNaviMTLDriver.bundle/Contents"

    private static func checkClient(in directory: URL) throws {
        let plugin = directory.deletingLastPathComponent().appendingPathComponent(candidate)
            .appendingPathComponent("MacOS/RedNaviMTLDriver").resolvingSymlinksInPath()
        typealias ClientCheck = @convention(c) () -> ObjCBool
        let result: String
        if let handle = dlopen(plugin.path, RTLD_NOW | RTLD_LOCAL),
           let symbol = dlsym(handle, "RNM2VFXClient") {
            let matches = unsafeBitCast(symbol, to: ClientCheck.self)
            let mode = ProcessInfo.processInfo.environment["RN_METALFX_FSR314"] ?? "off"
            let accepted = matches().boolValue
            setenv("RN_METALFX_EXECUTABLE", "/bin/sh", 1)
            result = "mode=\(mode) selected=\(accepted) wrong-executable-rejected=\(!matches().boolValue)"
        } else {
            result = String(cString: dlerror())
        }
        try result.write(to: directory.appendingPathComponent("result"), atomically: true, encoding: .utf8)
    }

    @MainActor static func main() async throws {
        if Bundle.main.bundleIdentifier == identifier {
            try checkClient(in: Bundle.main.bundleURL.deletingLastPathComponent())
            return
        }
        let fs = FileManager.default
        let root = URL(fileURLWithPath: fs.currentDirectoryPath).appendingPathComponent("build/fsr314")
        let driver = Installation.inspect(root.appendingPathComponent(candidate))
        guard driver.hasFX, driver.backend == .external else {
            print("Build the local candidate with make mtl-m2v-fsr314 first")
            exit(2)
        }
        let directory = root.appendingPathComponent(UUID().uuidString)
        try fs.createDirectory(at: directory, withIntermediateDirectories: false)
        defer { try? fs.removeItem(at: directory) }
        let app = directory.appendingPathComponent("FXLaunchCheck.app")
        let contents = app.appendingPathComponent("Contents")
        let mac = contents.appendingPathComponent("MacOS")
        try fs.createDirectory(at: mac, withIntermediateDirectories: true)
        let executable = mac.appendingPathComponent("FXLaunchCheck")
        try fs.copyItem(at: Bundle.main.executableURL!, to: executable)
        let info: [String: Any] = ["CFBundleExecutable": executable.lastPathComponent, "CFBundleIdentifier": identifier,
                                   "CFBundlePackageType": "APPL", "LSBackgroundOnly": true]
        try PropertyListSerialization.data(fromPropertyList: info, format: .xml, options: 0)
            .write(to: contents.appendingPathComponent("Info.plist"))
        let result = directory.appendingPathComponent("result")
        for mode in [FXMode.generate, .scale, .off] {
            let config = NSWorkspace.OpenConfiguration()
            config.activates = false
            config.createsNewApplicationInstance = true
            config.allowsRunningApplicationSubstitution = false
            config.environment = LaunchProfile(fx: mode).environment(for: driver, canRequestMetal4: true,
                                                                     executable: Bundle(url: app)?.executableURL)
            _ = try await NSWorkspace.shared.openApplication(at: app, configuration: config)
            for _ in 0..<100 {
                if fs.fileExists(atPath: result.path) { break }
                try await Task.sleep(for: .milliseconds(100))
            }
            let report = try String(contentsOf: result, encoding: .utf8)
            print("Panel NSWorkspace and M2V client check, " + report)
            guard report == "mode=\(mode.rawValue) selected=\(mode != .off) wrong-executable-rejected=true" else {
                throw CheckFailure.clientSelection(report)
            }
            try fs.removeItem(at: result)
        }
    }
}
