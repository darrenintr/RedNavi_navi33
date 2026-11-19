// Crops a region of a PNG and scales it up, so that a small part of a screen
// recording can be looked at.
//
//     swiftc -O rn_crop.swift -o build/rn_crop
//     ./build/rn_crop in.png out.png x y w h scale
import AppKit
import Foundation

let args = CommandLine.arguments
guard args.count >= 8 else {
    FileHandle.standardError.write("usage: rn_crop in.png out.png x y w h scale\n".data(using: .utf8)!)
    exit(1)
}
guard let img = NSImage(contentsOfFile: args[1]),
      let cg = img.cgImage(forProposedRect: nil, context: nil, hints: nil) else { exit(1) }
let x = Int(args[3])!, y = Int(args[4])!, w = Int(args[5])!, h = Int(args[6])!
let scale = Double(args[7])!
let rect = CGRect(x: x, y: y, width: w, height: h).integral
guard let cropped = cg.cropping(to: rect) else { exit(1) }
let outW = Int(Double(cropped.width) * scale), outH = Int(Double(cropped.height) * scale)
let space = CGColorSpaceCreateDeviceRGB()
guard let ctx = CGContext(data: nil, width: outW, height: outH, bitsPerComponent: 8, bytesPerRow: 0,
                          space: space, bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue) else { exit(1) }
ctx.interpolationQuality = .none
ctx.draw(cropped, in: CGRect(x: 0, y: 0, width: outW, height: outH))
guard let out = ctx.makeImage() else { exit(1) }
let rep = NSBitmapImageRep(cgImage: out)
guard let data = rep.representation(using: .png, properties: [:]) else { exit(1) }
try data.write(to: URL(fileURLWithPath: args[2]))
print("\(args[2]) \(outW)x\(outH)")