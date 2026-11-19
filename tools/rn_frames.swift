// Extracts frames of a movie as PNG files, so that a screen recording can be
// looked at without a player.
//
//     swiftc -O rn_frames.swift -o build/rn_frames
//     ./build/rn_frames movie.mov /tmp/frames 0 1 2 5 10
//
// The times are in seconds from the start. Without any time every second is
// taken. The name of a frame is frame-<milliseconds>.png.
import AVFoundation
import AppKit
import Foundation

let args = CommandLine.arguments
guard args.count >= 3 else {
    FileHandle.standardError.write("usage: rn_frames movie.mov outdir [seconds ...]\n".data(using: .utf8)!)
    exit(1)
}
let url = URL(fileURLWithPath: args[1])
let outDir = URL(fileURLWithPath: args[2])
try? FileManager.default.createDirectory(at: outDir, withIntermediateDirectories: true)

let asset = AVURLAsset(url: url)
let duration = CMTimeGetSeconds(asset.duration)
print("duration \(duration) s")
let generator = AVAssetImageGenerator(asset: asset)
generator.appliesPreferredTrackTransform = true
generator.requestedTimeToleranceBefore = CMTime(seconds: 0.05, preferredTimescale: 600)
generator.requestedTimeToleranceAfter = CMTime(seconds: 0.05, preferredTimescale: 600)

var times: [Double] = []
if args.count > 3 {
    times = args[3...].compactMap { Double($0) }
} else {
    var t = 0.0
    while t < duration {
        times.append(t)
        t += 1.0
    }
}
for t in times {
    let time = CMTime(seconds: t, preferredTimescale: 600)
    do {
        let cg = try generator.copyCGImage(at: time, actualTime: nil)
        let rep = NSBitmapImageRep(cgImage: cg)
        guard let data = rep.representation(using: .png, properties: [:]) else { continue }
        let path = outDir.appendingPathComponent(String(format: "frame-%08.3f.png", t))
        try data.write(to: path)
        print("\(path) \(cg.width)x\(cg.height)")
    } catch {
        print("frame \(t) failed: \(error)")
    }
}