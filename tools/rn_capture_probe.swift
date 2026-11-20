// Measures what the capture paths of macOS deliver on this machine, at one
// moment, and compares them with the picture the card scans out.
//
//     swiftc -O tools/rn_capture_probe.swift -o build/rn_capture_probe
//     ./build/rn_capture_probe --out /tmp/rn-cap-probe --scanout /tmp/rn-scan-a-1.bmp
//
// Three paths are measured:
//   1. the still capture (CGDisplayCreateImage), the path of `screencapture`
//   2. the ScreenCaptureKit stream (SCStream), the path of the screen recording
//      of QuickTime and of the apps that use ScreenCaptureKit
//   3. the scanout surface dumped from the card (tools/rn_scanout_dump), given
//      as a file
//
// A picture is described by its size, its mean luma, the share of its pixels
// that are near black and a luma histogram with sixteen bins, so that a
// picture that holds the desktop can be told from one that is stale, empty or
// from another moment. Two pictures are compared by the mean distance of their
// colours and by the share of the pixels that differ by more than eight code
// values.
//
// The program needs the permission to record the screen. Without it the still
// capture is empty and the stream cannot start, and the report says so.
import AppKit
import AVFoundation
import CoreGraphics
import CoreImage
import CoreMedia
import Foundation
import ScreenCaptureKit

// ---------------------------------------------------------------- statistics

struct Stats {
    var width = 0
    var height = 0
    var meanLuma = 0.0
    var nearBlackShare = 0.0
    var histogram = [Int](repeating: 0, count: 16)
    var pixels = 0

    func line(_ name: String) -> String {
        let bin = histogram.map { String($0 * 100 / max(pixels, 1)) }.joined(separator: ",")
        return String(format: "%@ %4dx%-4d mean luma %6.1f  near black %5.1f%%  %@",
                      name, width, height, meanLuma, nearBlackShare * 100, bin)
    }
}

// The luma of a pixel in the 0 to 255 range, from the red, green and blue
// bytes in that order.
private func luma(_ r: UInt8, _ g: UInt8, _ b: UInt8) -> Int {
    (Int(r) * 77 + Int(g) * 150 + Int(b) * 29) >> 8
}

// The statistics of a picture held in a buffer of four bytes per pixel. The
// bytes are in blue, green, red order (the order of a BGRA surface) or in red,
// green, blue order, as the flag says.
private func pixelStats(width: Int, height: Int, bytes: UnsafePointer<UInt8>, bytesPerRow: Int, bgra: Bool) -> Stats {
    var s = Stats()
    s.width = width
    s.height = height
    var sum = 0
    var nearBlack = 0
    var counted = 0
    // Every fourth pixel of every fourth row: enough for the shape of a
    // picture, and fast enough to run while the desktop is busy.
    let step = 4
    var y = 0
    while y < height {
        let row = bytes + y * bytesPerRow
        var x = 0
        while x < width {
            let p = row + x * 4
            let r = bgra ? p[2] : p[0]
            let g = p[1]
            let b = bgra ? p[0] : p[2]
            let l = luma(r, g, b)
            sum += l
            if l <= 24 { nearBlack += 1 }
            s.histogram[min(l * 16 / 256, 15)] += 1
            counted += 1
            x += step
        }
        y += step
    }
    s.pixels = counted
    s.meanLuma = counted > 0 ? Double(sum) / Double(counted) : 0
    s.nearBlackShare = counted > 0 ? Double(nearBlack) / Double(counted) : 0
    return s
}

// Draws an image into a buffer of RGBA bytes, so that two pictures can be
// compared with each other.
private func rgba(_ image: CGImage, width: Int, height: Int) -> (bytes: [UInt8], stats: Stats)? {
    var buf = [UInt8](repeating: 0, count: width * height * 4)
    guard let ctx = CGContext(data: &buf, width: width, height: height, bitsPerComponent: 8, bytesPerRow: width * 4,
                              space: CGColorSpaceCreateDeviceRGB(),
                              bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue |
                                          CGBitmapInfo.byteOrder32Little.rawValue) else { return nil }
    ctx.interpolationQuality = .none
    ctx.draw(image, in: CGRect(x: 0, y: 0, width: width, height: height))
    return (buf, pixelStats(width: width, height: height, bytes: buf, bytesPerRow: width * 4, bgra: false))
}

private func compare(_ a: CGImage, _ b: CGImage) -> String {
    let w = 160, h = 90
    guard let x = rgba(a, width: w, height: h), let y = rgba(b, width: w, height: h) else { return "comparison failed" }
    var sum = 0
    var far = 0
    for i in 0..<(w * h) {
        let d0 = abs(Int(x.bytes[i * 4]) - Int(y.bytes[i * 4]))
        let d1 = abs(Int(x.bytes[i * 4 + 1]) - Int(y.bytes[i * 4 + 1]))
        let d2 = abs(Int(x.bytes[i * 4 + 2]) - Int(y.bytes[i * 4 + 2]))
        let d = max(d0, max(d1, d2))
        sum += d
        if d > 8 { far += 1 }
    }
    return String(format: "mean distance %6.1f code values, %5.1f%% of the pixels differ by more than 8",
                  Double(sum) / Double(w * h), Double(far) * 100 / Double(w * h))
}

