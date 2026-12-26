import CoreVideo
import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import HWTestShared
import IOSurface
import Metal
import QuartzCore
import UIKit

struct GPUCompositorBreakdownTest: HWTest {
    let id = "gpu.compositor_breakdown"
    let name = "Compositor-shaped Metal workload: CPU encode, kernel queue, GPU and present breakdown"
    let subsystem = Subsystem.compositor
    var timeout: TimeInterval { 30 }

    static let warmupFrames = 10, measuredFrames = 120, surfaceCount = 16, tileSize = 256

    func run(_ context: TestContext) async throws -> Outcome {
        let gpu = try GPU.make()
        let resources = try CompositorResources(gpu: gpu)
        let (report, paths) = try await MetalBreakdownRun.execute(
            context, gpu: gpu, warmupFrames: Self.warmupFrames, measuredFrames: Self.measuredFrames,
            recordWallAndClock: true
        ) { commands, color, frame, _ in
            resources.encodeFrame(commands, color: color, frame: frame + 1)
        }
        return Self.judge(report, gpu: gpu, paths: paths)
    }

    static func judge(_ report: MetalBreakdownSnapshot, gpu: GPU, paths: CommandPaths) -> Outcome {
        let presentTimes = report.presentedTimes.filter { $0 > 0 }.sorted()
        let presentIntervals = Stats.intervalsMs(from: presentTimes)
        let presentP99 = Stats.percentile(presentIntervals, 0.99)
        let presentMax = presentIntervals.max() ?? 0
        let fps1Pct = Stats.onePercentLowFPS(intervalsMs: presentIntervals)
        let populated = report.gpuMs.count >= max(1, report.frames / 2)

        var metrics = Metrics()
        metrics.set("frames", report.frames)
        metrics.set("nil_drawables", report.nilDrawables)
        metrics.set("failed", report.failed)
        metrics.set("timestamps_populated", populated)
        metrics.set("gpu_clock", report.gpuClock)
        MetalBreakdownRun.recordTimings(
            &metrics, report: report, presentCount: presentTimes.count, presentIntervals: presentIntervals,
            fps1Pct: fps1Pct, includeWallIfUnpopulated: true
        )
        return .judged(
            MetalBreakdownRun.pacingChecks(
                report, presentCount: presentTimes.count, presentP99: presentP99,
                presentMax: presentMax, fps1Pct: fps1Pct
            ), metrics, proof: gpu.proof
        ).onRawPath(paths, device: gpu.device)
    }
}

private final class CompositorResources {
    private static let uvs: [SIMD2<Float>] = [SIMD2(0, 1), SIMD2(1, 1), SIMD2(0, 0), SIMD2(1, 0)]

    let gpu: GPU
    let surfaces: [IOSurface]
    let tileTextures: [MTLTexture]
    let backdrop0, backdrop1, backdrop2: MTLTexture
    let opaqueTextured, alphaTextured, alphaSolid, backdropTextured, backdropBlend: MTLRenderPipelineState
    let depthWrite, depthReadOnly: MTLDepthStencilState
    var depthTexture: MTLTexture?

    init(gpu: GPU) throws {
        self.gpu = gpu
        (surfaces, tileTextures) = try Self.makeSurfaces(gpu: gpu, count: GPUCompositorBreakdownTest.surfaceCount)
        backdrop0 = try gpu.texture(.bgra8Unorm, 640, 360)
        backdrop1 = try gpu.texture(.bgra8Unorm, 320, 180)
        backdrop2 = try gpu.texture(.bgra8Unorm, 320, 180)
        backdropTextured = try gpu.render(vertex: "textured_vertex", fragment: "linear_fragment", format: .bgra8Unorm)
        backdropBlend = try gpu.render(vertex: "textured_vertex", fragment: "linear_fragment", format: .bgra8Unorm) {
            GPU.enableAlphaBlend($0, constantAlpha: true)
        }
        opaqueTextured = try gpu.render(
            vertex: "textured_vertex", fragment: "linear_fragment", format: .bgra8Unorm, depth: .depth32Float
        )
        alphaTextured = try gpu.render(
            vertex: "textured_vertex", fragment: "linear_fragment", format: .bgra8Unorm, depth: .depth32Float
        ) { GPU.enableAlphaBlend($0) }
        alphaSolid = try gpu.render(
            vertex: "quad_vertex", fragment: "solid_fragment", format: .bgra8Unorm, depth: .depth32Float
        ) { GPU.enableAlphaBlend($0) }
        depthWrite = try gpu.depthStencil(.less, write: true)
        depthReadOnly = try gpu.depthStencil(.lessEqual, write: false)
    }

    func depth(width: Int, height: Int) -> MTLTexture? {
        if let existing = depthTexture, existing.width == width, existing.height == height { return existing }
        depthTexture = try? gpu.texture(.depth32Float, width, height, usage: [.renderTarget])
        return depthTexture
    }

    func encodeFrame(_ commands: MTLCommandBuffer, color: MTLTexture, frame: Int) -> Bool {
        guard let depth = depth(width: color.width, height: color.height) else { return false }
        encodeBackdropPasses(commands, frame: frame)
        encodeCompositePass(commands, color: color, depth: depth, frame: frame)
        return true
    }

