// hero_cutout.swift - make an NBT Evo hero image (378x243, transparent background) from a car photo, macOS only.
// Apple Vision (foreground instance mask) cuts the car out; then the edge is retouched like a studio cut-out:
//   - the soft Vision mask is tightened and choked by a pixel or two, so no road/grass rim stays around the car;
//   - edge colours are decontaminated (edge pixels take the colour of the car next to them, not of the background);
//   - the car is scaled with Lanczos and lightly sharpened, the mask is anti-aliased separately;
//   - a soft contact shadow is drawn under the car, as in the stock BMW heroes;
//   - by default the car is fitted into the same box as the stock heroes (x 29..352, y 56..234 of 378x243).
//
//   swift hero_cutout.swift IN.jpg OUT.png [--at X,Y] [--rotate DEG] [--w 378 --h 243]
//                           [--box X0,Y0,X1,Y1 | --margin PX] [--choke PX] [--feather PX] [--sharpen K]
//                           [--shadow 0..1] [--debug DIR]
// --at X,Y   : a point on the wanted car in 0..1 image coords (top-left origin), picks that instance (default: largest)
// --rotate   : degrees counter-clockwise applied to the photo first (to level a tilted photo)
// --box      : target box of the car in output pixels (top-left origin); default is the stock hero box
// --margin   : instead of --box, fill the whole frame minus this margin (the old behaviour)
// --choke    : how far the mask edge is pulled into the car, in photo pixels (default 1.5)
// --feather  : edge softness after the choke, in photo pixels (default 0.8)
// --sharpen  : unsharp-mask amount after scaling (default 0.2, 0 = off)
// --shadow   : contact shadow opacity (default 0.65, 0 = no shadow)
// --debug    : write the intermediate mask / decontaminated colour to DIR
import AppKit
import CoreImage
import Vision

func die(_ s: String) -> Never { FileHandle.standardError.write((s + "\n").data(using: .utf8)!); exit(1) }

var args = Array(CommandLine.arguments.dropFirst())
guard args.count >= 2 else { die("usage: hero_cutout IN OUT.png [--at X,Y] [--rotate DEG] [--box X0,Y0,X1,Y1 | --margin PX] [--shadow A]") }
let inPath = args.removeFirst(), outPath = args.removeFirst()
var at: CGPoint? = nil, rot = 0.0, W = 378, H = 243
var box: [Double]? = [29, 56, 352, 234]
var choke = 1.5, feather = 0.8, sharpen = 0.2, shadowA = 0.65
var debugDir: String? = nil
func nums(_ v: String) -> [Double] { v.split(separator: ",").compactMap { Double($0.trimmingCharacters(in: .whitespaces)) } }
while !args.isEmpty {
    let k = args.removeFirst()
    guard !args.isEmpty else { die("missing value for \(k)") }
    let v = args.removeFirst()
    switch k {
    case "--at": let p = nums(v); guard p.count == 2 else { die("--at X,Y") }; at = CGPoint(x: p[0], y: p[1])
    case "--rotate": rot = Double(v) ?? 0
    case "--w": W = Int(v) ?? W
    case "--h": H = Int(v) ?? H
    case "--box": let b = nums(v); guard b.count == 4, b[2] > b[0], b[3] > b[1] else { die("--box X0,Y0,X1,Y1") }; box = b
    case "--margin": let m = Double(v) ?? 6; box = nil; box = [m, m, Double(W) - m, Double(H) - m]
    case "--choke": choke = max(0, Double(v) ?? choke)
    case "--feather": feather = max(0, Double(v) ?? feather)
    case "--sharpen": sharpen = max(0, Double(v) ?? sharpen)
    case "--shadow": shadowA = min(1, max(0, Double(v) ?? shadowA))
    case "--debug": debugDir = v
    default: die("unknown option \(k)")
    }
}

let srgb = CGColorSpace(name: CGColorSpace.sRGB)!
let ctx = CIContext(options: [.workingColorSpace: srgb, .outputColorSpace: srgb])
guard var src = CIImage(contentsOf: URL(fileURLWithPath: inPath), options: [.applyOrientationProperty: true]) else {
    die("cannot read \(inPath)")
}
src = src.transformed(by: CGAffineTransform(translationX: -src.extent.minX, y: -src.extent.minY))
let full = src.extent

