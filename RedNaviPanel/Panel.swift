// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

import SwiftUI

private let accent = Color(red: 1, green: 0.30, blue: 0.34)
private let mint = Color(red: 0.33, green: 0.85, blue: 0.72)
private let surface = Color(red: 0.105, green: 0.112, blue: 0.135)

private enum Page: String, CaseIterable {
    case overview = "效能監測", profiles = "應用程式", scaling = "MetalFX"
    var icon: String {
        switch self {
        case .overview: return "waveform.path.ecg"
        case .profiles: return "gamecontroller"
        case .scaling: return "arrow.up.left.and.arrow.down.right"
        }
    }
}

private extension View {
    func panelCard() -> some View {
        self.padding(20).frame(maxWidth: .infinity, alignment: .leading)
            .background(surface, in: RoundedRectangle(cornerRadius: 14))
            .overlay(RoundedRectangle(cornerRadius: 14).stroke(.white.opacity(0.06)))
    }
}

private struct Reading {
    let time = ProcessInfo.processInfo.systemUptime
    let utilization, temperature, power, fan: Int?

    init(_ gpu: GPU) {
        utilization = gpu.utilization
        temperature = gpu.temperature
        power = gpu.power
        fan = gpu.fan
    }
}

struct Panel: View {
    private static let logo = Bundle.main.url(forResource: "RedNavi", withExtension: "png")
        .flatMap(NSImage.init(contentsOf:))
    @State private var page = Page.overview
    @State private var devices: [GPU] = []
    @State private var selected: UInt64?
    @State private var history: [Reading] = []
    @State private var historyDevice: UInt64?
    @State private var app: URL?
    @State private var installation = Installation.inspect()
    @State private var paused = false
    @State private var loaded = false

    private var gpu: GPU? { devices.first(where: { $0.id == selected }) ?? devices.first }
    private var samples: [Reading] { historyDevice == selected ? history : [] }

    var body: some View {
        VStack(spacing: 0) {
            HStack(spacing: 8) {
                Image(nsImage: Self.logo ?? NSApp.applicationIconImage).resizable().frame(width: 36, height: 36)
                    .clipShape(RoundedRectangle(cornerRadius: 9))
                Text("RedNavi").font(.system(size: 21, weight: .bold)).padding(.trailing, 30)
                ForEach(Page.allCases, id: \.self) { item in
                    Button {
                        page = item
                    } label: {
                        Label(item.rawValue, systemImage: item.icon).font(.headline)
                            .padding(.vertical, 9).padding(.horizontal, 15)
                            .foregroundColor(page == item ? .white : .secondary)
                            .background(page == item ? Color(red: 0.72, green: 0.10, blue: 0.18) : .clear, in: Capsule())
                            .contentShape(Rectangle())
                    }.buttonStyle(.plain)
                }
                Spacer()
                Circle().fill(paused || gpu == nil ? Color.secondary : mint).frame(width: 7, height: 7)
                Text(paused ? "已暫停" : gpu == nil ? (loaded ? "未連線" : "讀取中") : "每秒更新")
                    .foregroundStyle(.secondary)
                Button { paused.toggle() } label: {
                    Image(systemName: paused ? "play.fill" : "pause.fill").frame(width: 20)
                }.help(paused ? "繼續讀取" : "暫停讀取")
            }.padding(.horizontal, 26).padding(.vertical, 16).background(surface)
            Divider()
            ScrollView {
                VStack(alignment: .leading, spacing: 16) {
                    HStack(alignment: .center) {
                        VStack(alignment: .leading, spacing: 6) {
                            Text(gpu?.name ?? "RedNaviAccel2").font(.system(size: 27, weight: .bold))
                            Text(gpu?.chip ?? "未找到 RedNavi 加速器，無法讀取效能資料。")
                                .foregroundStyle(.secondary)
                        }
                        if devices.count > 1 {
                            Picker("顯示卡", selection: $selected) {
                                ForEach(devices) { item in
                                    Text("#\(String(item.id, radix: 16))").tag(Optional(item.id))
                                }
                            }.labelsHidden().fixedSize()
                        }
                        Spacer()
                        VStack(alignment: .trailing, spacing: 6) {
                            Text("磁碟上的 Metal 外掛    \(installation.label)").fontWeight(.medium)
                            Text("Metal Gate    \(gpu?.gateLabel ?? "未知")").foregroundStyle(.secondary)
                        }
                    }.padding(.bottom, 6)
                    switch page {
                    case .overview: overview
                    case .profiles:
                        Profiles(gpu: gpu, installation: installation, app: $app)
                        ClientTable(clients: gpu?.clients ?? [])
                    case .scaling: ScaleGuide(installation: installation)
                    }
                }.padding(26)
            }
        }
        .background(Color(red: 0.058, green: 0.063, blue: 0.08))
        .foregroundStyle(.white).tint(accent).preferredColorScheme(.dark)
        .frame(minWidth: 910, minHeight: 610)
        .task(id: paused) {
            while !paused && !Task.isCancelled {
                let includeClients = page == .profiles
                let (newDevices, disk) = await Task.detached(priority: .utility) {
                    (Registry.read(includeClients: includeClients), Installation.inspect())
                }.value
                guard !Task.isCancelled else { break }
                devices = newDevices
                installation = disk
                loaded = true
                selected = gpu?.id
                let now = ProcessInfo.processInfo.systemUptime
                if historyDevice != selected || now - (history.last?.time ?? now) > 2.5 {
                    history.removeAll()
                }
                historyDevice = selected
                if let gpu {
                    history.append(Reading(gpu))
                    history.removeAll { now - $0.time > 60 }
                }
                try? await Task.sleep(for: .seconds(1))
            }
        }
    }

