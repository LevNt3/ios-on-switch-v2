import CoreVideo
import Darwin
import Foundation
import HWTestCommon
import HWTestCore
import HWTestGPU
import HWTestKit
import IOSurface
import Metal

/// A fresh IOSurface the GPU renders first is block-linear (drivers/TegraGM20B/TegraGM20BTiled.cpp: its first GPU import
/// that asks, writing, while no other import holds it). The facade's import asks when the texture is made; after the
/// render, an import of the test's own connection asks too and gets that decision back. Its ask comes last because a
/// first ask that does not write decides pitch for good. One surface per shape: a square, and Core Animation's 720x1280
/// framebuffer with 3072-byte rows.
struct SurfaceTiledDefaultTest: HWTest {
    let id = "gpu.surface.tiled_default"
    let name = "A fresh IOSurface the GPU renders first is block-linear"
    let subsystem = Subsystem.metal

    static let shapes = [(256, 256, 1024), (720, 1280, 3072)]
    static let clearSeen: [UInt8] = [153, 102, 51, 255]

    func run(_ context: TestContext) async throws -> Outcome {
        let gpu = try FacadeRun.device()
        guard let connection = GPUConnection() else { return .skip("no TegraGM20B connection") }
        var metrics = Metrics()
        var checks: [(String, Bool)] = []
        for (width, height, rowBytes) in Self.shapes {
            let label = "\(width)x\(height)"
            let (surface, texture) = try Self.target(gpu, width, height, rowBytes)
            try await gpu.run { commands in
                GPU.clear(commands, texture, clear: MTLClearColor(red: 0.2, green: 0.4, blue: 0.6, alpha: 1))
            }
            let (kr, layout) = connection.surfaceLayout(surface)
            let answer = kr == KERN_SUCCESS ? String(layout) : GPUConnection.hex(kr)
            metrics.set("layout_\(label)", answer)
            checks.append(("\(label) block-linear (kernel said \(answer))", answer == "1"))
            surface.lock(options: .readOnly, seed: nil)
            let seen = Array(
                UnsafeRawBufferPointer(start: surface.baseAddress + (height / 2) * rowBytes + width * 2, count: 4)
            )
            surface.unlock(options: .readOnly, seed: nil)
            checks.append(("\(label) the clear reads back as rows", seen == Self.clearSeen))
            withExtendedLifetime(texture) {}
        }
        return .judged(checks, metrics, proof: gpu.proof).onRawPath(gpu)
    }

    static func target(_ gpu: GPU, _ width: Int, _ height: Int, _ rowBytes: Int) throws -> (IOSurface, MTLTexture) {
        let surface = try GPU.makeBGRA8Surface(width: width, height: height, rowBytes: rowBytes)
        let descriptor = MTLTextureDescriptor.texture2D(
            .bgra8Unorm,
            width,
            height,
            usage: [.renderTarget, .shaderRead],
            storage: .shared
        )
        guard
            let texture = gpu.device.makeTexture(
                descriptor: descriptor, iosurface: unsafeBitCast(surface, to: IOSurfaceRef.self), plane: 0
            )
        else { throw TestFailure("makeTexture(iosurface:) \(width)x\(height) returned nil") }
        return (surface, texture)
    }
}