// The rectangle that holds the pixels that differ between two pictures.
private func differenceBox(_ a: CGImage, _ b: CGImage) -> CGRect? {
    let w = min(a.width, b.width), h = min(a.height, b.height)
    guard let x = rgba(a, width: a.width, height: a.height), let y = rgba(b, width: b.width, height: b.height) else { return nil }
    var minX = w, minY = h, maxX = -1, maxY = -1
    for row in 0..<h {
        for col in 0..<w {
            let i = (row * a.width + col) * 4
            let j = (row * b.width + col) * 4
            let d0 = abs(Int(x.bytes[i]) - Int(y.bytes[j]))
            let d1 = abs(Int(x.bytes[i + 1]) - Int(y.bytes[j + 1]))
            let d2 = abs(Int(x.bytes[i + 2]) - Int(y.bytes[j + 2]))
            if max(d0, max(d1, d2)) > 8 {
                minX = min(minX, col); maxX = max(maxX, col)
                minY = min(minY, row); maxY = max(maxY, row)
            }
        }
    }
    return maxX < 0 ? nil : CGRect(x: minX, y: minY, width: maxX - minX + 1, height: maxY - minY + 1)
}

// ------------------------------------------------------------------ the paths

// The still capture of the main display: the path of `screencapture`. The
// program `screencapture` is run, because the API it uses (CGDisplayCreateImage)
// is gone in the SDK of macOS 15 and the tool is the path a user takes anyway.
private func stillCapture(to path: String) -> CGImage? {
    let p = Process()
    p.executableURL = URL(fileURLWithPath: "/usr/sbin/screencapture")
    p.arguments = ["-x", "-t", "png", path]
    p.standardOutput = FileHandle.nullDevice
    p.standardError = FileHandle.nullDevice
    do {
        try p.run()
        p.waitUntilExit()
    } catch {
        return nil
    }
    guard p.terminationStatus == 0, let image = NSImage(contentsOfFile: path) else { return nil }
    return image.cgImage(forProposedRect: nil, context: nil, hints: nil)
}

// The ScreenCaptureKit stream: the path of the screen recording.
final class Collector: NSObject, SCStreamOutput {
    private let lock = NSLock()
    private var frameStats: [Stats] = []
    private var frameImages: [CGImage] = []
    private var stopped = false

    func stream(_ stream: SCStream, didOutputSampleBuffer sampleBuffer: CMSampleBuffer, of type: SCStreamOutputType) {
        guard type == .screen, let buffer = sampleBuffer.imageBuffer else { return }
        CVPixelBufferLockBaseAddress(buffer, .readOnly)
        defer { CVPixelBufferUnlockBaseAddress(buffer, .readOnly) }
        guard let base = CVPixelBufferGetBaseAddress(buffer) else { return }
        let w = CVPixelBufferGetWidth(buffer), h = CVPixelBufferGetHeight(buffer)
        let bpr = CVPixelBufferGetBytesPerRow(buffer)
        let bytes = base.assumingMemoryBound(to: UInt8.self)
        let s = pixelStats(width: w, height: h, bytes: bytes, bytesPerRow: bpr, bgra: true)
        var image: CGImage?
        let ciContext = CIContext(options: nil)
        let ciImage = CIImage(cvPixelBuffer: buffer)
        if let cg = ciContext.createCGImage(ciImage, from: ciImage.extent) {
            image = cg
        }
        lock.lock()
        frameStats.append(s)
        if let image = image, frameImages.count < 4 { frameImages.append(image) }
        lock.unlock()
    }

    var count: Int {
        lock.lock()
        defer { lock.unlock() }
        return frameStats.count
    }

    func snapshotStats() -> [Stats] {
        lock.lock()
        defer { lock.unlock() }
        return frameStats
    }

    func snapshotImages() -> [CGImage] {
        lock.lock()
        defer { lock.unlock() }
        return frameImages
    }
}

private func writePNG(_ image: CGImage, _ path: String) {
    let rep = NSBitmapImageRep(cgImage: image)
    guard let data = rep.representation(using: .png, properties: [:]) else { return }
    try? data.write(to: URL(fileURLWithPath: path))
}

// ---------------------------------------------------------------------- main

let args = CommandLine.arguments
var outDir = "/tmp/rn-cap-probe"
var scanoutPath: String?
var comparePaths: [String]?
var wantedFrames = 10
var i = 1
while i < args.count {
    switch args[i] {
    case "--out": outDir = args[i + 1]; i += 2
    case "--scanout": scanoutPath = args[i + 1]; i += 2
    case "--frames": wantedFrames = Int(args[i + 1]) ?? 10; i += 2
    case "--compare": comparePaths = [args[i + 1], args[i + 2]]; i += 3
    default: i += 1
    }
}
try? FileManager.default.createDirectory(atPath: outDir, withIntermediateDirectories: true)

var report: [String] = []
func say(_ line: String) {
    print(line)
    report.append(line)
}