    private var overview: some View {
        VStack(spacing: 14) {
            HStack(spacing: 14) {
                VStack(alignment: .leading, spacing: 10) {
                    HStack {
                        Label("GPU 使用率", systemImage: "waveform.path.ecg").font(.headline)
                        Spacer()
                        Text("最近 60 秒").font(.callout).foregroundStyle(.secondary)
                    }
                    Text(gpu?.utilization.map { "\($0) %" } ?? "—")
                        .font(.system(size: 36, weight: .semibold, design: .rounded)).monospacedDigit()
                    ActivityChart(history: samples).frame(height: 114)
                }.frame(minHeight: 196).panelCard()
                VStack(alignment: .leading, spacing: 14) {
                    Label("顯存池", systemImage: "memorychip").font(.headline)
                    Text((gpu?.poolGiB ?? "—") + " GiB").font(.title2.bold()).monospacedDigit()
                    if let used = gpu?.used, let free = gpu?.free, used > 0 || free > 0 {
                        GeometryReader { bounds in
                            let fraction = Double(used) / (Double(used) + Double(free))
                            Capsule().fill(.white.opacity(0.10))
                                .overlay(alignment: .leading) {
                                    Capsule().fill(mint).frame(width: fraction * bounds.size.width)
                                }
                        }.frame(height: 7)
                    } else {
                        Divider()
                    }
                    Divider()
                    HStack { Text("核心時脈").foregroundStyle(.secondary); Spacer(); Text(mhz(gpu?.core)) }
                    HStack { Text("記憶體時脈").foregroundStyle(.secondary); Spacer(); Text(mhz(gpu?.memoryClock)) }
                }.monospacedDigit().frame(minHeight: 196).panelCard().frame(width: 300)
            }
            HStack(spacing: 14) {
                sensor("GPU 溫度", "thermometer.medium", \.temperature, "°C", .orange)
                sensor("功耗", "bolt", \.power, "W", mint)
                sensor("風扇轉速", "fanblades", \.fan, "RPM", .cyan)
            }
            HStack {
                Image(systemName: "info.circle")
                Text("讀取 RedNaviAccel2 快取。感測器可能延遲更新，缺少的欄位以「—」顯示。")
                Spacer()
                Text("IORegistry  ·  唯讀")
            }.font(.callout).foregroundStyle(.secondary).padding(.top, 4)
        }
    }

