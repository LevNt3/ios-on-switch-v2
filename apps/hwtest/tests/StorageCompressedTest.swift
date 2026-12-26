import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import HWTestShared
import Metal

/// Rule storage.compressed (drivers/TegraGM20BMetal/storage_form.h storageReadsCompressed): whether the
/// surface unit's loads and stores (SULD/SUST) read and write a compressed C32_2CRA target as its texels. A 224x224
/// private BGRA8 target (a shape of its own: a shape a storage form once moved to plain memory is made plain from then
/// on), compressed (private_comp.h), cleared to a ZBC value, then four fetching source-over draws
/// (FixedBlendRule.metal rule_fetch_fragment, which reads [[color(0)]]) three ways: the same draws on plain memory
/// (switchMetalProbePlainPrivate:), the storage form viewing the compressed target (switchMetalProbeStorageCompressed:), and
/// the route without that switch (the barrier form, or a move to plain memory where the state has none), last as it
/// makes the shape plain. `<arm>_made` is the target's comptags when made, `<arm>_compressed` after the draws. PASS: the
/// storage form ran on compressed memory (no compressed fallback counted, the target compressed before and after) and its
/// bytes are the plain run's; the barrier arm's are too. FAIL with `storage_bytes_differ`: the unit reads raw bytes, so
/// the rule stays false and compressed targets keep the barrier form.
struct StorageCompressedTest: HWTest {
    let id = "gpu.gm20b.storage_compressed"
    let name = "Surface loads and stores through a compressed target: the storage form against plain memory"
    let subsystem = Subsystem.metal
    var timeout: TimeInterval { 90 }

    static let storageSelector = NSSelectorFromString("switchMetalProbeStorageCompressed:")
    static let plainSelector = NSSelectorFromString("switchMetalProbePlainPrivate:")
    static let factsSelector = NSSelectorFromString("switchMetalProbeFacts:")
    static let side = 224

    func run(_ context: TestContext) async throws -> Outcome {
        let gpu = try FacadeRun.device()
        guard let facade = gpu.device as? NSObject, facade.responds(to: Self.storageSelector) else {
            return .skip(GM20BFacade.missing("switchMetalProbeStorageCompressed:", on: gpu.device))
        }
        let state = try gpu.render(fragment: "rule_fetch_fragment", format: .bgra8Unorm)
        var metrics = Metrics()
        var runs: [String: [UInt8]] = [:]
        for arm in ["plain", "storage", "barrier"] {
            _ = facade.perform(Self.plainSelector, with: NSNumber(value: arm == "plain"))
            _ = facade.perform(Self.storageSelector, with: NSNumber(value: arm == "storage"))
            defer {
                _ = facade.perform(Self.plainSelector, with: NSNumber(value: false))
                _ = facade.perform(Self.storageSelector, with: NSNumber(value: false))
            }
            let target = try await self.target(gpu, facade, plain: arm == "plain")
            metrics.set("\(arm)_made", Self.comptags(facade, target))
            let before = GM20BFacade.counters(of: gpu.device)["fetch_fallback.compressed"] ?? 0
            let path = try await Self.drawFetchLayers(gpu, target: target, state: state)
            let fallbacks = (GM20BFacade.counters(of: gpu.device)["fetch_fallback.compressed"] ?? 0) - before
            runs[arm] = try await gpu.read(target, bytesPerPixel: 4)
            metrics.set("\(arm)_path", path)
            metrics.set("\(arm)_compressed", Self.comptags(facade, target))
            metrics.set("\(arm)_compressed_fallbacks", fallbacks)
        }
        var wrong: [String] = []
        for arm in ["plain", "storage", "barrier"] where metrics["\(arm)_path"] != .text("gm20b") {
            wrong.append("\(arm)_off_raw")
        }
        for arm in ["storage", "barrier"] {
            let differ = zip(runs[arm] ?? [], runs["plain"] ?? []).filter { $0 != $1 }.count
            metrics.set("\(arm)_bytes_differ", differ)
            if differ > 0 { wrong.append("\(arm)_bytes_differ") }
        }
        if metrics["storage_made"] != .integer(1) { wrong.append("storage_not_made_compressed") }
        if metrics["storage_compressed"] != .integer(1) { wrong.append("storage_not_compressed") }
        if metrics["storage_compressed_fallbacks"] != .integer(0) { wrong.append("storage_fell_back") }
        if metrics["plain_compressed"] == .integer(1) { wrong.append("reference_compressed") }
        return wrong.isEmpty ? .pass(metrics) : .fail(wrong.joined(separator: ","), metrics)
    }

    static func comptags(_ facade: NSObject?, _ texture: MTLTexture) -> Int {
        guard let facade, facade.responds(to: factsSelector) else { return 0 }
        let line = facade.perform(factsSelector, with: texture)?.takeUnretainedValue() as? String ?? ""
        return line.contains("comptags=1") ? 1 : 0
    }

    static func drawFetchLayers(
        _ gpu: GPU, target: MTLTexture, state: MTLRenderPipelineState, indexBuffer: MTLBuffer? = nil
    ) async throws -> String {
        try await gpu.run { commands in
            let e = commands.makeRenderCommandEncoder(descriptor: GPU.pass(
                target, clear: MTLClearColor(red: 0.2, green: 0.4, blue: 0.6, alpha: 1)
            ))!
            e.setRenderPipelineState(state)
            var corners = GPU.fullScreen
            e.setVertexBytes(&corners, length: MemoryLayout<SIMD4<Float>>.stride * 4, index: 0)
            for layer in 0 ..< 4 {
                var which = SIMD2<UInt32>(UInt32(layer), 1)
                e.setFragmentBytes(&which, length: 8, index: 0)
                if let indexBuffer {
                    e.drawIndexedPrimitives(
                        type: .triangleStrip, indexCount: 4, indexType: .uint16, indexBuffer: indexBuffer,
                        indexBufferOffset: 0
                    )
                } else {
                    e.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4)
                }
            }
            e.endEncoding()
        }.path
    }

    /// A private target, on compressed memory in the compressed arms (CompressionSettled.remade)
    func target(_ gpu: GPU, _ facade: NSObject, plain: Bool) async throws -> MTLTexture {
        let make = { try gpu.texture(.bgra8Unorm, Self.side, Self.side, usage: [.renderTarget, .shaderRead]) }
        if plain { return try make() }
        return try await CompressionSettled.remade(gpu.device, make)
    }
}
