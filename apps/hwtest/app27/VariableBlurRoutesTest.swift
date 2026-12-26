import CoreGraphics
import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import Metal
import QuartzCore

/// Core Animation's variable blur drawn by Core Animation itself, twice, a CARenderer into a texture of this process:
/// its mip pyramid made by render passes (Apple's CA_DISABLE_COMPUTE_DOWNSAMPLE_BLUR, set through QuartzCore's own
/// CASetDebugOption) and by its compute kernels. `dispatches_render=` and `dispatches_compute=` the kernel launches the
/// driver encoded for each draw, `differing=` the texels the two draws differ in, `max_diff=` the largest difference
/// of a channel in 255ths, `band_diff=` that difference in each of eight bands of rows (the blur's radius grows down
/// the layer, so each band samples its own levels of the pyramid: a level stored wrong shows in its bands), `flat=`
/// whether a draw is one colour. FAIL: the compute draw launched no kernel, a draw is one colour, a command buffer
/// failed, or a channel differs by more than `tolerance`.
///
/// One test a renderer target, each a context of its own destination format: BGRA8; BGR10_XR, an extended-range
/// context, whose pyramid Core Animation makes RGBA16Float and whose base copy reads an extended-range surface; and
/// RGBA16Float.
struct VariableBlurRoutesTest: HWTest {
    struct Target {
        let id: String
        let format: MTLPixelFormat
        let label: String
    }

    static let bgra8 = Target(id: "gpu.gm20b.ca_variable_blur_routes", format: .bgra8Unorm, label: "a BGRA8")
    static let extendedRange = Target(
        id: "gpu.gm20b.ca_variable_blur_routes_xr", format: .bgr10_xr, label: "an extended-range"
    )
    static let halfFloat = Target(
        id: "gpu.gm20b.ca_variable_blur_routes_half", format: .rgba16Float, label: "a half-float"
    )

    let target: Target
    var id: String { target.id }
    var name: String {
        "Core Animation's variable blur into \(target.label) target draws the same through its compute pyramid as "
            + "through render passes"
    }

    let subsystem = Subsystem.metal
    var timeout: TimeInterval { 60 }

    static let side = 256
    static let bands = 8
    // QuartzCore's render downsample samples at bilinear offsets ±1.96/±3.92 while its compute
    // kernels sample box centers ±2.0/±4.0 and step by integer 2 on odd mip sizes, yielding up to
    // 4 codes of intrinsic difference on 8-pixel stripes.
    static let tolerance = 5
    static let option = "CA_DISABLE_COMPUTE_DOWNSAMPLE_BLUR"

