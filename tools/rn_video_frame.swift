import AVFoundation
import CoreGraphics
import Foundation
import ImageIO
import UniformTypeIdentifiers

// Extracts a frame of a recording, so that the picture of a recording can be
// compared with the picture of a still capture.
//
//     swiftc -O tools/rn_video_frame.swift -o build/rn_video_frame
//     ./build/rn_video_frame <movie> <seconds> <out.png>
let args = CommandLine.arguments
guard args.count > 3 else { print("usage: rn_video_frame <movie> <seconds> <out.png>"); exit(1) }
let url = URL(fileURLWithPath: args[1])
let seconds = Double(args[2]) ?? 1.0
let asset = AVAsset(url: url)
let generator = AVAssetImageGenerator(asset: asset)
generator.appliesPreferredTrackTransform = true
generator.requestedTimeToleranceBefore = .zero
generator.requestedTimeToleranceAfter = .zero
let time = CMTime(seconds: seconds, preferredTimescale: 600)
let image = try generator.copyCGImage(at: time, actualTime: nil)
let out = URL(fileURLWithPath: args[3])
let dest = CGImageDestinationCreateWithURL(out as CFURL, UTType.png.identifier as CFString, 1, nil)!
CGImageDestinationAddImage(dest, image, nil)
CGImageDestinationFinalize(dest)
print("\(image.width)x\(image.height) -> \(out.path)")