// ---- 1. Vision: pick the car instance -------------------------------------------------------------------------
let req = VNGenerateForegroundInstanceMaskRequest()
let handler = VNImageRequestHandler(ciImage: src)
do { try handler.perform([req]) } catch { die("vision: \(error)") }
guard let obs = req.results?.first else { die("no foreground found") }
let labels = obs.instanceMask
CVPixelBufferLockBaseAddress(labels, .readOnly)
let lw = CVPixelBufferGetWidth(labels), lh = CVPixelBufferGetHeight(labels), lrow = CVPixelBufferGetBytesPerRow(labels)
let lbase = CVPixelBufferGetBaseAddress(labels)!.assumingMemoryBound(to: UInt8.self)
var counts = [Int](repeating: 0, count: 256)
for y in 0..<lh { for x in 0..<lw { counts[Int(lbase[y * lrow + x])] += 1 } }
var pick = 0
if let p = at { pick = Int(lbase[min(lh - 1, Int(p.y * Double(lh))) * lrow + min(lw - 1, Int(p.x * Double(lw)))]) }
if pick == 0 { pick = (1..<256).max(by: { counts[$0] < counts[$1] }) ?? 1 }
CVPixelBufferUnlockBaseAddress(labels, .readOnly)
print("instances:", obs.allInstances.map { "\($0):\(counts[$0])" }.joined(separator: " "), "-> picked", pick)
let maskBuf: CVPixelBuffer
do { maskBuf = try obs.generateScaledMaskForImage(forInstances: IndexSet(integer: pick), from: handler) } catch { die("mask: \(error)") }

// ---- 2. mask: tighten, choke, feather -------------------------------------------------------------------------
// Vision's mask is soft and slightly fat: map 0.30..0.70 to 0..1, then pull the edge in and soften it again.
func levels(_ img: CIImage, _ lo: Double, _ hi: Double) -> CIImage {
    let s = 1 / (hi - lo)
    return img.applyingFilter("CIColorMatrix", parameters: [
        "inputRVector": CIVector(x: s, y: 0, z: 0, w: 0), "inputGVector": CIVector(x: s, y: 0, z: 0, w: 0),
        "inputBVector": CIVector(x: s, y: 0, z: 0, w: 0), "inputAVector": CIVector(x: 0, y: 0, z: 0, w: 0),
        "inputBiasVector": CIVector(x: -lo * s, y: -lo * s, z: -lo * s, w: 1)]).applyingFilter("CIColorClamp").cropped(to: img.extent)
}
func erode(_ img: CIImage, _ r: Double) -> CIImage {
    r < 0.5 ? img : img.clampedToExtent().applyingFilter("CIMorphologyMinimum", parameters: [kCIInputRadiusKey: r]).cropped(to: full)
}
func blur(_ img: CIImage, _ r: Double) -> CIImage {
    r <= 0 ? img : img.clampedToExtent().applyingFilter("CIGaussianBlur", parameters: [kCIInputRadiusKey: r]).cropped(to: full)
}
var rawMask = CIImage(cvPixelBuffer: maskBuf)
rawMask = rawMask.transformed(by: CGAffineTransform(scaleX: full.width / rawMask.extent.width, y: full.height / rawMask.extent.height))
// a tiny blur first removes the stair-steps of the low-res Vision mask before the levels make the edge hard again
let tight = levels(blur(rawMask, 1.5), 0.30, 0.70)
let alpha = levels(blur(erode(tight, choke), feather), 0.0, 1.0)          // final matte
let core = erode(tight, choke + 4)                                         // surely-car pixels, colour source

// ---- 3. colour decontamination ----------------------------------------------------------------------------------
// fill = average colour of the nearby car pixels (blur of src*core / blur of core); near the edge use it instead of src
let clear = CIImage(color: .clear).cropped(to: full)
let srcCore = src.applyingFilter("CIBlendWithMask", parameters: [kCIInputBackgroundImageKey: clear, kCIInputMaskImageKey: core])
let fill = blur(srcCore, 5).composited(over: blur(srcCore, 18)).unpremultiplyingAlpha()
    .applyingFilter("CIColorMatrix", parameters: ["inputAVector": CIVector(x: 0, y: 0, z: 0, w: 0), "inputBiasVector": CIVector(x: 0, y: 0, z: 0, w: 1)]).cropped(to: full)
