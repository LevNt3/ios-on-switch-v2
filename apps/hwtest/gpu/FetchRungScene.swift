import Foundation
import HWTestCore
import HWTestGPU
import Metal

/// A Core Animation state that blends by fetching its colour, drawn by the facade with the fetch rung a debug
/// build's probe forces (SwitchMetalDevice switchMetalProbeFetchRung:): 4 its storage form (the fetch and the blend inside the
/// pixel interlock), 2 or 3 its fetch-free form (the ROP's blend or its iterated blend). Each draw is CAStateSweep's
/// with its colours premultiplied, as Core Animation's always are (every attachment cleared, a slanted strip and a
/// rectangle over the pattern) so the two routes' bytes compare, and
/// a full-screen cover, `draws` of them in one command buffer, gives each route's GPU time.
public enum FetchRungScene {
    public static let width = 1280
    public static let height = 720

    /// The facade takes the forced rung for the closure's command buffers; false where it has no probe channel.
    public static func forcing<T>(_ rung: Int, _ device: MTLDevice, _ body: () async throws -> T) async rethrows -> T? {
        try await GM20BFacade.forcingFetchRung(rung, on: device, body)
    }

    /// The first attachment's bytes after CAStateSweep's two draws, and the path the facade drew them on.
    public static func bytes(_ line: PipelineLine, library: MTLLibrary, gpu: GPU) async throws -> (String, [UInt8]) {
        let drawn = try await CAStateSweep.draw(line, library: library, gpu: gpu, premultiplied: true)
        return (drawn.path, drawn.attachments.first ?? [])
    }

    /// The GPU's time of one full-screen draw of the state, the median of `runs` command buffers of `draws` each.
    public static func microseconds(
        _ line: PipelineLine, library: MTLLibrary, gpu: GPU, draws: Int, runs: Int
    ) async throws -> (Double, String) {
        let pipeline = try CAState.pipeline(line, library: library, device: gpu.device)
        let targets = try BlendTwinScene.targets(line, gpu, width, height)
        let source = try CAStateSweep.patternTexture(gpu, premultiplied: true)
        let sampler = try CAStateSweep.linearSampler(gpu.device)
        let cover = CAState.rectangle(x0: -1, y0: -1, x1: 1, y1: 1, color: SIMD4(0.45, 0.1, 0.3, 0.5))
        let draw = { (commands: MTLCommandBuffer) in
            let encoder = commands.makeRenderCommandEncoder(descriptor: BlendTwinScene.pass(targets))!
            encoder.setRenderPipelineState(pipeline)
            CAStateSweep.bind(encoder, source: source, sampler: sampler)
            var vertices = cover
            encoder.setVertexBytes(&vertices, length: MemoryLayout<CAState.Vertex>.stride * vertices.count, index: 1)
            for _ in 0 ..< draws { encoder.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4) }
            encoder.endEncoding()
        }
        _ = try await gpu.run(tolerateError: true, draw)
        var timings: [GPU.Timing] = []
        for _ in 0 ..< runs { timings.append(try await gpu.run(draw)) }
        guard timings.allSatisfy(\.gpuTimed) else { return (0, "untimed") }
        let perDraw = timings.map { $0.gpuMilliseconds * 1000 / Double(draws) }
        return (Stats.percentile(perDraw, 0.5), Set(timings.map(\.path)).sorted().joined(separator: ","))
    }

    /// The largest difference between two RGBA16Float images' halves in 8-bit codes, relative to the value above 1
    /// (tools/gpu/maxwell/rungcheck.py half_codes), and how many halves differ; 255 where one is not finite.
    public static func halfDifference(_ a: [UInt8], _ b: [UInt8]) -> (worst: Int, differing: Int) {
        guard a.count == b.count else { return (Int.max, max(a.count, b.count)) }
        var worst = 0
        var differing = 0
        for at in stride(from: 0, to: a.count - 1, by: 2) {
            let x = Float(Float16(bitPattern: UInt16(a[at]) | UInt16(a[at + 1]) << 8))
            let y = Float(Float16(bitPattern: UInt16(b[at]) | UInt16(b[at + 1]) << 8))
            guard x != y && !(x.isNaN && y.isNaN) else { continue }
            differing += 1
            let codes = x.isFinite && y.isFinite ? Int((abs(x - y) * 255 / max(1, abs(x))).rounded(.up)) : 255
            worst = max(worst, min(codes, 255))
        }
        return (worst, differing)
    }

    /// `layers` draws of a rectangle over the whole of a CAStateSweep-sized target per command buffer, `frames`
    /// command buffers into the same target (the first clears it, the rest load it, as a feedback target is
    /// re-blended frame after frame): the first attachment's bytes, the draws the facade counted on rung 2 in each
    /// command buffer, and the paths drawn.
    public static func stack(
        _ line: PipelineLine, layers: Int, frames: Int, library: MTLLibrary, gpu: GPU
    ) async throws -> (bytes: [UInt8], rung2: [Int], paths: String) {
        let pipeline = try CAState.pipeline(line, library: library, device: gpu.device)
        let targets = try BlendTwinScene.targets(line, gpu, CAStateSweep.width, CAStateSweep.height)
        let source = try CAStateSweep.patternTexture(gpu, premultiplied: true)
        let sampler = try CAStateSweep.linearSampler(gpu.device)
        let layer = CAState.rectangle(x0: -1, y0: -1, x1: 1, y1: 1, color: SIMD4(0.45, 0.1, 0.3, 0.5))
        var counts: [Int] = []
        var paths: Set<String> = []
        for frame in 0 ..< frames {
            let before = GM20BFacade.counters(of: gpu.device)["fetch_rung2"] ?? 0
            let timing = try await gpu.run { commands in
                let pass = BlendTwinScene.pass(targets, load: frame == 0 ? .clear : .load)
                let encoder = commands.makeRenderCommandEncoder(descriptor: pass)!
                encoder.setRenderPipelineState(pipeline)
                CAStateSweep.bind(encoder, source: source, sampler: sampler)
                var vertices = layer.map(CAStateSweep.premultiply)
                encoder.setVertexBytes(
                    &vertices, length: MemoryLayout<CAState.Vertex>.stride * vertices.count, index: 1
                )
                for _ in 0 ..< layers { encoder.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4) }
                encoder.endEncoding()
            }
            paths.insert(timing.path)
            counts.append((GM20BFacade.counters(of: gpu.device)["fetch_rung2"] ?? 0) - before)
        }
        let format = UInt(targets[0].pixelFormat.rawValue)
        guard let bytes = CAStateSweep.bytesPerTexel(format) else { throw TestFailure("attachment format \(format)") }
        let read = try await CAStateSweep.readBack(targets[0], bytesPerPixel: bytes, gpu: gpu)
        return (read, counts, paths.sorted().joined(separator: ","))
    }

    /// The largest difference in codes between two images of one format's bytes, and how many bytes differ.
    public static func difference(_ a: [UInt8], _ b: [UInt8]) -> (worst: Int, differing: Int) {
        guard a.count == b.count else { return (Int.max, max(a.count, b.count)) }
        var worst = 0
        var differing = 0
        for (x, y) in zip(a, b) where x != y {
            worst = max(worst, abs(Int(x) - Int(y)))
            differing += 1
        }
        return (worst, differing)
    }
}
