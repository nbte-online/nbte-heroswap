// hero_compare.swift - "before | after" picture of a hero swap on the iDrive-like dark background (no Pillow).
// Usage: swift hero_compare.swift BEFORE.png AFTER.png OUT.png
import AppKit

let a = CommandLine.arguments
guard a.count == 4, let before = NSImage(contentsOfFile: a[1]), let after = NSImage(contentsOfFile: a[2]) else {
    FileHandle.standardError.write("usage: swift hero_compare.swift BEFORE.png AFTER.png OUT.png\n".data(using: .utf8)!)
    exit(64)
}
let cellW = 378.0, cellH = 243.0, pad = 24.0, label = 34.0
let W = Int(pad * 3 + cellW * 2), H = Int(pad * 2 + label + cellH)
guard let rep = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: W, pixelsHigh: H, bitsPerSample: 8, samplesPerPixel: 4,
                                 hasAlpha: true, isPlanar: false, colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0)
else { exit(1) }
NSGraphicsContext.saveGraphicsState()
NSGraphicsContext.current = NSGraphicsContext(bitmapImageRep: rep)
let bg = NSGradient(starting: NSColor(white: 0.20, alpha: 1), ending: NSColor(white: 0.05, alpha: 1))!
bg.draw(in: NSRect(x: 0, y: 0, width: W, height: H), angle: 90)
let attrs: [NSAttributedString.Key: Any] = [.font: NSFont.systemFont(ofSize: 20, weight: .medium),
                                            .foregroundColor: NSColor(white: 0.85, alpha: 1)]
for (i, (img, title)) in [(before, "Before (stock)"), (after, "After")].enumerated() {
    let x = pad + Double(i) * (cellW + pad)
    NSColor(white: 1, alpha: 0.06).setFill()
    NSRect(x: x, y: pad, width: cellW, height: cellH).fill()
    img.draw(in: NSRect(x: x, y: pad, width: cellW, height: cellH), from: .zero, operation: .sourceOver, fraction: 1)
    (title as NSString).draw(at: NSPoint(x: x, y: pad + cellH + 6), withAttributes: attrs)
}
NSGraphicsContext.restoreGraphicsState()
guard let png = rep.representation(using: .png, properties: [:]) else { exit(1) }
try png.write(to: URL(fileURLWithPath: a[3]))
print("wrote \(a[3]) \(W)x\(H)")