    private func mhz(_ value: Int?) -> String { value.map { "\($0) MHz" } ?? "—" }

    private func sensor(_ title: String, _ symbol: String, _ field: KeyPath<Reading, Int?>,
                        _ unit: String, _ color: Color) -> some View {
        let values = samples.compactMap { $0[keyPath: field] }
        let value = samples.last?[keyPath: field]
        return VStack(alignment: .leading, spacing: 12) {
            Label(title, systemImage: symbol).font(.headline).foregroundStyle(color)
            HStack(alignment: .firstTextBaseline) {
                Text(value.map(String.init) ?? "—").font(.system(size: 28, weight: .semibold)).monospacedDigit()
                Text(unit).foregroundStyle(.secondary)
                Spacer()
                if value != nil, let peak = values.max(), values.count > 1 {
                    HistoryLine(history: samples, field: field, ceiling: max(1, Double(peak) * 1.15), color: color)
                        .frame(width: 82, height: 30)
                        .help("最近 60 秒，峰值 \(peak) \(unit)")
                }
            }
        }.panelCard()
    }
}

private struct ActivityChart: View {
    let history: [Reading]

    var body: some View {
        HStack {
            VStack {
                Text("100")
                Spacer()
                Text("50")
                Spacer()
                Text("0")
            }.font(.caption.monospacedDigit()).foregroundStyle(.secondary)
            HistoryLine(history: history, field: \.utilization, ceiling: 100, color: accent)
                .background {
                    VStack(spacing: 0) {
                        ForEach(0...4, id: \.self) { i in
                            Divider()
                            if i < 4 { Spacer() }
                        }
                    }
                }.padding(.vertical, 6)
        }.accessibilityHidden(true)
    }
}

private struct HistoryLine: View {
    let history: [Reading]
    let field: KeyPath<Reading, Int?>
    let ceiling: Double
    let color: Color

    var body: some View {
        Canvas { context, size in
            guard let last = history.last else { return }
            var previous: CGPoint?
            let shade = GraphicsContext.Shading.linearGradient(Gradient(colors: [color.opacity(0.34), .clear]),
                startPoint: .zero, endPoint: CGPoint(x: 0, y: size.height))
            for sample in history {
                guard let value = sample[keyPath: field] else { previous = nil; continue }
                let point = CGPoint(x: size.width * (1 - (last.time - sample.time) / 60),
                                    y: size.height * (1 - Double(value) / ceiling))
                if let previous {
                    var segment = Path()
                    segment.move(to: previous)
                    segment.addLine(to: point)
                    context.stroke(segment, with: .color(color), style: StrokeStyle(lineWidth: 2, lineCap: .round))
                    segment.addLine(to: CGPoint(x: point.x, y: size.height))
                    segment.addLine(to: CGPoint(x: previous.x, y: size.height))
                    context.fill(segment, with: shade)
                }
                previous = point
            }
            if let point = previous {
                context.fill(Path(ellipseIn: CGRect(x: point.x - 2, y: point.y - 2, width: 4, height: 4)),
                             with: .color(color))
            }
        }.accessibilityHidden(true)
    }
}

private struct Profiles: View {
    let gpu: GPU?
    let installation: Installation
    @Binding var app: URL?
    @State private var profile = LaunchProfile()
    @State private var message = ""
    @State private var launching = false

    private var canRequestMetal4: Bool {
        if #available(macOS 26, *) { return gpu?.device == 0x7480 }
        return false
    }

