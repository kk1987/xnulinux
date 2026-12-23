// SPDX-License-Identifier: GPL-2.0-or-later
// RenderBox draws glyphs and symbols whole from the first frame: swiftc -O test_renderbox.swift -o t && ./t [out.png]
// With RenderBox's uber pipeline on a device that does not order the overlapping fragments of a draw, the hole of the 0 is
// filled and the picture is another one each time.
import AppKit
import SwiftUI

@MainActor func draw() -> NSBitmapImageRep? {
    let view = ZStack {
        Color.white
        VStack {
            Text("0").font(.system(size: 200, weight: .bold)).foregroundStyle(.black)
            HStack { ForEach(["gearshape.fill", "face.smiling"], id: \.self) { Image(systemName: $0).font(.system(size: 90)) } }
        }
    }.frame(width: 400, height: 400).drawingGroup()
    let renderer = ImageRenderer(content: view)
    renderer.scale = 2
    return renderer.cgImage.map { NSBitmapImageRep(cgImage: $0) }
}

MainActor.assumeIsolated {
    _ = NSApplication.shared
    guard let first = draw(), let png = first.representation(using: .png, properties: [:]) else { print("FAIL: no image"); exit(1) }
    if CommandLine.arguments.count > 1 { try? png.write(to: URL(fileURLWithPath: CommandLine.arguments[1])) }
    // Each row through the 0 is ink, hole, ink: runs of dark pixels in the row at its middle
    var top = first.pixelsHigh, bottom = 0
    func dark(_ x: Int, _ y: Int) -> Bool { (first.colorAt(x: x, y: y)?.usingColorSpace(.sRGB)?.redComponent ?? 1) < 0.5 }
    for y in 0..<450 where (0..<first.pixelsWide).contains(where: { dark($0, y) }) { top = min(top, y); bottom = max(bottom, y) }
    var bad = 0
    for y in stride(from: top + (bottom - top) * 3 / 10, to: top + (bottom - top) * 7 / 10, by: 2) {
        var runs = 0, last = false
        for x in 0..<first.pixelsWide { let d = dark(x, y); if d && !last { runs += 1 }; last = d }
        if runs != 2 { bad += 1 }
    }
    print(bad == 0 && bottom > top ? "PASS" : "FAIL: \(bad) rows of the 0 are not ink, hole, ink")
    exit(bad == 0 && bottom > top ? 0 : 1)
}
