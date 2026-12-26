import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import Metal

/// A slice-choosing state whose fragment function returns [[stencil]], in a layered pass of two layers over a Stencil8
/// array: the driver runs the shader-side stencil against a shadow of every layer (a 2D array, each fragment at its
/// layer). Draw 1, red, writes stencil 5 into layer 0 and 9 into layer 1 (replace); draw 2, cyan, its output 9, passes
/// where the stencil equals it: layer 1 alone. An M4 Max stores 255/0/0/255 in layer 0 and 0/255/255/255 in layer 1 at
/// every pixel. The base build fails the command buffer (gm20b:draw.layer_dropped: the translation had no layered form of
/// the shader-side stencil).
struct LayeredShaderStencilTest: HWTest {
    let id = "gpu.gm20b.layered_shader_stencil"
    let name = "A layered pass's shader-side stencil reads a shadow of every layer on the driver"
    let subsystem = Subsystem.metal
    var timeout: TimeInterval { 60 }

    static let source = """
    #include <metal_stdlib>
    using namespace metal;
    struct LayeredOut { float4 p [[position]]; uint layer [[render_target_array_index]]; };
    vertex LayeredOut layered_stencil_vertex(uint v [[vertex_id]], uint i [[instance_id]]) {
        const float2 p[3] = {float2(-1, -1), float2(3, -1), float2(-1, 3)};
        LayeredOut o;
        o.p = float4(p[v], 0.5, 1);
        o.layer = i;
        return o;
    }
    struct StencilOut { float4 colour [[color(0)]]; uint stencil [[stencil]]; };
    fragment StencilOut layered_stencil_fragment(LayeredOut in [[stage_in]], constant float4 &c [[buffer(0)]]) {
        return {c, c.b > 0 ? 9u : (in.layer == 0 ? 5u : 9u)};
    }
    """

    static let expected: [[UInt8]] = [[255, 0, 0, 255], [0, 255, 255, 255]]

    func run(_ context: TestContext) async throws -> Outcome {
        try await LayeredShaderRun.run(
            source: Self.source, vertex: "layered_stencil_vertex", fragment: "layered_stencil_fragment",
            stencilFormat: .stencil8, expected: Self.expected
        ) { gpu, encoder, _ in
            let write = try gpu.stencilState(compare: .always, pass: .replace)
            let equal = try gpu.stencilState(compare: .equal, pass: .keep)
            for (stencilTest, colour) in [(write, SIMD4<Float>(1, 0, 0, 1)), (equal, SIMD4<Float>(0, 1, 1, 1))] {
                var colour = colour
                encoder.setDepthStencilState(stencilTest)
                encoder.setFragmentBytes(&colour, length: 16, index: 0)
                encoder.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 3, instanceCount: 2)
            }
        }
    }
}