if let paths = comparePaths, paths.count == 2 {
    // Two pictures of the same thing: how far apart are they, and where do
    // they differ? A frozen picture and a live one look different here.
    var images: [CGImage] = []
    for p in paths {
        if let image = NSImage(contentsOfFile: p), let cg = image.cgImage(forProposedRect: nil, context: nil, hints: nil) {
            images.append(cg)
        } else {
            say("cannot read \(p)")
        }
    }
    if images.count == 2 {
        say("compare \(paths[0]) and \(paths[1]): " + compare(images[0], images[1]))
        if let box = differenceBox(images[0], images[1]) {
            say(String(format: "the pixels that differ are in the rectangle x %d to %d, y %d to %d of %d by %d",
                       box.minX, box.maxX, box.minY, box.maxY, images[0].width, images[0].height))
        } else {
            say("the two pictures are the same")
        }
    }
    let reportPath = outDir + "/report.txt"
    try? report.joined(separator: "\n").write(toFile: reportPath, atomically: true, encoding: .utf8)
    print("report in \(reportPath)")
    exit(0)
}

let displayID = CGMainDisplayID()
say("main display \(displayID)")

// 1. the still capture
var still: CGImage?
if let image = stillCapture(to: outDir + "/still-raw.png") {
    still = image
    if let s = rgba(image, width: image.width, height: image.height)?.stats {
        say(s.line("still capture"))
    }
    writePNG(image, outDir + "/still.png")
} else {
    say("still capture: no image (no permission to record the screen, or the display is not readable)")
}

// 2. the ScreenCaptureKit stream
var collector: Collector?
let shareable = DispatchSemaphore(value: 0)
var content: SCShareableContent?
var contentError: Error?
Task {
    do {
        content = try await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: true)
    } catch {
        contentError = error
    }
    shareable.signal()
}
shareable.wait()

if let error = contentError {
    say("ScreenCaptureKit: \(error.localizedDescription)")
} else if let content = content {
    say("ScreenCaptureKit: \(content.displays.count) display(s)")
    for d in content.displays {
        say(String(format: "  display %u %ux%u", d.displayID, d.width, d.height))
    }
    if let display = content.displays.first(where: { $0.displayID == displayID }) ?? content.displays.first {
        let config = SCStreamConfiguration()
        config.width = 960
        config.height = 540
        config.minimumFrameInterval = CMTime(value: 1, timescale: 30)
        config.pixelFormat = kCVPixelFormatType_32BGRA
        config.showsCursor = true
        config.queueDepth = 3
        let c = Collector()
        collector = c
        let stream = SCStream(filter: SCContentFilter(display: display, excludingWindows: []), configuration: config, delegate: nil)
        do {
            try stream.addStreamOutput(c, type: SCStreamOutputType.screen, sampleHandlerQueue: DispatchQueue(label: "rn-capture-probe"))
            let started = DispatchSemaphore(value: 0)
            var startError: Error?
            stream.startCapture { error in
                startError = error
                started.signal()
            }
            started.wait()
            if let error = startError {
                say("ScreenCaptureKit: the stream failed to start: \(error.localizedDescription)")
            } else {
                say("ScreenCaptureKit: the stream started, waiting for \(wantedFrames) frames")
                let deadline = Date().addingTimeInterval(10)
                while Date() < deadline {
                    if c.count >= wantedFrames { break }
                    Thread.sleep(forTimeInterval: 0.2)
                }
                stream.stopCapture()
            }
        } catch {
            say("ScreenCaptureKit: the stream failed: \(error.localizedDescription)")
        }
        let frames = c.snapshotStats()
        if frames.isEmpty {
            say("ScreenCaptureKit: no frame arrived")
        } else {
            for (n, s) in frames.enumerated() {
                say(s.line(String(format: "stream frame %d", n)))
            }
        }
        for (n, image) in c.snapshotImages().enumerated() {
            writePNG(image, outDir + "/stream-\(n).png")
        }
    }
} else {
    say("ScreenCaptureKit: no shareable content")
}

// 3. the scanout surface of the card
var scanout: CGImage?
if let path = scanoutPath, let image = NSImage(contentsOfFile: path),
   let cg = image.cgImage(forProposedRect: nil, context: nil, hints: nil) {
    scanout = cg
    if let s = rgba(cg, width: cg.width, height: cg.height)?.stats {
        say(s.line("scanout surface"))
    }
    writePNG(cg, outDir + "/scanout.png")
} else if let path = scanoutPath {
    say("scanout surface: \(path) could not be read")
}

// the comparisons that matter: does the capture show what the card scans out?
if let still = still, let scanout = scanout {
    say("still capture against the scanout surface: " + compare(still, scanout))
}
if let scanout = scanout, let images = collector?.snapshotImages(), !images.isEmpty {
    say("stream frame against the scanout surface: " + compare(images[0], scanout))
}

let reportPath = outDir + "/report.txt"
try? report.joined(separator: "\n").write(toFile: reportPath, atomically: true, encoding: .utf8)
print("report in \(reportPath)")
