// Makes a contact sheet of PNG frames, so that many frames can be looked at in
// one picture.
//
//     swiftc -O rn_sheet.swift -o build/rn_sheet
//     ./build/rn_sheet out.png cols rows width frame-*.png
import AppKit
import Foundation

let args = CommandLine.arguments
guard args.count >= 6 else {
    FileHandle.standardError.write("usage: rn_sheet out.png cols rows width frame...png\n".data(using: .utf8)!)
    exit(1)
}
let outPath = args[1]
let cols = Int(args[2])!, rows = Int(args[3])!, cellWidth = Int(args[4])!
let paths = args[5...]

var frames: [(CGImage, CGFloat)] = []
for p in paths {
    guard let img = NSImage(contentsOfFile: p),
          let cg = img.cgImage(forProposedRect: nil, context: nil, hints: nil) else { continue }
    frames.append((cg, CGFloat(cg.height) / CGFloat(cg.width)))
}
guard !frames.isEmpty else {
    FileHandle.standardError.write("no frame could be read\n".data(using: .utf8)!)
    exit(1)
}
let cellHeight = CGFloat(cellWidth) * frames[0].1
let width = CGFloat(cellWidth * cols), height = cellHeight * CGFloat(rows)
let space = CGColorSpaceCreateDeviceRGB()
guard let ctx = CGContext(data: nil, width: Int(width), height: Int(height), bitsPerComponent: 8, bytesPerRow: 0,
                          space: space, bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue) else { exit(1) }
ctx.setFillColor(CGColor(red: 0, green: 0, blue: 0, alpha: 1))
ctx.fill(CGRect(x: 0, y: 0, width: width, height: height))
for (i, frame) in frames.enumerated() {
    let x = CGFloat((i % cols) * cellWidth)
    let y = height - CGFloat(i / cols + 1) * cellHeight
    ctx.draw(frame.0, in: CGRect(x: x, y: y, width: CGFloat(cellWidth), height: cellHeight))
}
guard let out = ctx.makeImage() else { exit(1) }
let rep = NSBitmapImageRep(cgImage: out)
guard let data = rep.representation(using: .png, properties: [:]) else { exit(1) }
try data.write(to: URL(fileURLWithPath: outPath))
print("\(outPath) \(rep.pixelsWide)x\(rep.pixelsHigh) \(frames.count) frames")