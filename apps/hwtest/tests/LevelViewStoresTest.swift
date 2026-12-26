import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import Metal

/// A kernel's stores into each level of a mipmapped texture, through the storage view of that level alone (the driver
/// binds a texture header that names the level): level L is filled with a colour of its own and every texel of every
/// level is read back. Per chain `<key>_wrong=` the texels of each level that are not its colour ("0,0,0,0,0,0,0" when
/// right), `<key>_into_level0=` whether level 0's first texel holds a later level's colour (the GPU's store ignored
/// the header's level and landed in level 0), `<key>_path=`; `compressed=` the private chains the driver made on
/// compressed memory. Chains: BGRA8, BGRA8 sRGB and RGBA16Float, each in shared memory, in private memory, and as Core
/// Animation makes a blur pyramid (private, rendered, sampled, written through imageblock slices: usage 0x10005).
/// FAIL: a texel that is not its level's colour, or a failed command buffer.
struct LevelViewStoresTest: HWTest {
    let id = "gpu.gm20b.level_view_stores"
    let name = "A kernel's store through a level's own view lands in that level"
    let subsystem = Subsystem.metal
    var timeout: TimeInterval { 60 }

    static let side = 64
    static let levels = 7

    struct Chain {
        let key: String
        let format: MTLPixelFormat
        let storage: MTLStorageMode
        let usage: MTLTextureUsage
    }

    /// The usage Core Animation gives a surface its kernels write through imageblock slices
    static let pyramidUsage = MTLTextureUsage(rawValue: 0x10005)

    static var chains: [Chain] {
        let formats: [(String, MTLPixelFormat)] = [
            ("bgra8", .bgra8Unorm), ("bgra8_srgb", .bgra8Unorm_srgb), ("rgba16f", .rgba16Float),
        ]
        let written: MTLTextureUsage = [.renderTarget, .shaderRead, .shaderWrite]
        return formats.flatMap { name, format in
            [
                Chain(key: "\(name)_shared", format: format, storage: .shared, usage: written),
                Chain(key: "\(name)_private", format: format, storage: .private, usage: written),
                Chain(key: "\(name)_pyramid", format: format, storage: .private, usage: pyramidUsage),
            ]
        }
    }

    /// shaders/HWTest.metal LevelStore
    struct LevelStore {
        var colour: SIMD4<Float>
        var level: UInt32
        var pad: SIMD3<UInt32> = .zero
    }

    /// Level L's colour: the bits of L + 1 as red, green and blue, so every channel is 0 or 1 in every format
    static func colour(_ level: Int) -> SIMD4<Float> {
        let bits = level + 1
        return SIMD4(Float(bits & 1), Float(bits >> 1 & 1), Float(bits >> 2 & 1), 1)
    }

    /// The bytes of one texel of `colour` as the blit engine copies them out
    static func texel(_ colour: SIMD4<Float>, _ format: MTLPixelFormat) -> [UInt8] {
        if format == .rgba16Float {
            return [colour.x, colour.y, colour.z, colour.w].flatMap { $0 == 0 ? [UInt8(0), 0] : [0, 0x3c] }
        }
        return [colour.z, colour.y, colour.x, colour.w].map { $0 == 0 ? 0 : 255 }
    }

    func run(_ context: TestContext) async throws -> Outcome {
        let gpu = try FacadeRun.device()
        let before = GM20BFacade.counters(of: gpu.device)
        let state = try gpu.compute("store_level")
        var metrics = Metrics()
        var checks: [(String, Bool)] = []
        for chain in Self.chains {
            do {
                let texture = try gpu.texture(
                    chain.format, Self.side, Self.side, usage: chain.usage, storage: chain.storage,
                    mipmaps: Self.levels
                )
                let stores = try gpu.buffer((0 ..< Self.levels).map { LevelStore(
                    colour: Self.colour($0),
                    level: UInt32($0)
                ) })
                let path = try await gpu.run(tolerateError: true) { commands in
                    let encoder = commands.makeComputeCommandEncoder()!
                    encoder.setComputePipelineState(state)
                    encoder.setTexture(texture, index: 0)
                    for level in 0 ..< Self.levels {
                        let groups = (max(1, Self.side >> level) + 7) / 8
                        encoder.setBuffer(stores, offset: level * MemoryLayout<LevelStore>.stride, index: 0)
                        encoder.dispatchThreadgroups(
                            MTLSize(width: groups, height: groups, depth: 1),
                            threadsPerThreadgroup: MTLSize(width: 8, height: 8, depth: 1)
                        )
                    }
                    encoder.endEncoding()
                }.path
                let size = chain.format == .rgba16Float ? 8 : 4
                var wrong: [Int] = []
                var first: [UInt8] = []
                for level in 0 ..< Self.levels {
                    let bytes = try await gpu.read(texture, bytesPerPixel: size, level: level)
                    let want = Self.texel(Self.colour(level), chain.format)
                    if level == 0 { first = Array(bytes.prefix(size)) }
                    wrong
                        .append(stride(from: 0, to: bytes.count, by: size)
                            .filter { Array(bytes[$0 ..< $0 + size]) != want }.count)
                }
                let landedInBase = (1 ..< Self.levels)
                    .contains { first == Self.texel(Self.colour($0), chain.format) }
                metrics.set("\(chain.key)_wrong", wrong.map(String.init).joined(separator: ","))
                metrics.set("\(chain.key)_into_level0", landedInBase)
                metrics.set("\(chain.key)_path", String(path.prefix(60)))
                checks.append(("\(chain.key): completed on raw", path == "gm20b"))
                checks.append(("\(chain.key): every level holds its own colour", wrong.allSatisfy { $0 == 0 }))
            } catch {
                checks.append(("\(chain.key): \(GPU.describe(error))", false))
            }
        }
        let counted = GM20BFacade.counters(of: gpu.device)
        metrics.set("compressed", (counted["private_compressed"] ?? 0) - (before["private_compressed"] ?? 0))
        return FacadeRun.finish(
            gpu, before: before, metrics: metrics, checks: checks,
            checkRaw: false, pathsKey: nil, fitLogLimit: 720, fitLogKeeping: ["failed_cbs"]
        )
    }
}
