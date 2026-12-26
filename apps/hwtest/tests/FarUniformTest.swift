import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import Metal

/// Two fragment uniform buffers whose set-0 descriptors lie past byte 496, after twenty storage buffers a stage: NVK reads
/// each through a constant buffer its program names by offset, which the record keeps out of line (pack.h
/// PackProgram::farUbos). Each uniform scales or shifts one channel, so binding either at the other's offset shows. A build
/// without it does not draw the state on raw: path is not "gm20b".
struct FarUniformTest: HWTest {
    let id = "gpu.gm20b.far_uniform"
    let name = "Two uniform buffers past set-0 byte 496 each bind as their own constant buffer on the driver"
    let subsystem = Subsystem.metal
    var timeout: TimeInterval { 60 }

    static let n = 8
    static let buffers = 20
    static let tint: SIMD4<Float> = [2, 0.5, 3, 1]
    static let shift: SIMD4<Float> = [1, 2, 3, 4]

    static let source = WideSetTest.wideBufferSource(
        prefix: "far_uniform", buffers: buffers,
        extraFragmentParams: ", constant float4 &tint [[buffer(\(buffers))]], constant float4 &shift [[buffer(\(buffers + 1))]]",
        fragmentExpr: " * tint + shift"
    )

    static var want: [Float] {
        let sums: SIMD4<Float> = [Float((1 << buffers) - 1) / Float(1 << buffers), Float((1 << buffers) - 1), 0, 1]
        let out = sums * tint + shift
        return [out.x, out.y, out.z, out.w]
    }

    func run(_ context: TestContext) async throws -> Outcome {
        let gpu = try FacadeRun.device()
        let (vertex, fragment) = try WideSetTest.makePowerOfTwoBuffers(gpu, count: Self.buffers)
        let tint = try gpu.buffer([Self.tint])
        let shift = try gpu.buffer([Self.shift])
        let want = Self.want
        return try await WideSetTest.runFloat4Triangle(
            gpu, source: Self.source, vertex: "far_uniform_vertex", fragment: "far_uniform_fragment", n: Self.n,
            want: want, extraMetrics: { $0.set("want", want.map { String($0) }.joined(separator: "/")) }
        ) { render in
            for (i, b) in vertex.enumerated() { render.setVertexBuffer(b, offset: 0, index: i) }
            for (i, b) in fragment.enumerated() { render.setFragmentBuffer(b, offset: 0, index: i) }
            render.setFragmentBuffer(tint, offset: 0, index: Self.buffers)
            render.setFragmentBuffer(shift, offset: 0, index: Self.buffers + 1)
        }
    }
}
