import Foundation
import HWTestCommon
import HWTestCore
import HWTestGPU
import HWTestKit
import IOSurface
import Metal

/// A connection's SubmitJob beside its BoImport (drivers/TegraGM20B/TegraGM20BUserClientDispatch.cpp): an import's
/// wiring, zero-fill faults, page walk and clean run before the connection's lock and submit gate, so a command buffer
/// committed while another thread makes textures over fresh IOSurfaces is scheduled without waiting for them. One
/// thread makes textures over new 4096x2048 surfaces back to back; this one commits fills of a private buffer
/// meanwhile, timing each from commit to waitUntilScheduled, and the same with no imports first. A submission is beside
/// the imports when its time overlaps one. An import's own wiring is timed on the test's own connection: a fresh
/// surface's BoImport less a second BoImport of it, which adopts the first's wiring (TegraGM20BUserClientBo.cpp
/// sharedWiringFind) and so skips the zero-fill, page walk, nvkm memory and clean (`wire_ms`; both imports' times are
/// logged). The surfaces are 32 MiB so that half a wiring stands clear of the run's contention (ImportBesideVerdict:
/// 3.5 MiB wired in 0.28 ms on boot 22, too short to tell, makes about 2.6 ms); four of them, 128 MiB, are held. Fails
/// when imports add half a wiring or more to the submissions' p99. Two arms: fills of a private buffer, and (`shared_*`
/// keys) fills of a shared, CPU-cached one, whose command buffers take the device lock to capture their CPU completion
/// (alias.cpp captureCpuCompletion). The runtime holds no device lock across a surface texture's import, so both
/// arms meet the imports only in the kernel.
struct ImportBesideSubmitsTest: GPUPathTest {
    let id = "gpu.path.import_beside_submits"
    let name = "Command buffers are scheduled without waiting for another thread's IOSurface imports"
    let counters = ["submit_jobs"]
    static let width = 4096, height = 2048, rowBytes = 16384, imports = 4, quiet = 160, minimumBeside = 40
    static let calibrations = 3, fillBytes = 256, warmFills = 8
    static let boImportGpuReads: UInt32 = 1

    /// One timed span on DispatchTime's clock, in ms
    struct Span {
        let start: Double, end: Double
        var ms: Double { end - start }
        func overlaps(_ other: Span) -> Bool { start < other.end && other.start < end }
    }

    /// The other thread: textures over fresh surfaces one after another, each kept until the timing ends so no BoFree
    /// (still a mutation behind the submit gate) lands among the submissions.
    final class Importer: @unchecked Sendable {
        private let lock = NSLock()
        private var running = true
        private(set) var spans: [Span] = []
        private(set) var made: [(IOSurface, MTLTexture)] = []
        private(set) var failure: String?
        private let finished = DispatchSemaphore(value: 0)

        var isRunning: Bool {
            lock.lock()
            defer { lock.unlock() }
            return running
        }

        func start(_ device: MTLDevice) {
            Thread { [self] in
                for _ in 0 ..< ImportBesideSubmitsTest.imports {
                    guard let surface = ImportBesideSubmitsTest.surface() else {
                        failure = "an IOSurface was not made"
                        break
                    }
                    let start = ImportBesideSubmitsTest.nowMs()
                    guard
                        let texture = device.makeTexture(
                            descriptor: ImportBesideSubmitsTest.sampled, iosurface: surface, plane: 0
                        )
                    else {
                        failure = "makeTexture(iosurface:) returned nil"
                        break
                    }
                    spans.append(Span(start: start, end: ImportBesideSubmitsTest.nowMs()))
                    made.append((surface, texture))
                }
                lock.lock()
                running = false
                lock.unlock()
                finished.signal()
            }.start()
        }

        func wait() { finished.wait() }
    }

    static var sampled: MTLTextureDescriptor {
        let descriptor = MTLTextureDescriptor.texture2D(
            .bgra8Unorm,
            width,
            height,
            usage: [.shaderRead],
            storage: .shared
        )
        return descriptor
    }

    static func surface() -> IOSurface? {
        try? GPU.makeBGRA8Surface(width: width, height: height, rowBytes: rowBytes)
    }

    static func nowMs() -> Double { Double(DispatchTime.now().uptimeNanoseconds) / 1e6 }

    func exercise(_ gpu: GPU, _: TestContext, _ metrics: inout Metrics) async throws -> [String] {
        guard let connection = GPUConnection() else { throw TestFailure("no TegraGM20B connection") }
        let (wireMs, firstMs, secondMs) = try Self.wiring(connection)
        metrics.set("wire_ms", wireMs, digits: 2)
        metrics.set("boimport_ms", firstMs, digits: 2)
        metrics.set("boimport_again_ms", secondMs, digits: 2)
        var failures: [String] = []
        for (arm, storage) in [("", MTLResourceOptions.storageModePrivate), ("shared_", .storageModeShared)] {
            guard let target = gpu.device.makeBuffer(length: Self.fillBytes, options: storage) else {
                throw TestFailure("no \(arm.isEmpty ? "private" : "shared") buffer")
            }
            let found = try Self.beside(gpu, target, wireMs: wireMs, arm, &metrics)
            failures += found.map { arm.isEmpty ? $0 : "shared: " + $0 }
        }
        return failures
    }

