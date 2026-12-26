import Foundation
import HWTestCore
import HWTestGPU
import UIKit

/// A view's pixels two ways at the screen's scale: as the render server composited them on the GPU
/// (drawHierarchy(afterScreenUpdates:), which renders the window's layers there, backdrop blurs included), and as
/// Core Animation's CPU renderer draws the same layer tree in this process (layer.render(in:), no backdrop blur).
@MainActor
public enum Snapshots {
    public static func composited(_ view: UIView) -> Raster {
        raster(view) { _ in view.drawHierarchy(in: view.bounds, afterScreenUpdates: true) }
    }

    public static func cpu(_ view: UIView) -> Raster {
        raster(view) { view.layer.render(in: $0.cgContext) }
    }

    private static let unorm8Table: [Float] = (0 ..< 256).map { Float($0) / 255 }

    static func raster(_ view: UIView, _ draw: (UIGraphicsImageRendererContext) -> Void) -> Raster {
        let format = UIGraphicsImageRendererFormat()
        format.scale = view.window?.screen.scale ?? UIScreen.main.scale
        format.preferredRange = .standard
        format.opaque = true
        let image = UIGraphicsImageRenderer(size: view.bounds.size, format: format).image(actions: draw).cgImage!
        let width = image.width
        let height = image.height
        let bytesPerRow = width * 4
        let sampleCount = width * height * 3
        let samples = [Float](unsafeUninitializedCapacity: sampleCount) { dst, initializedCount in
            guard sampleCount > 0 else {
                initializedCount = 0
                return
            }
            var bytes = [UInt8](repeating: 0, count: height * bytesPerRow)
            bytes.withUnsafeMutableBufferPointer { raw in
                let context = CGContext(
                    data: raw.baseAddress, width: width, height: height, bitsPerComponent: 8,
                    bytesPerRow: bytesPerRow, space: CGColorSpace(name: CGColorSpace.sRGB)!,
                    bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue
                )!
                context.draw(image, in: CGRect(x: 0, y: 0, width: width, height: height))
                let stride = context.bytesPerRow
                unorm8Table.withUnsafeBufferPointer { lut in
                    let srcBase = raw.baseAddress!
                    let dstBase = dst.baseAddress!
                    let lutBase = lut.baseAddress!
                    for y in 0 ..< height {
                        var sp = srcBase.advanced(by: y * stride)
                        var dp = dstBase.advanced(by: y * width * 3)
                        for _ in 0 ..< width {
                            dp[0] = lutBase[Int(sp[0])]
                            dp[1] = lutBase[Int(sp[1])]
                            dp[2] = lutBase[Int(sp[2])]
                            sp = sp.advanced(by: 4)
                            dp = dp.advanced(by: 3)
                        }
                    }
                }
            }
            initializedCount = sampleCount
        }
        return Raster(width: width, height: height, channels: 3, samples: samples)
    }

    /// A frame whose edges fall on whole pixels, so both renderers place every layer alike.
    public static func aligned(_ rect: CGRect) -> CGRect {
        let scale = UIScreen.main.scale
        let snap = { (v: CGFloat) in (v * scale).rounded() / scale }
        return CGRect(x: snap(rect.minX), y: snap(rect.minY), width: snap(rect.width), height: snap(rect.height))
    }

    /// Waits for the render server to have the view's latest commit on screen.
    public static func settle() async {
        await MainActor.run { CATransaction.flush() }
        try? await Task.sleep(nanoseconds: 300_000_000)
    }
}

/// The composited picture against the CPU's: averaged over 4x4 blocks no block may be more than 24 levels off
/// (anti-aliasing the two renderers do differently averages out; noise, a stray triangle or a streak does not),
/// and no whole column or row may go wrong at full resolution.
public struct CompositeCheck {
    public let label: String
    public let composited: Raster
    public let cpu: Raster

    public init(label: String, composited: Raster, cpu: Raster) {
        self.label = label
        self.composited = composited
        self.cpu = cpu
    }

    var blocks: RasterDiff {
        RasterDiff.compare(composited.boxDownsampled(by: 4), cpu.boxDownsampled(by: 4), tolerance: 24.0 / 255)
    }

    var pixels: RasterDiff { RasterDiff.compare(composited, cpu, tolerance: 48.0 / 255) }

    public func judge(_ metrics: inout Metrics, _ reasons: inout [String], _ prefix: String) {
        let (blocks, pixels) = (blocks, pixels)
        metrics.merge(blocks.metrics(prefix: prefix + "_4x_"))
        metrics.set(prefix + "_px_wrong", pixels.wrong)
        metrics.set(prefix + "_streaks", pixels.streakColumns + pixels.streakRows)
        if !blocks.matches { reasons.append("\(label): 4x4 blocks \(blocks.summary)") }
        if pixels.streakColumns + pixels.streakRows > 0 { reasons.append("\(label): pixels \(pixels.summary)") }
    }

    public func save(to documents: URL, id: String, stem: String) {
        let directory = documents.appendingPathComponent("ui").appendingPathComponent(id)
        try? SceneCheck(label: label, got: composited, want: cpu, diff: pixels).save(to: directory, stem: stem)
    }
}