let inner = blur(erode(tight, choke + 1.5), 1.5)                           // 1 inside, falls to 0 over the edge band
let colour = src.applyingFilter("CIBlendWithMask", parameters: [kCIInputBackgroundImageKey: fill, kCIInputMaskImageKey: inner])

// ---- 4. rotate, crop to the car ---------------------------------------------------------------------------------
func rotated(_ img: CIImage) -> CIImage {
    guard rot != 0 else { return img }
    let c = CGPoint(x: full.midX, y: full.midY)
    let t = CGAffineTransform(translationX: c.x, y: c.y).rotated(by: rot * .pi / 180).translatedBy(x: -c.x, y: -c.y)
    return img.transformed(by: t)
}
let colourR = rotated(colour), alphaR = rotated(alpha)
guard let alphaCG = ctx.createCGImage(alphaR, from: alphaR.extent, format: .RGBA8, colorSpace: srgb) else { die("render mask") }
let aw = alphaCG.width, ah = alphaCG.height
var rgba = [UInt8](repeating: 0, count: aw * ah * 4)
let actx = CGContext(data: &rgba, width: aw, height: ah, bitsPerComponent: 8, bytesPerRow: aw * 4, space: srgb,
                     bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)!
actx.draw(alphaCG, in: CGRect(x: 0, y: 0, width: aw, height: ah))
let am = (0..<(aw * ah)).map { rgba[$0 * 4] }        // the matte is grey: red = coverage
// CG bitmap rows: row 0 = top. Keep only the biggest blob's bbox (ignore stray specks with a column/row count floor).
var colN = [Int](repeating: 0, count: aw), rowN = [Int](repeating: 0, count: ah)
for y in 0..<ah { for x in 0..<aw where am[y * aw + x] > 40 { colN[x] += 1; rowN[y] += 1 } }
let floorPx = 3
guard let bx0 = colN.firstIndex(where: { $0 > floorPx }), let bx1 = colN.lastIndex(where: { $0 > floorPx }),
      let by0 = rowN.firstIndex(where: { $0 > floorPx }), let by1 = rowN.lastIndex(where: { $0 > floorPx }) else { die("empty cut") }
// CI coords are bottom-left origin
let ext = alphaR.extent
let carRect = CGRect(x: ext.minX + Double(bx0), y: ext.minY + Double(ah - 1 - by1), width: Double(bx1 - bx0 + 1), height: Double(by1 - by0 + 1))

// ---- 5. fit into the box, Lanczos, sharpen ----------------------------------------------------------------------
let b = box!
let bw = b[2] - b[0], bh = b[3] - b[1]
let scale = min(bw / carRect.width, bh / carRect.height)
let dw = carRect.width * scale, dh = carRect.height * scale
let ox = b[0] + (bw - dw) / 2                       // centred horizontally in the box
let oyTop = b[3] - dh                               // standing on the bottom of the box (top-left coords)
let oyCI = Double(H) - b[3]                          // bottom edge in CI coords
func place(_ img: CIImage) -> CIImage {
    img.cropped(to: carRect)
        .transformed(by: CGAffineTransform(translationX: -carRect.minX, y: -carRect.minY))
        .applyingFilter("CILanczosScaleTransform", parameters: [kCIInputScaleKey: scale, kCIInputAspectRatioKey: 1.0])
        .transformed(by: CGAffineTransform(translationX: ox, y: oyCI))
}
let outRect = CGRect(x: 0, y: 0, width: W, height: H)
var carRGB = place(colourR.clampedToExtent().cropped(to: carRect.insetBy(dx: -8, dy: -8)))
if sharpen > 0 {
    carRGB = carRGB.clampedToExtent().applyingFilter("CIUnsharpMask", parameters: [kCIInputRadiusKey: 0.8, kCIInputIntensityKey: sharpen])
}
let carA = place(alphaR).cropped(to: outRect)
let carLayer = carRGB.cropped(to: outRect).applyingFilter("CIBlendWithMask", parameters: [
    kCIInputBackgroundImageKey: CIImage(color: .clear).cropped(to: outRect), kCIInputMaskImageKey: carA])