    func run(_ context: TestContext) async throws -> Outcome {
        let gpu = try FacadeRun.device()
        guard GM20BFacade.counters(of: gpu.device)["dispatches"] != nil else {
            return .skip(GM20BFacade.missing("dispatches", on: gpu.device))
        }
        guard let options = CADebugOptions(), let index = options.index(of: Self.option) else {
            return .skip("this QuartzCore has no \(Self.option)")
        }
        guard let scene = VariableBlurScene(side: Self.side) else {
            return .skip("this QuartzCore makes no variableBlur filter")
        }
        let before = GM20BFacade.counters(of: gpu.device)
        var metrics = Metrics()
        var draws: [[Float]] = []
        var launched: [Int] = []
        for (route, renders) in [("render", true), ("compute", false)] {
            options.set(index, renders)
            let already = GM20BFacade.counters(of: gpu.device)["dispatches"] ?? 0
            draws.append(try scene.draw(gpu, target.format))
            launched.append((GM20BFacade.counters(of: gpu.device)["dispatches"] ?? 0) - already)
            metrics.set("dispatches_\(route)", launched.last ?? 0)
        }
        options.set(index, ProcessInfo.processInfo.environment[Self.option] != nil)

        var differing = 0
        var worst = [Int](repeating: 0, count: Self.bands)
        for texel in stride(from: 0, to: draws[0].count, by: 4) {
            let diff = (0 ..< 4).map { abs(draws[0][texel + $0] - draws[1][texel + $0]) }.max() ?? 0
            let codes = Int((diff * 255).rounded())
            let band = texel / 4 / Self.side * Self.bands / Self.side
            differing += codes > 0 ? 1 : 0
            worst[band] = max(worst[band], codes)
        }
        let flat = draws.map { draw in draw.elementsEqual(draw.indices.map { draw[$0 % 4] }) }
        let interiorInset = 32
        let interiorRange = draws.map { draw -> Int in
            var lo: Float = .greatestFiniteMagnitude
            var hi: Float = -.greatestFiniteMagnitude
            for y in interiorInset ..< (Self.side - interiorInset) {
                for x in interiorInset ..< (Self.side - interiorInset) {
                    let base = (y * Self.side + x) * 4
                    for c in 0 ..< 3 {
                        lo = min(lo, draw[base + c])
                        hi = max(hi, draw[base + c])
                    }
                }
            }
            return Int(((hi - lo) * 255).rounded())
        }
        let interiorFlat = interiorRange.contains { $0 == 0 }
        metrics.set("differing", differing)
        metrics.set("max_diff", worst.max() ?? 0)
        metrics.set("band_diff", worst.map(String.init).joined(separator: ","))
        metrics.set("flat", flat.contains(true))
        metrics.set("interior_flat", interiorFlat)
        metrics.set("interior_range", interiorRange.map(String.init).joined(separator: ","))
        return FacadeRun.finish(
            gpu, before: before, metrics: metrics,
            checks: [
                ("the compute draw launched its kernels", launched[1] > launched[0]),
                ("each draw holds the blurred picture", !flat.contains(true) && !interiorFlat),
                ("the two routes draw the same within \(Self.tolerance) codes", (worst.max() ?? 0) <= Self.tolerance),
            ],
            checkRaw: false, pathsKey: nil
        )
    }
}

/// QuartzCore's debug options, by the environment variable each is read from: an option's index differs between builds
private struct CADebugOptions {
    private typealias Name = @convention(c) (UInt32) -> UnsafePointer<CChar>?
    private typealias Set = @convention(c) (UInt32, Bool) -> Void
    private let name: Name
    private let setter: Set

    init?() {
        let everywhere = UnsafeMutableRawPointer(bitPattern: -2)
        guard let name = dlsym(everywhere, "CAGetDebugOptionEnvVariableName"),
              let setter = dlsym(everywhere, "CASetDebugOption")
        else { return nil }
        self.name = unsafeBitCast(name, to: Name.self)
        self.setter = unsafeBitCast(setter, to: Set.self)
    }

    func index(of variable: String) -> UInt32? {
        for index in UInt32(0) ..< 4096 {
            guard let found = name(index) else { return nil }
            if String(cString: found) == variable { return index }
        }
        return nil
    }

    func set(_ index: UInt32, _ on: Bool) { setter(index, on) }
}

/// A striped picture under a variable blur whose radius grows down the layer
private struct VariableBlurScene {
    let root = CALayer()
    let side: Int

    init?(side: Int) {
        guard let filters = NSClassFromString("CAFilter") as? NSObject.Type,
              let filter = filters.perform(NSSelectorFromString("filterWithType:"), with: "variableBlur")?
                .takeUnretainedValue() as? NSObject,
              let picture = Self.image(side, { x, y in
                  let stripe: UInt8 = (x / 8 + y / 8) % 2 == 0 ? 255 : 32
                  return (stripe, UInt8(x * 255 / side), UInt8(y * 255 / side), 255)
              }),
              let mask = Self.image(side, { _, y in (0, 0, 0, UInt8(y * 255 / side)) })
        else { return nil }
        self.side = side
        filter.setValue(24, forKey: "inputRadius")
        filter.setValue(mask, forKey: "inputMaskImage")
        filter.setValue(true, forKey: "inputNormalizeEdges")
        let frame = CGRect(x: 0, y: 0, width: side, height: side)
        root.frame = frame
        root.backgroundColor = CGColor(red: 0.2, green: 0.3, blue: 0.4, alpha: 1)
        let blurred = CALayer()
        blurred.frame = frame.insetBy(dx: 16, dy: 16)
        blurred.contents = picture
        blurred.filters = [filter]
        root.addSublayer(blurred)
    }

