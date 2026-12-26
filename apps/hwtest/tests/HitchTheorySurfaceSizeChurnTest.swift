import CoreVideo
import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import IOSurface
import Metal
import QuartzCore

struct HitchTheorySurfaceSizeChurnTest: HWTest {
    let id = "hitch.theory.surface_size_churn"
    let name = "Hitch theory C: heterogeneous IOSurface and MTLTexture churn over live backdrop"
    let subsystem = Subsystem.compositor
    var timeout: TimeInterval { 35 }

    static let baselineSeconds = 1.5
    static let churnSeconds = 3.5

    func run(_ context: TestContext) async throws -> Outcome {
        let gpu = try GPU.make()
        let paths = CommandPaths()
        let (base, active, stats) = try await HitchTheory.runScrollSession(
            context, layout: .backdropWithPreview, baselineSeconds: Self.baselineSeconds
        ) { stage in
            try await SurfaceChurnRunner.run(gpu: gpu, paths: paths, duration: Self.churnSeconds) { surface in
                Task { @MainActor in stage.setPreviewSurface(surface) }
            }
        }
        return Self.judge(base: base, active: active, stats: stats, gpu: gpu, paths: paths)
    }

    static func judge(
        base: HitchTheoryWindow,
        active: HitchTheoryWindow,
        stats: SurfaceChurnStats,
        gpu: GPU,
        paths: CommandPaths
    ) -> Outcome {
        var metrics = Metrics()
        HitchTheory.recordPrimaryWindow(&metrics, window: active)
        HitchTheory.recordBaseline(&metrics, window: base)
        metrics.set("surfaces_made", stats.surfacesMade)
        metrics.set("failures", stats.failures)
        HitchTheory.recordDistribution(&metrics, prefix: "surface_create_", values: stats.surfaceCreateMs)
        metrics.set("iosurface_alloc_p99_ms", Stats.percentile(stats.iosurfaceAllocMs, 0.99), digits: 2)
        metrics.set("mtl_import_p99_ms", Stats.percentile(stats.mtlImportMs, 0.99), digits: 2)
        metrics.set("mtl_import_max_ms", stats.mtlImportMs.max() ?? 0, digits: 2)
        metrics.set("gpu_draw_p99_ms", Stats.percentile(stats.gpuDrawMs, 0.99), digits: 2)
        metrics.set("gpu_draw_max_ms", stats.gpuDrawMs.max() ?? 0, digits: 2)
        metrics.set("surface_free_p99_ms", Stats.percentile(stats.surfaceFreeMs, 0.99), digits: 2)
        metrics.set(
            "hitch_overlap_create",
            HitchTheory.overlapCount(
                presentedTimes: active.presentedTimes,
                thresholdMs: HitchTheory.hitchThresholdMs,
                events: stats.createSpikes
            )
        )
        if let compMade = stats.compMadeDelta { metrics.set("comp_made_delta", compMade) }
        if let compRefused = stats.compRefusedDelta { metrics.set("comp_refused_delta", compRefused) }
        if let poolDelta = stats.poolDeltaKB { metrics.set("pool_delta_kb", poolDelta) }
        if let headersLeft = stats.headersLeft { metrics.set("headers_left", headersLeft) }

        return .judged(
            HitchTheory.scrollPacingChecks(
                base: base, active: active, activeLabel: "churn",
                workloadCheck: (
                    "churned >= 40 surfaces with zero failures (\(stats.surfacesMade), fail \(stats.failures))",
                    stats.surfacesMade >= 40 && stats.failures == 0
                )
            ),
            metrics,
            proof: gpu.proof
        ).onRawPath(paths, device: gpu.device)
    }
}

struct SurfaceShape {
    let width: Int
    let height: Int
    let pixelFormat: MTLPixelFormat
    let cvFormat: OSType
    let bytesPerElement: Int
    let withDepth: Bool
}

struct SurfaceChurnStats {
    let surfacesMade: Int
    let failures: Int
    let surfaceCreateMs: [Double]
    let iosurfaceAllocMs: [Double]
    let mtlImportMs: [Double]
    let gpuDrawMs: [Double]
    let surfaceFreeMs: [Double]
    let createSpikes: [(start: Double, end: Double)]
    let compMadeDelta: Int?
    let compRefusedDelta: Int?
    let poolDeltaKB: Int?
    let headersLeft: Int?
}

private enum SurfaceChurnRunner {
    private static func shape(
        _ width: Int,
        _ height: Int,
        _ pixelFormat: MTLPixelFormat,
        _ cvFormat: OSType,
        _ bytesPerElement: Int,
        depth: Bool = false
    ) -> SurfaceShape {
        SurfaceShape(
            width: width,
            height: height,
            pixelFormat: pixelFormat,
            cvFormat: cvFormat,
            bytesPerElement: bytesPerElement,
            withDepth: depth
        )
    }

