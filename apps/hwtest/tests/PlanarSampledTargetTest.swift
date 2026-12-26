import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import IOSurface
import Metal

/// An RGB8_444_2P (542) texture made with usage ShaderRead alone over a 64x64 '_RB4' surface, rendered to as a target:
/// a pass that clears to (0.5, 0.25, 0.75, 1) and stores with no draw, then a pass that loads, draws a 16x16 quad of
/// (1, 0, 0, 1) at (8, 8) and stores, each its own command buffer; the same into a twin surface's 542 made with
/// ShaderRead|RenderTarget. An M4 Max renders any usage as a target (m2v-textures5 probes): both command buffers
/// complete and the two surfaces' planes are byte for byte the same, and the twin holds Apple's bytes (apple_bytes_off:
/// green in plane 0, blue and red pairs in plane 1; the clear 40 / bf 80, the quad 00 / 00 ff). status: command buffers that failed
/// (0: completed); luma_bytes_differ, chroma_bytes_differ: bytes the twins' planes differ by; path: the ShaderRead
/// texture's command buffers' paths. '_RB4' surfaces are made through IOSurface, as gpu.gm20b.planar_constexpr's: Core
/// Video makes no '_RB4' pixel buffer.
struct PlanarSampledTargetTest: HWTest {
    let id = "gpu.gm20b.planar_sampled_target"
    let name = "An RGB8_444_2P made ShaderRead alone renders as its ShaderRead|RenderTarget twin does, on raw"
    let subsystem = Subsystem.metal
    var timeout: TimeInterval { 60 }

    static let side = 64, quad = (8, 8, 24, 24)
    static let format = MTLPixelFormat(rawValue: 542)!
    static let clear = MTLClearColor(red: 0.5, green: 0.25, blue: 0.75, alpha: 1)
    static let apple = (
        clear: (green: UInt8(0x40), blue: UInt8(0xbf), red: UInt8(0x80)),
        quad: (green: UInt8(0), blue: UInt8(0), red: UInt8(0xff))
    )

    func run(_ context: TestContext) async throws -> Outcome {
        try await FacadeRun.judged { gpu, metrics, checks in
            do {
                let sampled = try await Self.drawn(gpu, usage: [.shaderRead])
                let target = try await Self.drawn(gpu, usage: [.shaderRead, .renderTarget])
                let failed = (sampled.paths + target.paths).filter { $0.hasPrefix("error:") }
                metrics.set("status", failed.count)
                metrics.set("luma_bytes_differ", zip(sampled.luma, target.luma).filter { $0 != $1 }.count)
                metrics.set("chroma_bytes_differ", zip(sampled.chroma, target.chroma).filter { $0 != $1 }.count)
                metrics.set("apple_bytes_off", Self.offApple(target))
                metrics.set("path", Set(sampled.paths).sorted().joined(separator: "/"))
                if let first = failed.first { metrics.set("failed", first) }
                checks.append(("both command buffers of each surface complete", failed.isEmpty))
                checks.append(
                    (
                        "the ShaderRead texture's planes are its twin's",
                        sampled.luma == target.luma && sampled.chroma == target.chroma
                    )
                )
                checks.append(("the twin holds Apple's bytes", metrics["apple_bytes_off"] == .integer(0)))
            } catch {
                checks.append(("\(GPU.describe(error))", false))
            }
        }
    }

    struct Drawn {
        let paths: [String]
        let luma: [UInt8]
        let chroma: [UInt8]
    }

    static func inside(_ x: Int, _ y: Int) -> Bool { x >= quad.0 && x < quad.2 && y >= quad.1 && y < quad.3 }

    static func offApple(_ drawn: Drawn) -> Int {
        var off = 0
        for y in 0 ..< side {
            for x in 0 ..< side {
                let want = inside(x, y) ? apple.quad : apple.clear
                let at = y * side + x
                off += drawn.luma[at] == want.green ? 0 : 1
                off += drawn.chroma[2 * at] == want.blue && drawn.chroma[2 * at + 1] == want.red ? 0 : 1
            }
        }
        return off
    }

    static func drawn(_ gpu: GPU, usage: MTLTextureUsage) async throws -> Drawn {
        let surface = try GPU.makeRB4Surface(width: side, height: side, scribble: true)
        let descriptor = MTLTextureDescriptor.texture2D(format, side, side, usage: usage, storage: .shared)
        guard
            let texture = gpu.device.makeTexture(
                descriptor: descriptor, iosurface: unsafeBitCast(surface, to: IOSurfaceRef.self), plane: 0
            )
        else { throw TestFailure("no 542 texture over the '_RB4' surface (usage \(usage.rawValue))") }
        let state = try gpu.render(fragment: "solid_fragment", format: format)
        var paths: [String] = []
        for load in [MTLLoadAction.clear, .load] {
            paths.append(
                try await gpu.run(tolerateError: true) { commands in
                    let encoder = commands.makeRenderCommandEncoder(descriptor: GPU.pass(
                        texture, load: load, clear: clear
                    ))!
                    if load == .load {
                        encoder.setRenderPipelineState(state)
                        GPU.draw(
                            encoder, corners: GPU.pixelQuad(quad.0, quad.1, quad.2, quad.3, width: side, height: side),
                            color: SIMD4(1, 0, 0, 1)
                        )
                    }
                    encoder.endEncoding()
                }.path
            )
        }
        let (luma, chroma) = GPU.readTwoPlanes(surface, width: side, height: side)
        return Drawn(paths: paths, luma: luma, chroma: chroma)
    }
}