    /// The scene drawn into a new texture of `format` of `gpu`'s device: each texel's red, green, blue and alpha
    func draw(_ gpu: GPU, _ format: MTLPixelFormat) throws -> [Float] {
        let descriptor = MTLTextureDescriptor.texture2D(
            format,
            side,
            side,
            usage: [.renderTarget, .shaderRead],
            storage: .shared
        )
        guard let target = gpu.device.makeTexture(descriptor: descriptor) else {
            throw TestFailure("no target of format \(format.rawValue) for Core Animation's renderer")
        }
        let renderer = CARenderer(mtlTexture: target, options: nil)
        renderer.layer = root
        renderer.bounds = root.frame
        CATransaction.flush()
        renderer.beginFrame(atTime: CACurrentMediaTime(), timeStamp: nil)
        renderer.addUpdate(root.frame)
        renderer.render()
        renderer.endFrame()
        // the renderer's command buffers are committed by now: one of this queue's completes after them
        let after = try gpu.commit { _ in }
        after.waitUntilCompleted()
        let size = format == .rgba16Float ? 8 : 4
        var bytes = [UInt8](repeating: 0, count: side * side * size)
        target.getBytes(
            &bytes, bytesPerRow: side * size, from: MTLRegionMake2D(0, 0, side, side), mipmapLevel: 0
        )
        return Self.channels(bytes, format)
    }

    /// Each texel's red, green, blue and alpha of a BGRA8, BGR10_XR or RGBA16Float image's bytes
    private static func channels(_ bytes: [UInt8], _ format: MTLPixelFormat) -> [Float] {
        bytes.withUnsafeBytes { raw in
            switch format {
            case .rgba16Float:
                return raw.bindMemory(to: Float16.self).map(Float.init)
            case .bgr10_xr:
                // a word of three 10-bit codes, blue lowest, each (code - 384) / 510
                return raw.bindMemory(to: UInt32.self).flatMap { word -> [Float] in
                    let code = { (shift: UInt32) in (Float(word >> shift & 0x3ff) - 384) / 510 }
                    return [code(20), code(10), code(0), 1]
                }
            default:
                return stride(from: 0, to: raw.count, by: 4).flatMap { at -> [Float] in
                    [raw[at + 2], raw[at + 1], raw[at], raw[at + 3]].map { Float($0) / 255 }
                }
            }
        }
    }

    private static func image(_ side: Int, _ texel: (Int, Int) -> (UInt8, UInt8, UInt8, UInt8)) -> CGImage? {
        var bytes = [UInt8](repeating: 0, count: side * side * 4)
        for y in 0 ..< side {
            for x in 0 ..< side {
                let (r, g, b, a) = texel(x, y)
                // premultiplied, as Core Animation takes a layer's contents
                let at = (y * side + x) * 4
                bytes[at] = UInt8(Int(r) * Int(a) / 255)
                bytes[at + 1] = UInt8(Int(g) * Int(a) / 255)
                bytes[at + 2] = UInt8(Int(b) * Int(a) / 255)
                bytes[at + 3] = a
            }
        }
        guard let provider = CGDataProvider(data: Data(bytes) as CFData) else { return nil }
        return CGImage(
            width: side, height: side, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: side * 4,
            space: CGColorSpaceCreateDeviceRGB(),
            bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue),
            provider: provider, decode: nil, shouldInterpolate: false, intent: .defaultIntent
        )
    }
}
