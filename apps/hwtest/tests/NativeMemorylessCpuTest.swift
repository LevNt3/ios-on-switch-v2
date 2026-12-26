import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import Metal

/// A CPU copy of a memoryless texture (drivers/TegraGM20BMetal/TegraGM20BMetalTexture.mm cpuReachesNothing): getBytes
/// leaves the caller's bytes and replaceRegion moves nothing, as Apple's driver does with API validation off.
struct NativeMemorylessCpuTest: HWTest {
    let id = "metal.native.memoryless_cpu"
    let name = "CPU copies of a memoryless texture move nothing"
    let subsystem = Subsystem.metal

    func run(_ context: TestContext) async throws -> Outcome {
        let gpu = try FacadeRun.device()
        let descriptor = MTLTextureDescriptor.texture2D(
            .rgba8Unorm,
            16,
            16,
            usage: .renderTarget,
            storage: .memoryless
        )
        guard let texture = gpu.device.makeTexture(descriptor: descriptor) else { throw TestFailure("no texture") }
        let region = MTLRegionMake2D(0, 0, 16, 16)
        let written = [UInt8](repeating: 0x5a, count: 16 * 16 * 4)
        texture.replace(region: region, mipmapLevel: 0, withBytes: written, bytesPerRow: 64)
        var read = [UInt8](repeating: 0xab, count: written.count)
        texture.getBytes(&read, bytesPerRow: 64, from: region, mipmapLevel: 0)
        let moved = read.filter { $0 != 0xab }.count
        var metrics = Metrics()
        metrics.set("bytes_moved", moved)
        var wrong: [String] = []
        if moved != 0 { wrong.append("moved") }
        return wrong.isEmpty ? .pass(metrics) : .fail(wrong.joined(separator: ","), metrics)
    }
}