// ---- 6. contact shadow ------------------------------------------------------------------------------------------
// Per column: find where the car ends at the bottom (tyres, splitter) and drop a small dark blob there, so every tyre
// gets its own contact shadow even when the car rolls in a corner; plus a wide faint pool under the whole car.
var scene = CIImage(color: .clear).cropped(to: outRect)
if shadowA > 0 {
    guard let aCG = ctx.createCGImage(carA, from: outRect, format: .RGBA8, colorSpace: srgb) else { die("render shadow mask") }
    var buf = [UInt8](repeating: 0, count: W * H * 4)
    let bc = CGContext(data: &buf, width: W, height: H, bitsPerComponent: 8, bytesPerRow: W * 4, space: srgb,
                       bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)!
    bc.draw(aCG, in: outRect)
    let carTop = oyTop, carBottom = oyTop + dh                        // top-left coords
    let sc = CGContext(data: nil, width: W, height: H, bitsPerComponent: 8, bytesPerRow: W * 4, space: srgb,
                       bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)!
    sc.clear(outRect)
    // CG draws with bottom-left origin: row r of buf (top-left) is y = H-1-r
    for x in 0..<W {
        var yb = -1
        for r in stride(from: H - 1, through: 0, by: -1) where buf[(r * W + x) * 4] > 128 { yb = r; break }
        guard yb >= 0, Double(yb) > carTop + dh * 0.72 else { continue }  // only the low parts (tyres, sills)
        let w = min(1, (Double(yb) - (carTop + dh * 0.72)) / (dh * 0.18))   // lower = darker
        sc.setFillColor(CGColor(srgbRed: 0.03, green: 0.03, blue: 0.04, alpha: 0.5 * w))
        sc.fillEllipse(in: CGRect(x: Double(x) - 2.5, y: Double(H - 1 - yb) - 3.5, width: 5, height: 5))
    }
    let contact = CIImage(cgImage: sc.makeImage()!)
        .applyingFilter("CIGaussianBlur", parameters: [kCIInputRadiusKey: 1.8]).cropped(to: outRect)
    sc.clear(outRect)
    sc.setFillColor(CGColor(srgbRed: 0.03, green: 0.03, blue: 0.04, alpha: 0.8))
    sc.fillEllipse(in: CGRect(x: ox - dw * 0.02, y: Double(H) - carBottom - dh * 0.06, width: dw * 1.04, height: dh * 0.13))
    let pool = CIImage(cgImage: sc.makeImage()!)
        .applyingFilter("CIGaussianBlur", parameters: [kCIInputRadiusKey: 7]).cropped(to: outRect)
    let k = CIVector(x: 0, y: 0, z: 0, w: shadowA)
    scene = contact.applyingFilter("CIColorMatrix", parameters: ["inputAVector": CIVector(x: 0, y: 0, z: 0, w: min(1, shadowA * 1.6))])
        .composited(over: pool.applyingFilter("CIColorMatrix", parameters: ["inputAVector": k])).cropped(to: outRect)
}
let final = carLayer.composited(over: scene).cropped(to: outRect)

// ---- 7. write -------------------------------------------------------------------------------------------------
guard let cg = ctx.createCGImage(final, from: outRect, format: .RGBA8, colorSpace: srgb) else { die("render failed") }
let rep = NSBitmapImageRep(cgImage: cg)
guard let png = rep.representation(using: .png, properties: [:]) else { die("png encode failed") }
do { try png.write(to: URL(fileURLWithPath: outPath)) } catch { die("write: \(error)") }
if let d = debugDir {
    try? FileManager.default.createDirectory(atPath: d, withIntermediateDirectories: true)
    for (name, img) in [("mask", alpha), ("colour", colour)] {
        if let c = ctx.createCGImage(img, from: full), let p = NSBitmapImageRep(cgImage: c).representation(using: .png, properties: [:]) {
            try? p.write(to: URL(fileURLWithPath: "\(d)/\(name).png"))
        }
    }
}
print("wrote \(outPath) \(W)x\(H), car \(Int(dw.rounded()))x\(Int(dh.rounded())) at \(Int(ox.rounded())),\(Int(oyTop.rounded())), rotate \(rot), shadow \(shadowA)")
