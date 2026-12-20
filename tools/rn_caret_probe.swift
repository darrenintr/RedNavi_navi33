// SPDX-License-Identifier: BSD-3-Clause
// Compare lossless, unscaled single-window captures of the empty light
// search field. No live capture, driver access or changes to desktop settings.
// swift tools/rn_caret_probe.swift normal.png sample.png [sample.png ...]
import CoreGraphics
import Foundation
import ImageIO

func fail(_ reason: String) -> Never {
    FileHandle.standardError.write(Data((reason + "\n").utf8))
    exit(2)
}

let width = 640, height = 56
func readField(_ path: String) -> [UInt8] {
    let url = URL(fileURLWithPath: path)
    guard let source = CGImageSourceCreateWithURL(url as CFURL, nil),
          CGImageSourceGetType(source) as String? == "public.png",
          let image = CGImageSourceCreateImageAtIndex(source, 0, nil),
          (image.width == width && image.height == height) ||
          (image.width == width + 80 && image.height == height + 80),
          let space = CGColorSpace(name: CGColorSpace.sRGB),
          let context = CGContext(data: nil, width: width, height: height, bitsPerComponent: 8,
                                  bytesPerRow: width * 4, space: space,
                                  bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue),
          let data = context.data else { fail("Expected a 640x56 or 720x136 window PNG: \(url.lastPathComponent)") }
    // The same field can acquire a 40 px margin on each side. Never rescale glyphs.
    let margin = (image.width - width) / 2
    context.draw(image, in: CGRect(x: -margin, y: -margin, width: image.width, height: image.height))
    return Array(UnsafeBufferPointer(start: data.assumingMemoryBound(to: UInt8.self), count: width * height * 4))
}

// Fit on the left half, score on the right. An integer multiplier describes
// the pixel signature, not a count of actual draw calls. Both models are in
// captured sRGB code values, not claims about the shader's working space.
struct Fit {
    let multiplier: Int
    let exact: Int
    let error: Int
}

func fit(_ train: [Int], _ test: [Int], _ actual: [UInt8], _ predict: (Int, Int) -> Int) -> Fit {
    func loss(_ k: Int) -> Int {
        train.reduce(0) { $0 + abs(Int(actual[4 * $1]) - predict($1, k)) }
    }
    var best = 1, bestLoss = loss(1)
    for k in 2...96 {
        let e = loss(k)
        if e < bestLoss { best = k; bestLoss = e }
    }
    var exact = 0, error = 0
    for j in test {
        let delta = abs(Int(actual[4 * j]) - predict(j, best))
        if delta == 0 { exact += 1 }
        error += delta
    }
    return Fit(multiplier: best, exact: exact, error: error)
}

let args = CommandLine.arguments
guard args.count >= 3 else { fail("usage: rn_caret_probe normal.png sample.png [sample.png ...]") }
let ref = readField(args[1])
let bg = Int(ref[4 * (28 * width + 240)])
let roi = (14..<42).flatMap { y in (64..<215).map { x in y * width + x } }
let ink = roi.map { Int(ref[4 * $0]) }.min()!
guard bg > ink + 32, ink > 10, roi.allSatisfy({ ref[4 * $0 + 3] == 255 && Int(ref[4 * $0]) <= bg }) else {
    fail("Reference must be a normally drawn placeholder on an opaque, flat light background")
}
let edges = roi.filter { Int(ref[4 * $0]) > ink && Int(ref[4 * $0]) < bg }
let train = edges.filter { $0 % width < 140 }, test = edges.filter { $0 % width >= 140 }
guard min(train.count, test.count) >= 50 else { fail("Not enough antialiased edge pixels") }
print("background=\(bg) ink=\(ink) train=\(train.count) test=\(test.count)")
for path in args.dropFirst(2) {
    let sample = readField(path)
    var outside = 0, alpha = 0
    for i in 0..<(width * height) {
        if sample[4 * i + 3] != ref[4 * i + 3] { alpha += 1 }
        if !(59...212).contains(i % width) || !(12...42).contains(i / width) {
            if (0..<3).contains(where: { sample[4 * i + $0] != ref[4 * i + $0] }) { outside += 1 }
        }
    }
    let minus = fit(train, test, sample) { j, k in max(0, bg - k * (bg - Int(ref[4 * j]))) }
    let over = fit(train, test, sample) { j, k in
        Int((Double(bg) * pow(Double(ref[4 * j]) / Double(bg), Double(k))).rounded())
    }
    let mid = test.filter { sample[4 * $0] > 0 && Int(sample[4 * $0]) < bg }
    let midExact = mid.filter { Int(sample[4 * $0]) == bg - minus.multiplier * (bg - Int(ref[4 * $0])) }
    let name = URL(fileURLWithPath: path).lastPathComponent
    print("\(name) outsideRGB=\(outside) alpha=\(alpha) minus(k,exact,L1)=\(minus.multiplier),\(minus.exact),\(minus.error)" +
          " unclipped=\(midExact.count)/\(mid.count) over(k,exact,L1)=\(over.multiplier),\(over.exact),\(over.error)")
}