    /// Submissions filling `target` alone and beside another thread's imports, their keys prefixed with `arm`
    static func beside(
        _ gpu: GPU, _ target: MTLBuffer, wireMs: Double, _ arm: String, _ metrics: inout Metrics
    ) throws -> [String] {
        for _ in 0 ..< Self.warmFills { _ = try Self.submit(gpu, target) }
        let quiet = try (0 ..< Self.quiet).map { _ in try Self.submit(gpu, target) }
        let importer = Importer()
        importer.start(gpu.device)
        var during: [Span] = []
        while importer.isRunning { during.append(try Self.submit(gpu, target)) }
        importer.wait()
        let beside = during.filter { submission in importer.spans.contains { $0.overlaps(submission) } }
        let quietMs = quiet.map(\.ms), besideMs = beside.map(\.ms)
        let quietP99 = Stats.percentile(quietMs, 0.99), besideP99 = Stats.percentile(besideMs, 0.99)
        metrics.set(arm + "import_ms", Self.median(importer.spans.map(\.ms)), digits: 2)
        metrics.set(arm + "imports", importer.made.count)
        metrics.set(arm + "beside", beside.count)
        metrics.set(arm + "quiet_p99_ms", quietP99, digits: 2)
        metrics.set(arm + "quiet_worst_ms", quiet.map(\.ms).max() ?? 0, digits: 2)
        metrics.set(arm + "beside_p99_ms", besideP99, digits: 2)
        metrics.set(arm + "beside_worst_ms", beside.map(\.ms).max() ?? 0, digits: 2)
        metrics.set(arm + "added_p99_ms", ImportBesideVerdict.addedP99(quiet: quietMs, beside: besideMs), digits: 2)
        withExtendedLifetime(importer.made) {}
        return (importer.failure.map { [$0] } ?? [])
            + ImportBesideVerdict.failures(
                wireMs: wireMs, quiet: quietMs, beside: besideMs, minimumBeside: Self.minimumBeside
            )
    }

    /// One fill of the private buffer: commit to scheduled, then waited for to completion outside the span.
    static func submit(_ gpu: GPU, _ target: MTLBuffer) throws -> Span {
        guard let commands = gpu.queue.makeCommandBuffer(), let blit = commands.makeBlitCommandEncoder() else {
            throw TestFailure("no command buffer")
        }
        blit.fill(buffer: target, range: 0 ..< fillBytes, value: 0x5a)
        blit.endEncoding()
        let start = nowMs()
        commands.commit()
        commands.waitUntilScheduled()
        let span = Span(start: start, end: nowMs())
        try gpu.finish([commands])
        return span
    }

    /// On the test's own connection, the median over fresh surfaces: the first BoImport less a second BoImport of the
    /// same pages, and each import's own time, in ms.
    static func wiring(_ connection: GPUConnection) throws -> (Double, Double, Double) {
        var wires: [Double] = [], firsts: [Double] = [], seconds: [Double] = []
        for _ in 0 ..< calibrations {
            guard let surface = surface() else { throw TestFailure("an IOSurface was not made") }
            let first = try boImport(connection, surface)
            let second = try boImport(connection, surface)
            for (handle, _) in [first, second] {
                _ = connection.call(
                    GPUConnection.boFreeMethod, GPUConnection.words(halves(handle)), outputSize: 0
                )
            }
            firsts.append(first.ms)
            seconds.append(second.ms)
            wires.append(first.ms - second.ms)
        }
        return (median(wires), median(firsts), median(seconds))
    }

    static func boImport(_ connection: GPUConnection, _ surface: IOSurface) throws -> (handle: UInt64, ms: Double) {
        let page = Int(getpagesize())
        let bytes = UInt64((surface.allocationSize + page - 1) / page * page)
        let address = UInt64(UInt(bitPattern: surface.baseAddress))
        let id = IOSurfaceGetID(surface)
        let start = nowMs()
        let (kr, reply) = connection.call(
            GPUConnection.boImportMethod,
            GPUConnection.words(halves(address) + halves(bytes) + [id, boImportGpuReads]), outputSize: 16
        )
        let ms = nowMs() - start
        guard kr == KERN_SUCCESS else { throw TestFailure("BoImport of a fresh surface: \(GPUConnection.hex(kr))") }
        return (GPUConnection.uint64(reply, 0), ms)
    }

    static func halves(_ value: UInt64) -> [UInt32] { [UInt32(truncatingIfNeeded: value), UInt32(value >> 32)] }

    static func median(_ values: [Double]) -> Double {
        let sorted = values.sorted()
        return sorted.isEmpty ? 0 : sorted[sorted.count / 2]
    }
}