    private var settings: [String: String] {
        profile.environment(for: installation, canRequestMetal4: canRequestMetal4,
                            executable: app.flatMap { Bundle(url: $0)?.executableURL })
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            HStack {
                Label("啟動設定", systemImage: "slider.horizontal.3").font(.headline)
                Spacer()
                if let app {
                    Image(nsImage: NSWorkspace.shared.icon(forFile: app.path)).resizable().frame(width: 24, height: 24)
                    Text(app.lastPathComponent).lineLimit(1).help(app.path)
                }
                Button("選擇應用程式…", action: choose)
                Button("啟動", action: launch).buttonStyle(.borderedProminent).disabled(app == nil)
            }.disabled(launching)
            Divider()
            HStack(spacing: 22) {
                Toggle("Metal 效能 HUD", isOn: $profile.hud)
                if installation.hasVideo {
                    Toggle("停用 VCN 註冊", isOn: $profile.disableDecoder)
                }
                if installation.backend == .inTree {
                    Toggle("請求 Metal", isOn: $profile.requestMetal)
                    if canRequestMetal4 {
                        Toggle("實驗性 Metal 4", isOn: $profile.metal4)
                    }
                }
                Spacer()
                Button("重設") { profile = LaunchProfile() }
            }.toggleStyle(.switch).controlSize(.small).disabled(app == nil || launching)
            if canRequestMetal4 {
                Picker("MetalFX 轉接", selection: Binding(get: { profile.fx ?? .off }, set: { profile.fx = $0 })) {
                    Text("關閉").tag(FXMode.off)
                    Text("FSR 3.1.4 升頻").tag(FXMode.scale)
                    Text("升頻及補幀").tag(FXMode.generate)
                }.pickerStyle(.segmented).disabled(app == nil || launching)
                Text(installation.hasFX ?
                     "只轉接遊戲已有的 MetalFX 呼叫。補幀需遊戲呼叫插幀器並顯示結果。" :
                     "可儲存偏好。目前的驅動未提供 FSR 3.1.4，啟動時不會套用轉接。")
                    .foregroundStyle(.secondary)
            }
            if !settings.isEmpty {
                Text(settings.filter { $0.key != "RN_METALFX_EXECUTABLE" }
                    .map { "\($0.key)=\($0.value)" }.sorted().joined(separator: "  "))
                    .font(.system(.caption, design: .monospaced)).foregroundStyle(mint)
            }
            Text("設定按路徑自動儲存，只在此處啟動新程序時套用。輔助程序未必繼承，驅動仍會檢查權限。")
                .foregroundStyle(.secondary)
            if !message.isEmpty { Text(message).foregroundStyle(mint) }
        }.panelCard()
        .onAppear { loadProfile() }
        .onChange(of: profile) { updated in
            guard let app else { return }
            message = ""
            UserDefaults.standard.set(try? JSONEncoder().encode(updated), forKey: "profile." + app.path)
        }
    }

    private func choose() {
        let dialog = NSOpenPanel()
        dialog.allowedContentTypes = [.applicationBundle]
        dialog.directoryURL = URL(fileURLWithPath: "/Applications")
        guard dialog.runModal() == .OK, let url = dialog.url else { return }
        message = ""
        app = url
        loadProfile()
    }

    private func loadProfile() {
        guard let app else { return }
        let data = UserDefaults.standard.data(forKey: "profile." + app.path)
        profile = data.flatMap { try? JSONDecoder().decode(LaunchProfile.self, from: $0) } ?? LaunchProfile()
    }

    private func launch() {
        guard let app, let bundle = Bundle(url: app), let identifier = bundle.bundleIdentifier,
              bundle.executableURL != nil else { message = "無法讀取應用程式。"; return }
        guard NSRunningApplication.runningApplications(withBundleIdentifier: identifier).isEmpty else {
            message = "應用程式正在執行。請完整退出後再啟動，既有程序無法更新設定。"
            return
        }
        let config = NSWorkspace.OpenConfiguration()
        config.allowsRunningApplicationSubstitution = false
        config.environment = settings
        launching = true
        NSWorkspace.shared.openApplication(at: app, configuration: config) { _, error in
            DispatchQueue.main.async {
                launching = false
                message = error?.localizedDescription ?? "已送出啟動要求。"
            }
        }
    }
}

