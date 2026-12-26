import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import IOSurface
import Metal

/// A texture over a buffer at offset 48 with rows of 48 bytes (16 mod 32, which the texture header cannot address) is the
/// raw path's: a draw samples it through a pool image that the copy engine fills from the buffer first
/// (drivers/TegraGM20BMetal/gpu.cpp createBufferTexture). Every texel drawn must be the buffer's. One at an
/// offset or with rows off 16, which Metal's validation stops, is nil, as is one over an IOSurface without planes whose rows
/// are off 16 (Metal asserts there) or over a plane the surface lacks. No command buffer may fail (failed_cbs=).
struct BufferTexture16Test: HWTest {
    let id = "gpu.gm20b.buffer_texture16"
    let name = "A texture over a buffer at 16 bytes is sampled through a pool image"
    let subsystem = Subsystem.metal

    func run(_ context: TestContext) async throws -> Outcome {
        try await FacadeRun.checked { gpu, metrics, wrong in
            let width = 12, height = 8, offset = 48, rowBytes = 48
            let buffer = try gpu.buffer(offset + rowBytes * height)
            let bytes = buffer.contents().bindMemory(to: UInt8.self, capacity: offset + rowBytes * height)
            for i in 0 ..< (rowBytes * height) { bytes[offset + i] = UInt8((i * 37 + 11) & 255) }
            let descriptor = MTLTextureDescriptor.texture2D(
                .rgba8Unorm, width, height, usage: [.shaderRead], storage: .shared
            )
            guard let texture = buffer.makeTexture(descriptor: descriptor, offset: offset, bytesPerRow: rowBytes) else {
                wrong.append("no texture at offset 48")
                return
            }
            if buffer.makeTexture(descriptor: descriptor, offset: offset + 8, bytesPerRow: rowBytes) != nil {
                wrong.append("offset_off16")
            }
            if buffer.makeTexture(descriptor: descriptor, offset: offset, bytesPerRow: rowBytes + 8) != nil {
                wrong.append("rows_off16")
            }

            let properties: [IOSurfacePropertyKey: Any] = [
                .width: 60, .height: 16, .bytesPerElement: 4, .bytesPerRow: 248, .pixelFormat: 0x4247_5241,
            ]
            guard let narrow = IOSurface(properties: properties) else { throw TestFailure("no IOSurface") }
            metrics.set("narrow_bytes_per_row", narrow.bytesPerRow)
            let surfaceDescriptor = MTLTextureDescriptor.texture2D(.bgra8Unorm, 60, 16, usage: [.shaderRead])
            let surface = unsafeBitCast(narrow, to: IOSurfaceRef.self)
            if narrow.bytesPerRow & 15 != 0
                && gpu.device.makeTexture(descriptor: surfaceDescriptor, iosurface: surface, plane: 0) != nil
            {
                wrong.append("surface_rows_off16")
            }
            if gpu.device.makeTexture(descriptor: surfaceDescriptor, iosurface: surface, plane: 1) != nil {
                wrong.append("surface_missing_plane")
            }

            try await SamplerTableTest.sampleAndVerify(
                gpu, texture: texture, width: width, height: height, wrongTag: "texels",
                metrics: &metrics, wrong: &wrong
            ) { x, y in
                let texel = offset + y * rowBytes + x * 4
                return [bytes[texel + 2], bytes[texel + 1], bytes[texel], bytes[texel + 3]]
            }
        }
    }
}