    static let shapes: [SurfaceShape] = [
        shape(64, 64, .bgra8Unorm, kCVPixelFormatType_32BGRA, 4),
        shape(96, 96, .r8Unorm, kCVPixelFormatType_OneComponent8, 1),
        shape(128, 128, .bgra8Unorm_srgb, kCVPixelFormatType_32BGRA, 4),
        shape(160, 120, .rgba16Float, kCVPixelFormatType_64RGBAHalf, 8),
        shape(213, 141, .bgra8Unorm, kCVPixelFormatType_32BGRA, 4),
        shape(256, 192, .rgba16Float, kCVPixelFormatType_64RGBAHalf, 8, depth: true),
        shape(317, 193, .bgra8Unorm_srgb, kCVPixelFormatType_32BGRA, 4),
        shape(360, 240, .r8Unorm, kCVPixelFormatType_OneComponent8, 1),
        shape(405, 270, .bgra8Unorm, kCVPixelFormatType_32BGRA, 4, depth: true),
        shape(512, 320, .rgba16Float, kCVPixelFormatType_64RGBAHalf, 8),
        shape(576, 360, .bgra8Unorm_srgb, kCVPixelFormatType_32BGRA, 4, depth: true),
        shape(640, 360, .bgra8Unorm, kCVPixelFormatType_32BGRA, 4),
        shape(768, 432, .bgra8Unorm, kCVPixelFormatType_32BGRA, 4, depth: true),
        shape(854, 480, .rgba16Float, kCVPixelFormatType_64RGBAHalf, 8),
        shape(960, 540, .bgra8Unorm, kCVPixelFormatType_32BGRA, 4, depth: true),
        shape(1280, 720, .bgra8Unorm, kCVPixelFormatType_32BGRA, 4),
    ]

    static let ringCapacity = 6
    static let createSpikeMs = 6.0

    private struct Pipelines {
        let color: [MTLPixelFormat: MTLRenderPipelineState]
        let colorDepth: [MTLPixelFormat: MTLRenderPipelineState]

        init(gpu: GPU) throws {
            var color: [MTLPixelFormat: MTLRenderPipelineState] = [:]
            var colorDepth: [MTLPixelFormat: MTLRenderPipelineState] = [:]
            for format: MTLPixelFormat in [.bgra8Unorm, .bgra8Unorm_srgb, .rgba16Float] {
                color[format] = try gpu.render(fragment: "solid_fragment", format: format)
                colorDepth[format] = try gpu.render(
                    fragment: "solid_fragment", format: format, depth: .depth32Float
                )
            }
            self.color = color
            self.colorDepth = colorDepth
        }
    }

    private struct Worker {
        let gpu: GPU
        let pipelines: Pipelines
        let paths: CommandPaths
        let compBefore: [String: Int]
        let memBefore: [String: Int]
        let onDisplaySurface: (IOSurface) -> Void

        func run(until deadline: Double) -> SurfaceChurnStats {
            var ring: [(IOSurface, MTLTexture)] = []
            var surfaceCreateMs: [Double] = [], iosurfaceAllocMs: [Double] = []
            var mtlImportMs: [Double] = [], gpuDrawMs: [Double] = [], surfaceFreeMs: [Double] = []
            var createSpikes: [(start: Double, end: Double)] = []
            var surfacesMade = 0, failures = 0, index = 0

            while CACurrentMediaTime() < deadline {
                let shape = shapes[index % shapes.count]
                index += 1
                let t0 = CACurrentMediaTime()
                guard let surface = makeSurface(shape) else {
                    failures += 1
                    continue
                }
                let t1 = CACurrentMediaTime()
                guard let texture = makeTexture(device: gpu.device, surface: surface, shape: shape) else {
                    failures += 1
                    continue
                }
                let t2 = CACurrentMediaTime()
                let createMs = (t2 - t0) * 1000
                iosurfaceAllocMs.append((t1 - t0) * 1000)
                mtlImportMs.append((t2 - t1) * 1000)
                surfaceCreateMs.append(createMs)
                if createMs > createSpikeMs { createSpikes.append((start: t0, end: t2)) }

                let drawOk = drawInto(texture: texture, shape: shape, seed: index)
                let t3 = CACurrentMediaTime()
                if drawOk {
                    gpuDrawMs.append((t3 - t2) * 1000)
                    surfacesMade += 1
                    if shape.pixelFormat == .bgra8Unorm && surfacesMade % 4 == 0 { onDisplaySurface(surface) }
                } else {
                    failures += 1
                }

                ring.append((surface, texture))
                if ring.count > ringCapacity || index % 24 == 0 {
                    let f0 = CACurrentMediaTime()
                    if index % 24 == 0 { ring.removeAll(keepingCapacity: true) } else { ring.removeFirst() }
                    surfaceFreeMs.append((CACurrentMediaTime() - f0) * 1000)
                }
            }
            ring.removeAll()
            let compAfter = GM20BFacade.compression(of: gpu.device)
            let memAfter = GM20BFacade.memory(of: gpu.device)
            let compMade = compAfter["made"].flatMap { after in compBefore["made"].map { after - $0 } }
            let compRefused = compAfter["refused"].flatMap { after in compBefore["refused"].map { after - $0 } }
            let poolDeltaKB = memAfter["pool"].flatMap { after in memBefore["pool"].map { (after - $0) >> 10 } }
            return SurfaceChurnStats(
                surfacesMade: surfacesMade,
                failures: failures,
                surfaceCreateMs: surfaceCreateMs,
                iosurfaceAllocMs: iosurfaceAllocMs,
                mtlImportMs: mtlImportMs,
                gpuDrawMs: gpuDrawMs,
                surfaceFreeMs: surfaceFreeMs,
                createSpikes: createSpikes,
                compMadeDelta: compMade,
                compRefusedDelta: compRefused,
                poolDeltaKB: poolDeltaKB,
                headersLeft: memAfter["headers_left"]
            )
        }

