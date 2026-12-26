import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import Metal

enum LayeredShaderRun {
    static let size = 8

    static func run(
        source: String,
        vertex: String,
        fragment: String,
        depthFormat: MTLPixelFormat = .invalid,
        stencilFormat: MTLPixelFormat = .invalid,
        expected: [[UInt8]],
        draw: (GPU, MTLRenderCommandEncoder, MTLRenderPipelineState) throws -> Void
    ) async throws -> Outcome {
        let gpu = try FacadeRun.device()
        let library = try await gpu.device.makeLibrary(source: source, options: nil)
        let state = try gpu.render(
            library: library, vertex: vertex, fragment: fragment, format: .rgba8Unorm,
            depth: depthFormat, stencil: stencilFormat
        ) { $0.inputPrimitiveTopology = .triangle }
        let color = try gpu.texture(.rgba8Unorm, size, size, arrayLength: 2)
        let depth = depthFormat != .invalid
            ? try gpu.texture(depthFormat, size, size, usage: [.renderTarget], arrayLength: 2) : nil
        let stencil = stencilFormat != .invalid
            ? try gpu.texture(stencilFormat, size, size, usage: [.renderTarget], arrayLength: 2) : nil
        let timing = try await gpu.run(tolerateError: true) { commands in
            let encoder = commands.makeRenderCommandEncoder(descriptor: GPU.pass(
                color,
                clear: GPU.black,
                depth: depth,
                depthStore: .dontCare,
                clearDepth: depth != nil ? 1 : nil,
                stencil: stencil,
                stencilStore: .dontCare,
                clearStencil: stencil != nil ? 0 : nil,
                arrayLength: 2
            ))!
            encoder.setRenderPipelineState(state)
            try draw(gpu, encoder, state)
            encoder.endEncoding()
        }
        var metrics = Metrics()
        metrics.set("path", String(timing.path.prefix(160)))
        var wrong = 0
        if timing.path.hasPrefix("error:") {
            wrong = -1
        } else {
            for layer in 0 ..< 2 {
                let bytes = try await gpu.read(color, bytesPerPixel: 4, slice: layer)
                metrics.set(
                    "layer\(layer)", bytes.pixel(3, 3, width: size).map { String($0) }.joined(separator: "/")
                )
                wrong += (0 ..< size * size).filter {
                    Array(bytes.pixel($0 % size, $0 / size, width: size)) != expected[layer]
                }.count
            }
        }
        metrics.set("wrong_pixels", wrong)
        return timing.path == "gm20b" && wrong == 0
            ? .pass(metrics, proof: gpu.proof)
            : .fail("path \(timing.path.prefix(80)), \(wrong) pixels wrong", metrics)
    }
}

/// A slice-choosing state whose fetching fragment function may discard, depth-tested with writes, in a layered pass of two
/// layers: the driver runs the depth test in its program against a stand-in of the pass's layers (a 2D array, each
/// fragment at its layer). Three draws: z 0.5 into both layers, z 0.75 into both (fails the test), z 0.25 into layer 1.
/// Each writes its colour plus half the colour it fetches. An M4 Max stores 128/0/0/255 in layer 0 and 64/0/128/255 in
/// layer 1 at every pixel. The base build fails the command buffer (gm20b:draw.layer_dropped: the translation had no layered
/// form of the in-shader depth test).
struct LayeredShaderTestsTest: HWTest {
    let id = "gpu.gm20b.layered_shader_tests"
    let name = "A layered pass's in-shader depth test reads a stand-in of every layer on the driver"
    let subsystem = Subsystem.metal
    var timeout: TimeInterval { 60 }

    static let source = """
    #include <metal_stdlib>
    using namespace metal;
    struct LayeredOut { float4 p [[position]]; uint layer [[render_target_array_index]]; };
    vertex LayeredOut layered_tests_vertex(uint v [[vertex_id]], uint i [[instance_id]],
                                           constant float &z [[buffer(0)]]) {
        const float2 p[3] = {float2(-1, -1), float2(3, -1), float2(-1, 3)};
        LayeredOut o;
        o.p = float4(p[v], z, 1);
        o.layer = i;
        return o;
    }
    fragment float4 layered_tests_fragment(LayeredOut in [[stage_in]], float4 previous [[color(0)]],
                                           constant float4 &c [[buffer(0)]]) {
        if (previous.r < 0) discard_fragment();
        return float4(c.rgb + previous.rgb * 0.5, 1);
    }
    """

    static let expected: [[UInt8]] = [[128, 0, 0, 255], [64, 0, 128, 255]]

    func run(_ context: TestContext) async throws -> Outcome {
        try await LayeredShaderRun.run(
            source: Self.source, vertex: "layered_tests_vertex", fragment: "layered_tests_fragment",
            depthFormat: .depth32Float, expected: Self.expected
        ) { gpu, encoder, _ in
            encoder.setDepthStencilState(try gpu.depthStencil(.less, write: true))
            let draws: [(Float, SIMD4<Float>, Int, Int)] = [
                (0.5, SIMD4(0.5, 0, 0, 0), 2, 0), (0.75, SIMD4(0, 0.5, 0, 0), 2, 0),
                (0.25, SIMD4(0, 0, 0.5, 0), 1, 1),
            ]
            for (z, c, instances, base) in draws {
                var z = z
                var c = c
                encoder.setVertexBytes(&z, length: 4, index: 0)
                encoder.setFragmentBytes(&c, length: 16, index: 0)
                encoder.drawPrimitives(
                    type: .triangle, vertexStart: 0, vertexCount: 3, instanceCount: instances, baseInstance: base
                )
            }
        }
    }
}
