import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import Metal

/// Patch commands of a state whose set 0 is past one 256-byte block: the post-tessellation vertex function reads 20
/// buffers of its own besides its control points, so set 0 holds over 16 descriptors and the control stage's buffers
/// sit in its second block. The patch macro selects the set at the state's own size. One quad patch at level 4 over the
/// left half of the target, every buffer holding 0 so the position is the patch's own: the left half green, the right
/// half black. Reported, not judged: the same state and patch drawn by the encoder itself rather than through the
/// indirect command buffer (direct_wrong_pixels): 0 there puts the miss in the patch command, the whole left half
/// in every patch draw of this state.
struct PatchCommandsWideSetTest: HWTest {
    let id = "gpu.gm20b.patch_commands_wide_set"
    let name = "Patch commands of a state whose set 0 is past 256 bytes draw on the driver"
    let subsystem = Subsystem.metal
    var timeout: TimeInterval { 60 }

    static let size = 32
    static let buffers = 2 ..< 22

    static var source: String {
        let parameters = buffers.map { "device const float *b\($0) [[buffer(\($0))]]" }.joined(separator: ", ")
        let sum = buffers.map { "b\($0)[0]" }.joined(separator: " + ")
        return """
        #include <metal_stdlib>
        using namespace metal;
        struct WideControlPoint { float4 position [[attribute(0)]]; };
        struct WideQuadPatch { patch_control_point<WideControlPoint> points; };
        [[patch(quad, 4)]] vertex float4 wide_set_post(WideQuadPatch patch [[stage_in]],
                                                      float2 uv [[position_in_patch]], \(parameters)) {
            const float4 low = mix(patch.points[0].position, patch.points[1].position, uv.x);
            const float4 high = mix(patch.points[3].position, patch.points[2].position, uv.x);
            return mix(low, high, uv.y) + float4(\(sum), 0, 0, 0);
        }
        fragment float4 wide_set_green() { return float4(0, 1, 0, 1); }
        """
    }

    func run(_ context: TestContext) async throws -> Outcome {
        let gpu = try FacadeRun.device()
        let device = gpu.device
        let indirect =
            (device as AnyObject as! NSObject).value(forKey: "supportsIndirectTessellation") as? Bool ?? false
        guard indirect else { return .skip("the device answers supportsIndirectTessellation NO") }
        let library = try await device.makeLibrary(source: Self.source, options: nil)
        let descriptor = gpu.quadPatchPipelineDescriptor(
            library: library, vertex: "wide_set_post", fragment: "wide_set_green",
            step: .perPatch, indirect: true
        )
        let pipeline = try await device.makeRenderPipelineState(descriptor: descriptor)
        let points = try gpu.buffer([
            SIMD4<Float>(-1, -1, 0, 1), SIMD4<Float>(0, -1, 0, 1), SIMD4<Float>(0, 1, 0, 1), SIMD4<Float>(
                -1,
                1,
                0,
                1
            ),
        ])
        let factors = try gpu.buffer([Float16](repeating: 4, count: 6))
        let zeros = try gpu.buffer([Float](repeating: 0, count: 4))
        let icb = MTLIndirectCommandBufferDescriptor()
        icb.commandTypes = [.drawPatches]
        icb.inheritPipelineState = true
        icb.inheritBuffers = true
        guard let commands = device.makeIndirectCommandBuffer(descriptor: icb, maxCommandCount: 1, options: [])
        else { throw TestFailure("makeIndirectCommandBuffer returned nil for patch commands") }
        commands.indirectRenderCommandAt(0).drawPatches(
            4, patchStart: 0, patchCount: 1, patchIndexBuffer: nil, patchIndexBufferOffset: 0, instanceCount: 1,
            baseInstance: 0, tessellationFactorBuffer: factors, tessellationFactorBufferOffset: 0,
            tessellationFactorBufferInstanceStride: 0
        )
        let target = try gpu.texture(.rgba8Unorm, Self.size, Self.size)
        func drawn(_ draw: @escaping (MTLRenderCommandEncoder) -> Void) async throws -> (String, Int) {
            let timing = try await gpu.run(tolerateError: true) { buffer in
                let encoder = buffer.makeRenderCommandEncoder(descriptor: GPU.pass(target, clear: GPU.black))!
                encoder.setRenderPipelineState(pipeline)
                encoder.setVertexBuffer(points, offset: 0, index: 0)
                for index in Self.buffers { encoder.setVertexBuffer(zeros, offset: 0, index: index) }
                encoder.setTessellationFactorBuffer(factors, offset: 0, instanceStride: 0)
                encoder.useResource(factors, usage: .read, stages: .vertex)
                draw(encoder)
                encoder.endEncoding()
            }
            guard !timing.path.hasPrefix("error:") else { return (timing.path, -1) }
            let pixels = try await gpu.read(target, bytesPerPixel: 4)
            let wrong =
                (0 ..< Self.size * Self.size).filter { i in
                    let want: [UInt8] = i % Self.size < Self.size / 2 ? [0, 255, 0, 255] : [0, 0, 0, 255]
                    return Array(pixels.pixel(i % Self.size, i / Self.size, width: Self.size)) != want
                }.count
            return (timing.path, wrong)
        }
        let (path, wrong) = try await drawn { $0.executeCommandsInBuffer(commands, range: 0 ..< 1) }
        var metrics = Metrics()
        metrics.set("path", String(path.prefix(160)))
        metrics.set("wrong_pixels", wrong)
        let (directPath, directWrong) = (try? await drawn {
            $0.drawPatches(
                numberOfPatchControlPoints: 4, patchStart: 0, patchCount: 1, patchIndexBuffer: nil,
                patchIndexBufferOffset: 0, instanceCount: 1, baseInstance: 0
            )
        }) ?? ("error", -1)
        metrics.set("direct_path", String(directPath.prefix(80)))
        metrics.set("direct_wrong_pixels", directWrong)
        return path == "gm20b" && wrong == 0
            ? .pass(metrics, proof: gpu.proof) : .fail("path \(path.prefix(80)), \(wrong) pixels wrong", metrics)
    }
}