private struct ClientTable: View {
    let clients: [GPUClient]

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            Label("程序用量", systemImage: "list.bullet.rectangle").font(.headline)
            Grid(alignment: .trailing, horizontalSpacing: 22, verticalSpacing: 10) {
                GridRow {
                    Text("程序").frame(maxWidth: .infinity, alignment: .leading)
                    Text("顯存 MiB")
                    Text("圖形與運算")
                    Text("視訊")
                    Text("複製")
                }.foregroundStyle(.secondary)
                Divider()
                ForEach(clients) { item in
                    GridRow {
                        Text(item.creator).frame(maxWidth: .infinity, alignment: .leading).lineLimit(1)
                        Text(item.memory.map { String(format: "%.1f", Double($0) / 1048576) } ?? "—")
                        Text(item.graphics.map(String.init) ?? "—")
                        Text(item.video.map(String.init) ?? "—")
                        Text(item.copy.map(String.init) ?? "—")
                    }
                }
            }.monospacedDigit()
            Text(clients.isEmpty ? "暫無程序紀錄。" : "各引擎顯示累計提交次數。驅動可能保留已退出程序的紀錄。")
                .foregroundStyle(.secondary)
        }.panelCard()
    }
}

private struct ScaleGuide: View {
    let installation: Installation
    @State private var mode = ScaleMode.quality
    @State private var width = 1920
    private var height: Int { width * 9 / 16 }

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            HStack {
                Label("MetalFX  ·  時間升頻與補幀", systemImage: "square.3.layers.3d").font(.headline)
                Spacer()
                Text("FSR 3.1.4   ·   離屏實驗版").foregroundStyle(.orange)
            }
            Text("在「應用程式」為遊戲設定轉接。升頻使用預設鏡頭參數，補幀需遊戲提供運動向量、深度及相機資料。")
            Text(installation.hasFX ? "已辨識 FX 實驗版。遊戲仍須通過准入檢查及呼叫 MetalFX。" :
                 "目前安裝的驅動沒有 FX 擴充。設定會保留，遊戲繼續使用原有顯示路徑。")
                .foregroundStyle(.secondary)
        }.panelCard()
        VStack(alignment: .leading, spacing: 20) {
            HStack {
                Label("渲染解析度試算", systemImage: "rectangle.dashed").font(.headline)
                Spacer()
                Picker("輸出", selection: $width) {
                    ForEach([1920, 2560, 3840], id: \.self) { w in
                        Text(verbatim: "\(w) × \(w * 9 / 16)").tag(w)
                    }
                }.fixedSize()
            }
            Picker("升頻模式", selection: $mode) {
                ForEach(ScaleMode.allCases, id: \.self) { Text($0.rawValue) }
            }.pickerStyle(.segmented).labelsHidden()
            HStack(spacing: 18) {
                Text(verbatim: "\(mode.estimate(width)) × \(mode.estimate(height))").foregroundStyle(mint)
                Image(systemName: "arrow.right").foregroundStyle(.secondary)
                Text(verbatim: "\(width) × \(height)")
                Spacer()
                Text(String(format: "%.1f×", mode.ratio)).foregroundStyle(.secondary)
            }.font(.system(size: 25, weight: .semibold, design: .rounded)).monospacedDigit()
            Divider()
            let fraction = mode.pixelFraction(width: width, height: height)
            HStack(spacing: 14) {
                Text("輸入像素佔比").foregroundStyle(.secondary)
                ProgressView(value: fraction).tint(mint).frame(maxWidth: 250)
                Text(String(format: "%.1f%%", fraction * 100)).monospacedDigit()
                Spacer()
                Text("抖動週期").foregroundStyle(.secondary)
                Text("\(mode.jitterPhases(outputWidth: width)) 幀").monospacedDigit()
            }
            Text("試算採用 FSR 3.1.4 的比例和取整方式。像素佔比無法預測 FPS，選擇模式不會改動遊戲或顯示器。")
                .foregroundStyle(.secondary)
        }.panelCard()
    }
}