        private func drawInto(texture: MTLTexture, shape: SurfaceShape, seed: Int) -> Bool {
            guard let commands = gpu.queue.makeCommandBuffer() else { return false }
            let pass = MTLRenderPassDescriptor()
            let hue = Float(seed % 60) / 60.0
            pass.colorAttachments[0].texture = texture
            pass.colorAttachments[0].loadAction = .clear
            pass.colorAttachments[0].clearColor = MTLClearColor(red: 0, green: 0, blue: 0, alpha: 1)
            pass.colorAttachments[0].storeAction = .store
            let depth: MTLTexture? = shape.withDepth
                ? try? gpu.texture(
                    .depth32Float, shape.width, shape.height, usage: [.renderTarget], storage: .memoryless
                )
                : nil
            if let depth {
                pass.depthAttachment.texture = depth
                pass.depthAttachment.loadAction = .clear
                pass.depthAttachment.clearDepth = 1
                pass.depthAttachment.storeAction = .dontCare
            }
            guard let encoder = commands.makeRenderCommandEncoder(descriptor: pass) else { return false }
            let pipeline = depth != nil ? pipelines.colorDepth[shape.pixelFormat] : pipelines.color[shape.pixelFormat]
            if let pipeline {
                encoder.setRenderPipelineState(pipeline)
                let x0 = Float((seed % 20) - 10) / 20.0
                let quad = GPU.quad(x0: x0 - 0.35, y0: -0.45, x1: x0 + 0.35, y1: 0.45, z: 0.5)
                GPU.draw(encoder, corners: quad, color: SIMD4(0.15 + hue * 0.5, 0.3, 0.75 - hue * 0.4, 1))
            }
            encoder.endEncoding()
            paths.watch(commands)
            commands.commit()
            commands.waitUntilCompleted()
            return commands.status != .error
        }
    }

    static func run(
        gpu: GPU,
        paths: CommandPaths,
        duration: Double,
        onDisplaySurface: @escaping (IOSurface) -> Void
    ) async throws -> SurfaceChurnStats {
        let worker = Worker(
            gpu: gpu,
            pipelines: try Pipelines(gpu: gpu),
            paths: paths,
            compBefore: GM20BFacade.compression(of: gpu.device),
            memBefore: GM20BFacade.memory(of: gpu.device),
            onDisplaySurface: onDisplaySurface
        )
        return await withCheckedContinuation { continuation in
            let deadline = CACurrentMediaTime() + duration
            let group = DispatchGroup()
            let resultLock = NSLock()
            var result: SurfaceChurnStats?

            HitchTheory.launchWorker(group, qos: .userInitiated) {
                let stats = worker.run(until: deadline)
                resultLock.withLock { result = stats }
            }

            group.notify(queue: DispatchQueue.global(qos: .userInitiated)) {
                let finalStats = resultLock.withLock { result! }
                continuation.resume(returning: finalStats)
            }
        }
    }

    private static func makeSurface(_ shape: SurfaceShape) -> IOSurface? {
        let stride = (shape.width * shape.bytesPerElement + 63) / 64 * 64
        let props: [IOSurfacePropertyKey: Any] = [
            .width: shape.width,
            .height: shape.height,
            .bytesPerElement: shape.bytesPerElement,
            .bytesPerRow: stride,
            .allocSize: stride * shape.height,
            .pixelFormat: shape.cvFormat,
        ]
        return IOSurface(properties: props)
    }

    private static func makeTexture(device: MTLDevice, surface: IOSurface, shape: SurfaceShape) -> MTLTexture? {
        let desc = MTLTextureDescriptor.texture2D(
            shape.pixelFormat,
            shape.width,
            shape.height,
            usage: [.renderTarget, .shaderRead],
            storage: .shared
        )
        return device.makeTexture(
            descriptor: desc, iosurface: unsafeBitCast(surface, to: IOSurfaceRef.self), plane: 0
        )
    }
}