    private func encodeBackdropPasses(_ commands: MTLCommandBuffer, frame: Int) {
        let phase = Float(frame % 120) / 120
        let pass0 = GPU.pass(backdrop0, clear: MTLClearColor(red: 0.1, green: 0.15, blue: 0.25, alpha: 1))
        if let enc = commands.makeRenderCommandEncoder(descriptor: pass0) {
            enc.setRenderPipelineState(backdropTextured)
            for i in 0 ..< 4 {
                let x = -0.9 + Float(i) * 0.45 + sin(phase * .pi * 2 + Float(i)) * 0.08
                let quad = GPU.quad(x0: x, y0: -0.8, x1: x + 0.4, y1: 0.8, z: 0.5)
                Self.drawTextured(enc, corners: quad, texture: tileTextures[i])
            }
            enc.endEncoding()
        }
        encodeBlurPass(commands, from: backdrop0, to: backdrop1, spread: 0.008)
        encodeBlurPass(commands, from: backdrop1, to: backdrop2, spread: 0.012)
    }

    private func encodeBlurPass(_ commands: MTLCommandBuffer, from src: MTLTexture, to dst: MTLTexture, spread: Float) {
        guard let enc = commands.makeRenderCommandEncoder(descriptor: GPU.pass(dst, clear: GPU.black)) else { return }
        enc.setRenderPipelineState(backdropBlend)
        enc.setBlendColor(red: 0, green: 0, blue: 0, alpha: 0.35)
        for (dx, dy) in [(-spread, -spread), (spread, -spread), (-spread, spread), (spread, spread)] {
            let quad = GPU.quad(x0: -1 + dx, y0: -1 + dy, x1: 1 + dx, y1: 1 + dy, z: 0.5)
            Self.drawTextured(enc, corners: quad, texture: src)
        }
        enc.endEncoding()
    }

    private func encodeCompositePass(_ commands: MTLCommandBuffer, color: MTLTexture, depth: MTLTexture, frame: Int) {
        let pass = GPU.pass(
            color, clear: MTLClearColor(red: 0.05, green: 0.05, blue: 0.08, alpha: 1),
            depth: depth, depthStore: .dontCare, clearDepth: 1
        )
        guard let enc = commands.makeRenderCommandEncoder(descriptor: pass) else { return }
        let phase = Float(frame % 180) / 180
        enc.setDepthStencilState(depthWrite)
        enc.setRenderPipelineState(opaqueTextured)
        Self.drawTextured(enc, corners: GPU.quad(x0: -1, y0: -1, x1: 1, y1: 1, z: 0.9), texture: backdrop2)
        for i in 0 ..< 4 {
            let x = -0.92 + Float(i) * 0.46
            let quad = GPU.quad(x0: x, y0: -0.88, x1: x + 0.4, y1: -0.45, z: 0.7)
            Self.drawTextured(enc, corners: quad, texture: tileTextures[i])
        }
        enc.setDepthStencilState(depthReadOnly)
        for i in 4 ..< tileTextures.count {
            let col = Float((i - 4) % 4), row = Float((i - 4) / 4)
            let x0 = -0.92 + col * 0.46 + sin(phase * .pi * 2 + Float(i) * 0.4) * 0.04
            let y0 = -0.35 + row * 0.42, z = 0.55 - Float(i - 4) * 0.02
            enc.setRenderPipelineState(alphaTextured)
            let tileQuad = GPU.quad(x0: x0, y0: y0, x1: x0 + 0.41, y1: y0 + 0.36, z: z)
            Self.drawTextured(enc, corners: tileQuad, texture: tileTextures[i])
            if i % 3 == 0 {
                enc.setRenderPipelineState(alphaSolid)
                let bar = GPU.quad(x0: x0 + 0.03, y0: y0 + 0.03, x1: x0 + 0.38, y1: y0 + 0.12, z: z - 0.005)
                GPU.draw(enc, corners: bar, color: SIMD4(1, 1, 1, 0.22))
            }
        }
        enc.endEncoding()
    }

    static func drawTextured(_ enc: MTLRenderCommandEncoder, corners: [SIMD4<Float>], texture: MTLTexture) {
        var verts = corners, coords = uvs
        enc.setVertexBytes(&verts, length: MemoryLayout<SIMD4<Float>>.stride * 4, index: 0)
        enc.setVertexBytes(&coords, length: MemoryLayout<SIMD2<Float>>.stride * 4, index: 1)
        enc.setFragmentTexture(texture, index: 0)
        enc.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4)
    }

    static func makeSurfaces(gpu: GPU, count: Int) throws -> ([IOSurface], [MTLTexture]) {
        let size = GPUCompositorBreakdownTest.tileSize
        let desc = MTLTextureDescriptor.texture2D(.bgra8Unorm, size, size, usage: [.shaderRead], storage: .shared)
        var surfaces: [IOSurface] = [], textures: [MTLTexture] = []
        for index in 0 ..< count {
            let surface = try GPU.makeBGRA8Surface(width: size, height: size)
            Self.fillSurface(surface, size: size, index: index)
            guard let tex = gpu.device.makeTexture(
                descriptor: desc, iosurface: unsafeBitCast(surface, to: IOSurfaceRef.self), plane: 0
            ) else { throw TestFailure("makeTexture(iosurface:) failed at \(index)") }
            surfaces.append(surface)
            textures.append(tex)
        }
        return (surfaces, textures)
    }

    static func fillSurface(_ surface: IOSurface, size: Int, index: Int) {
        surface.lock(options: [], seed: nil)
        let alpha: UInt32 = index < 4 ? 0xFF : 0xD0
        for y in 0 ..< size {
            let row = surface.baseAddress + y * surface.bytesPerRow
            for x in 0 ..< size {
                let pixel = (alpha << 24) | (UInt32((x + index * 17) & 0xFF) << 16)
                    | (UInt32((y + index * 29) & 0xFF) << 8) | UInt32((x ^ y ^ (index * 41)) & 0xFF)
                row.storeBytes(of: pixel, toByteOffset: x * 4, as: UInt32.self)
            }
        }
        surface.unlock(options: [], seed: nil)
    }
}
