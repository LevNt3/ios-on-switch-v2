import CoreVideo
import Foundation
import HWTestCommon
import HWTestCore
import HWTestGPU
import HWTestKit
import Metal

/// More RGB10A8_2P_XR10 (550) storage images in one pass than a draw binds: 25, then 40, 64x64 textures over 'b3a8'
/// pixel buffers, usage ShaderRead|ShaderWrite, written by one pass into a BGRA8 colour that draws a full quad per 16
/// of them, its fragment function writing (0.5, 0.25, -0.25, 0.75) at the pixel into all 16 bound (the last draw binds
/// its first texture again in the slots it has none for). As on an M4 Max (m2v-textures5): the pass completes, and
/// every texel of every texture holds the word 0x27f80100 (bits 30-31 clear) and the alpha byte 191. status: command
/// buffers that failed; path: their paths; textures_written: textures every texel of which holds both, for each count
/// ("25/40"); words_off and alpha_off: texels that do not, over both.
struct XrImagesManyTest: HWTest {
    let id = "gpu.gm20b.xr_images_many"
    let name = "25 and 40 RGB10A8_2P_XR10 storage images written in one pass, 16 a draw, on raw"
    let subsystem = Subsystem.metal
    var timeout: TimeInterval { 60 }

    static let side = 64, slots = 16, counts = [25, 40]
    static let word: UInt32 = 0x27f8_0100, alpha: UInt8 = 191

    func run(_ context: TestContext) async throws -> Outcome {
        try await FacadeRun.judged { gpu, metrics, checks in
            do {
                var paths: [String] = [], written: [String] = []
                var wordsOff = 0, alphaOff = 0
                for count in Self.counts {
                    let (path, texels) = try await Self.written(gpu, count)
                    paths.append(path)
                    guard let texels else { continue }
                    written.append(String(texels.filter { $0.allSatisfy { $0 == Self.texel } }.count))
                    for t in texels.joined() {
                        wordsOff += UInt32(t & 0xffff_ffff) == Self.word ? 0 : 1
                        alphaOff += UInt8(t >> 32) == Self.alpha ? 0 : 1
                    }
                }
                let failed = paths.filter { $0.hasPrefix("error:") }
                metrics.set("status", failed.count)
                metrics.set("path", paths.joined(separator: "/"))
                metrics.set("textures_written", written.joined(separator: "/"))
                metrics.set("words_off", wordsOff)
                metrics.set("alpha_off", alphaOff)
                checks.append(("both passes complete", failed.isEmpty))
                checks.append(("every texture holds the write", written == Self.counts.map(String.init)))
            } catch {
                checks.append(("\(GPU.describe(error))", false))
            }
        }
    }

    static let texel = UInt64(alpha) << 32 | UInt64(word)

    static func image(_ gpu: GPU) throws -> (CVPixelBuffer, MTLTexture) {
        guard let pair = YcbcrTargetTest.surfaceTexture(
            gpu, fourcc: kCVPixelFormatType_30RGBLE_8A_BiPlanar, format: XRTwoPlaneTest.format.rawValue,
            width: side, height: side, usage: [.shaderRead, .shaderWrite], storage: .shared, metalCompatibility: false
        ) else { throw TestFailure("no 550 storage texture over the b3a8 surface") }
        return pair
    }

    /// The pass's path, and each texture's texels (the alpha byte above the word) when it completed
    static func written(_ gpu: GPU, _ count: Int) async throws -> (String, [[UInt64]]?) {
        let images = try (0 ..< count).map { _ in try image(gpu) }
        let colour = try gpu.texture(.bgra8Unorm, side, side)
        let state = try gpu.render(fragment: "xr_write_sixteen", format: .bgra8Unorm)
        let timing = try await gpu.run(tolerateError: true) { commands in
            let encoder = commands.makeRenderCommandEncoder(descriptor: GPU.pass(colour, load: .dontCare))!
            encoder.setRenderPipelineState(state)
            var corners = GPU.fullScreen
            encoder.setVertexBytes(&corners, length: MemoryLayout<SIMD4<Float>>.stride * 4, index: 0)
            for first in stride(from: 0, to: count, by: slots) {
                for slot in 0 ..< slots {
                    let i = first + slot < count ? first + slot : first
                    encoder.setFragmentTexture(images[i].1, index: slot)
                }
                encoder.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4)
            }
            encoder.endEncoding()
        }
        guard !timing.path.hasPrefix("error:") else { return (timing.path, nil) }
        return (timing.path, images.map { XRTwoPlaneTest.planes($0.0, width: side, height: side) })
    }
}
