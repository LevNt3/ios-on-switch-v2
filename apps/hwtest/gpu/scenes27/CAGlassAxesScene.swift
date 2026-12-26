import Foundation
import HWTestCore
import HWTestGPU
import Metal

/// Which axis of QuartzCore 27's glass background a device gets wrong (ca.sweep's Tgbh/Tgbg states, ui.glass's
/// column_spread): each glass state (Tgbh glass_background_all, Tgbg glass_background_cr, both over the variable blur's
/// vertex function, as caspec.state_line makes them) drawn over a source that varies along x alone and one that varies
/// along y alone, everything else as gpu.ca.glass draws it. Each picture is held to the Mac's: `golden_<state>_<axis>`
/// is that axis's verdict. `<state>_<axis>_along`, `_across`: the picture's mean spread (max - min of a line's
/// luminance, in 255ths) along the source's axis and across it, which say what the device kept of that axis.
struct CAGlassAxesScene: GPUScene {
    let id = "gpu.ca.glass_axes"
    let framework = true
    let name = "CA 27 glass background over one-axis sources: which axis is the Mac's"

    static let size = CAGlassScene.size
    static let states: [(short: String, line: String)] = [
        ("tgbh", CAGlassScene.passes[1].line),
        (
            "tgbg",
            "R ok=1 label=com.apple.coreanimation.PBGRABsovXmw_TgbgA3Xhf_Isrc_Isrc samples=1 topo=0 ds=0/0"
                + " c0=80:15:1:1:5:0:1:5:0 c1=115:0:0:1:0:0:1:0:0 c2=55:0:0:1:0:0:1:0:0"
                + " a0=31:0:1:48:1:1 a1=29:16:1:48:1:1 a2=29:24:1:48:1:1 a3=27:32:1:48:1:1"
                + " | v variable_blur_vert_lph  | f glass_background_cr_lph  | "
        ),
    ]

    static func ramp(alongX: Bool) -> Raster {
        Raster(width: size, height: size, channels: 4) { x, y, c in
            let t = Float(alongX ? x : y) / Float(size - 1)
            return c == 3 ? 1 : min(1, t * Float(c + 1) / 3 + Float(c) / 8)
        }
    }

    static func spread(_ bytes: [UInt8], alongX: Bool) -> Int {
        let luma = { (x: Int, y: Int) -> Int in
            let at = 4 * (y * size + x)
            return (Int(bytes[at + 2]) * 2 + Int(bytes[at + 1]) * 5 + Int(bytes[at])) / 8
        }
        var total = 0
        for line in 0 ..< size {
            let values = (0 ..< size).map { alongX ? luma($0, line) : luma(line, $0) }
            total += (values.max() ?? 0) - (values.min() ?? 0)
        }
        return total / size
    }

    func run(_ gpu: GPU) async throws -> SceneResult {
        var result = SceneResult()
        guard let library = CAGlassScene.loadLibrary(gpu, &result) else { return result }
        let size = Self.size
        let sdf = try await CAGlassScene.makeSDF(gpu, size: size)
        let onFacade = GM20BFacade.kind(of: gpu.device) == "gm20b"
        for (short, text) in Self.states {
            guard let (line, pipeline) = CAGlassScene.prepareState(
                gpu, short: short, text: text, library: library, &result
            ) else { continue }
            for alongX in [true, false] {
                let axis = alongX ? "x" : "y"
                let source = try gpu.texture(.bgra8Unorm, size, size, usage: [.shaderRead])
                try await gpu.upload(
                    Patterns.bytes(Self.ramp(alongX: alongX), .bgra8Unorm), to: source, bytesPerRow: size * 4
                )
                let attachments = try CAGlassScene.makeAttachments(gpu, line: line, size: size)
                let timing = try await CAGlassScene.drawPass(
                    gpu, pipeline: pipeline, attachments: attachments, source: source, sdf: sdf
                )
                let label = "\(short)_\(axis)"
                result.expect(!timing.path.hasPrefix("error:"), "\(label): \(timing.path)")
                if onFacade { result.expect(timing.path == "gm20b", "\(label) drew on \(timing.path), not the driver") }
                let bytes = try await gpu.read(attachments[0], bytesPerPixel: 4)
                result.metrics.set("\(label)_along", Self.spread(bytes, alongX: alongX))
                result.metrics.set("\(label)_across", Self.spread(bytes, alongX: !alongX))
                result.picture(
                    label, bytes: bytes, metalFormat: line.colors[0].format, width: size, height: size,
                    cleared: [0.1, 0.2, 0.3, 1]
                )
            }
        }
        return result
    }
}
