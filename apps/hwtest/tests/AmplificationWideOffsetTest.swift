import Foundation
import HWTestCommon
import HWTestCore
import HWTestGPU
import Metal

/// View mappings whose offset is past 16 bits on 24B119's A13 (21H461's A10X answers amplification NO): an M4 Max draws
/// an amplification whose layer or viewport index is at or past the pass's layers or the encoder's viewports into
/// slice or viewport 0, 70000 as it does 4. A full-target quad at count 2 into two layers through two viewports (the
/// halves), amplification 0 offset by 70000 layers in one arm and 70000 viewports in the other, amplification 1 mapped
/// to layer 1 and viewport 1: layer 0 holds red in its left half alone, layer 1 green in its right half alone, every
/// command buffer raw (raw refused such a mapping, whose macro word holds 16 bits, and m2v has no amplification).
struct AmplificationWideOffsetTest: NativeObjectTest {
    let id = "gpu.gm20b.amplification_wide_offset"
    let name = "Vertex amplification view mapping offsets past 16 bits draw into slice and viewport 0 on the driver"

    static let size = 32

    func exercise(_ gpu: GPU, _ metrics: inout Metrics) async throws -> NativeWork {
        var work = NativeWork()
        let amplifies = gpu.device.supportsVertexAmplificationCount(2)
        metrics.set("amplification", amplifies ? "yes" : "no")
        guard amplifies else { return work }
        let library = try await gpu.device.makeLibrary(source: NativeAmplificationMappingsTest.source, options: nil)
        let pipeline = try NativeAmplificationMappingsTest.mappedPipeline(gpu, library: library)
        work.objects.append(pipeline)
        typealias Mapping = MTLVertexAmplificationViewMapping
        let mapped = Mapping(viewportArrayIndexOffset: 1, renderTargetArrayIndexOffset: 1)
        for (label, wide) in [
            ("layer", Mapping(viewportArrayIndexOffset: 0, renderTargetArrayIndexOffset: 70_000)),
            ("viewport", Mapping(viewportArrayIndexOffset: 70_000, renderTargetArrayIndexOffset: 0)),
        ] {
            let wrong = try await NativeAmplificationMappingsTest.drawMappedPair(
                gpu, pipeline: pipeline, mappings: [wide, mapped], work: &work
            )
            metrics.set("\(label)_wrong", wrong)
            if wrong != 0 { work.failures.append("\(label): \(wrong) texels off Metal's slice and viewport 0") }
        }
        return work
    }
}
