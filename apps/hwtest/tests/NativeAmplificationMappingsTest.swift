import Foundation
import HWTestCommon
import HWTestCore
import HWTestGPU
import Metal

/// setVertexAmplificationCount:viewMappings: of render target and viewport offsets, which both builds answer
/// (NativeAnswers): a full-target quad drawn at count 2 into a layered pass of two layers through two viewports, the left
/// and right halves, amplification 0 mapped to layer 0 and viewport 0, amplification 1 to layer 1 and viewport 1,
/// coloured by its id. Layer 0 holds red in its left half alone and layer 1 green in its right half alone. Then the most
/// the device answers (8, the amplify macro's mapping words): amplification k to layer k of eight, each layer wholly its
/// id's colour. Exact texel by texel, every command buffer raw.
struct NativeAmplificationMappingsTest: NativeObjectTest {
    let id = "metal.native.amplification_mappings"
    let name = "Vertex amplification's view mappings choose each amplification's layer and viewport on the driver"

    static let size = 32

    static let source = """
    #include <metal_stdlib>
    using namespace metal;
    struct Out { float4 position [[position]]; float4 color; };
    vertex Out mapped_quad(uint v [[vertex_id]], ushort a [[amplification_id]]) {
        Out o;
        o.position = float4(float(v & 1) * 2 - 1, float(v >> 1) * 2 - 1, 0, 1);
        o.color = a ? float4(0, 1, 0, 1) : float4(1, 0, 0, 1);
        return o;
    }
    vertex Out ided_quad(uint v [[vertex_id]], ushort a [[amplification_id]]) {
        Out o;
        o.position = float4(float(v & 1) * 2 - 1, float(v >> 1) * 2 - 1, 0, 1);
        o.color = float4(float(a & 1), float((a >> 1) & 1), float(a >> 2), 1);
        return o;
    }
    fragment float4 mapped_color(Out in [[stage_in]]) { return in.color; }
    """

    static func mappedPipeline(
        _ gpu: GPU, library: MTLLibrary, vertex: String = "mapped_quad", count: Int = 2
    ) throws -> MTLRenderPipelineState {
        try gpu.render(library: library, vertex: vertex, fragment: "mapped_color", format: .rgba8Unorm) {
            $0.inputPrimitiveTopology = .triangle
            $0.maxVertexAmplificationCount = count
        }
    }

    static func drawMappedPair(
        _ gpu: GPU, pipeline: MTLRenderPipelineState,
        mappings: [MTLVertexAmplificationViewMapping],
        work: inout NativeWork, recordTarget: Bool = false
    ) async throws -> Int {
        let t = try Layering.array(gpu, size, layers: 2)
        if recordTarget { work.objects.append(t) }
        let half = Double(size / 2)
        let timing = try await gpu.run { commands in
            let encoder = commands.makeRenderCommandEncoder(descriptor: GPU.pass(t, clear: GPU.black, arrayLength: 2))!
            encoder.setRenderPipelineState(pipeline)
            encoder.setViewports([
                MTLViewport(originX: 0, originY: 0, width: half, height: Double(size), znear: 0, zfar: 1),
                MTLViewport(originX: half, originY: 0, width: half, height: Double(size), znear: 0, zfar: 1),
            ])
            var mappings = mappings
            encoder.setVertexAmplificationCount(2, viewMappings: &mappings)
            encoder.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4)
            encoder.endEncoding()
        }
        work.paths.append(timing.path)
        return try await Layering.wrong(gpu, t, paths: &work.paths) { layer, x, _ in
            let left = x < size / 2
            if layer == 0 && left { return [255, 0, 0, 255] }
            if layer == 1 && !left { return [0, 255, 0, 255] }
            return [0, 0, 0, 255]
        }
    }

    func exercise(_ gpu: GPU, _ metrics: inout Metrics) async throws -> NativeWork {
        let device = gpu.device
        var work = NativeWork()
        let amplifies = device.supportsVertexAmplificationCount(2)
        metrics.set("amplification", amplifies ? "yes" : "no")
        let largest = NativeAnswers.largestAmplification(device)
        metrics.set("amplifications", largest)
        if largest != NativeAnswers.amplifications {
            work.failures.append("supportsVertexAmplificationCount: answers YES up to \(largest)")
        }
        if let wrong = NativeAnswers.check(
            device, "maxVertexAmplificationCount", NativeAnswers.amplificationCount, field: "max_amplification_count",
            &metrics
        )
        {
            work.failures.append(wrong)
        }
        guard amplifies else {
            work.failures.append("supportsVertexAmplificationCount: answers NO for 2")
            return work
        }
        let library = try await device.makeLibrary(source: Self.source, options: nil)
        let pipeline = try Self.mappedPipeline(gpu, library: library)
        work.objects.append(pipeline)
        let wrong = try await Self.drawMappedPair(
            gpu, pipeline: pipeline,
            mappings: [
                MTLVertexAmplificationViewMapping(viewportArrayIndexOffset: 0, renderTargetArrayIndexOffset: 0),
                MTLVertexAmplificationViewMapping(viewportArrayIndexOffset: 1, renderTargetArrayIndexOffset: 1),
            ],
            work: &work, recordTarget: true
        )
        metrics.set("wrong_texels", wrong)
        if wrong != 0 { work.failures.append("\(wrong) texels outside their amplification's layer and viewport") }
        if largest == NativeAnswers.amplifications {
            try await drawEach(gpu, library, count: largest, &work, &metrics)
        }
        return work
    }

    /// Amplification k of `count` into layer k of as many, each layer filled with its id's colour
    func drawEach(
        _ gpu: GPU, _ library: MTLLibrary, count: Int, _ work: inout NativeWork, _ metrics: inout Metrics
    ) async throws {
        let pipeline = try Self.mappedPipeline(gpu, library: library, vertex: "ided_quad", count: count)
        let t = try Layering.array(gpu, Self.size, layers: count)
        work.objects += [pipeline, t]
        let timing = try await gpu.run { commands in
            let encoder = commands.makeRenderCommandEncoder(
                descriptor: GPU.pass(t, clear: MTLClearColor(red: 0, green: 0, blue: 0, alpha: 0), arrayLength: count)
            )!
            encoder.setRenderPipelineState(pipeline)
            var mappings = (0 ..< count).map {
                MTLVertexAmplificationViewMapping(viewportArrayIndexOffset: 0, renderTargetArrayIndexOffset: UInt32($0))
            }
            encoder.setVertexAmplificationCount(count, viewMappings: &mappings)
            encoder.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4)
            encoder.endEncoding()
        }
        work.paths.append(timing.path)
        let wrong = try await Layering.wrong(gpu, t, paths: &work.paths) { layer, _, _ in
            [UInt8(layer & 1) * 255, UInt8(layer >> 1 & 1) * 255, UInt8(layer >> 2) * 255, 255]
        }
        metrics.set("count\(count)_wrong_texels", wrong)
        if wrong != 0 { work.failures.append("count \(count): \(wrong) texels outside their amplification's layer") }
    }
}
