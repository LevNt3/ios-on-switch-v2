import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import IOSurface
import Metal

/// A GPU reader parked on a writer promise (drivers/TegraGM20B/SwitchGpuWriterPromise.h) goes on once the CPU writes
/// the promise's word. The test's own connection imports an IOSurface and promises its writes (TegraGM20BJobABI.h
/// method 34) with no job to keep the promise; a raw command buffer of the Metal device, another connection, copies the
/// surface into a buffer, so its job acquires the promise's fence word on the GPU (ACQ_GEQ) and parks there. 30 ms
/// later the test cancels the promise, which the kernel writes from the CPU. The copy must complete soon after, with
/// the surface's CPU fill: a channel parked on ACQ_GEQ reads the word again after a CPU write, which the kernel's
/// cancel, kill and close releases and the give-up's raise all rely on. Were it not so, the copy would wait for good:
/// an unkept promise is never given up (gpu.path.promise_unkept).
public struct PromiseCancelPathTest: GPUPathTest {
    public let id = "gpu.path.promise_cancel"
    public let name = "A job parked on the GPU for a writer promise goes on once the CPU cancels it"
    public let counters = ["writer_promises", "promise_waits", "promise_cpu_releases"]
    public static let size = 64, parkMs = 30.0, goesOnMs = 150.0
    public static let fill: [UInt8] = [255, 0, 0, 255] // BGRA blue
    public static let boImport: UInt32 = 3, boFree: UInt32 = 4, writerPromise: UInt32 = 34
    public static let surfaceWrite: UInt32 = 1 << 1, promiseMake: UInt32 = 0, promiseCancel: UInt32 = 1

    public init() {}

    public static func halves(_ value: UInt64) -> [UInt32] { [UInt32(value & 0xffff_ffff), UInt32(value >> 32)] }

    public static func free(_ handle: UInt64, _ maker: GPUConnection) {
        _ = maker.call(boFree, GPUConnection.words(halves(handle)), outputSize: 0)
    }

    public static func promise(_ surface: IOSurface, _ maker: GPUConnection) throws -> (UInt64, UInt32) {
        let handle = try imported(surface, maker)
        let (kr, promise) = make(handle, maker, channel: 1)
        guard kr == KERN_SUCCESS else {
            free(handle, maker)
            throw TestFailure("the writer promise was refused: \(GPUConnection.hex(kr))")
        }
        return (handle, promise)
    }

    public static func imported(_ surface: IOSurface, _ maker: GPUConnection) throws -> UInt64 {
        let page = Int(getpagesize())
        let bytes = UInt32((surface.allocationSize + page - 1) / page * page)
        surface.lock(options: [], seed: nil)
        let address = UInt64(UInt(bitPattern: surface.baseAddress))
        surface.unlock(options: [], seed: nil)
        let id = IOSurfaceGetID(unsafeBitCast(surface, to: IOSurfaceRef.self))
        let imported = maker.call(boImport, GPUConnection.words(halves(address) + [bytes, 0, id, 0]), outputSize: 16)
        guard imported.0 == KERN_SUCCESS else {
            throw TestFailure("the surface's import was refused: \(GPUConnection.hex(imported.0))")
        }
        return GPUConnection.uint64(imported.1, 0)
    }

    public static func make(_ handle: UInt64, _ maker: GPUConnection, channel: UInt32) -> (kern_return_t, UInt32) {
        let use = GPUConnection.words(halves(handle) + [surfaceWrite, 0])
        let made = use.withUnsafeBytes { uses -> (kern_return_t, [UInt8]) in
            let at = UInt64(UInt(bitPattern: uses.baseAddress!))
            return maker.call(
                writerPromise, GPUConnection.words(halves(at) + [promiseMake, 1, 0, channel]), outputSize: 8
            )
        }
        return (made.0, GPUConnection.uint32(made.1, 0))
    }

    public static func cancel(_ promise: UInt32, _ maker: GPUConnection) -> kern_return_t {
        maker.call(writerPromise, GPUConnection.words([0, 0, promiseCancel, 0, promise, 0]), outputSize: 8).0
    }

    public static func makeSurfaceCopyTargets(
        _ gpu: GPU, surface: IOSurface, size: Int
    ) throws -> (source: MTLTexture, copied: MTLBuffer) {
        let descriptor = MTLTextureDescriptor.texture2D(.bgra8Unorm, size, size, usage: [.shaderRead], storage: .shared)
        guard let source = gpu.device.makeTexture(descriptor: descriptor, iosurface: surface, plane: 0),
              let copied = gpu.device.makeBuffer(length: size * size * 4, options: .storageModeShared)
        else { throw TestFailure("no surface texture or buffer") }
        return (source, copied)
    }

    public static func makeSurfaceCopyCommand(
        _ gpu: GPU, source: MTLTexture, copied: MTLBuffer, size: Int
    ) throws -> MTLCommandBuffer {
        guard let commands = gpu.queue.makeCommandBuffer(), let blit = commands.makeBlitCommandEncoder() else {
            throw TestFailure("no command buffer")
        }
        let rowBytes = size * 4
        blit.copy(
            from: source, sourceSlice: 0, sourceLevel: 0, sourceOrigin: MTLOrigin(x: 0, y: 0, z: 0),
            sourceSize: MTLSize(width: size, height: size, depth: 1), to: copied, destinationOffset: 0,
            destinationBytesPerRow: rowBytes, destinationBytesPerImage: rowBytes * size
        )
        blit.endEncoding()
        return commands
    }

    public static func judgeParkAndCancel(
        what: String, start: DispatchTime, ended: DispatchTime, cancel: PromiseDelayedCancel,
        parkMs: Double, goesOnMs: Double, metrics: inout Metrics
    ) -> [String] {
        let tookMs = PromiseUnkeptPathTest.ms(start, ended)
        let afterMs = PromiseUnkeptPathTest.ms(cancel.at, ended)
        metrics.set("took_ms", String(format: "%.1f", tookMs))
        metrics.set("after_cancel_ms", String(format: "%.1f", afterMs))
        var failures: [String] = []
        if cancel.result != KERN_SUCCESS {
            failures.append("the cancel was refused: \(GPUConnection.hex(cancel.result))")
        }
        if tookMs < parkMs * 0.8 {
            failures.append(String(format: "the %@ %.1f ms in: it never waited for the promise", what, tookMs))
        }
        if afterMs > goesOnMs {
            failures.append(
                String(format: "the %@ %.1f ms after the cancel (at most %.0f)", what, afterMs, goesOnMs)
            )
        }
        return failures
    }

    public func exercise(_ gpu: GPU, _ context: TestContext, _ metrics: inout Metrics) async throws -> [String] {
        guard PathParts.ownRouteRaw(gpu, part: "the test", counters: counters, &metrics) else { return [] }
        let surface = try GPU.makeBGRA8Surface(width: Self.size, height: Self.size, fill: Self.fill)
        guard let maker = GPUConnection() else { throw TestFailure("no TegraGM20B connection") }
        let (handle, promise) = try Self.promise(surface, maker)
        defer { Self.free(handle, maker) }

        let (source, copied) = try Self.makeSurfaceCopyTargets(gpu, surface: surface, size: Self.size)
        let commands = try Self.makeSurfaceCopyCommand(gpu, source: source, copied: copied, size: Self.size)
        let start = DispatchTime.now()
        let cancel = PromiseDelayedCancel(maker, promise: promise, deadline: start + Self.parkMs / 1000)
        commands.commit()
        commands.waitUntilCompleted()
        let ended = DispatchTime.now()
        cancel.wait()
        var failures = Self.judgeParkAndCancel(
            what: "copy ended", start: start, ended: ended, cancel: cancel,
            parkMs: Self.parkMs, goesOnMs: Self.goesOnMs, metrics: &metrics
        )
        if commands.status != .completed { failures.append("the copy ended \(commands.status.rawValue)") }
        let got = Array(UnsafeRawBufferPointer(start: copied.contents(), count: 4))
        if got != Self.fill { failures.append("the copy read \(got), not the surface's \(Self.fill)") }
        return failures
    }
}

public final class PromiseDelayedCancel: @unchecked Sendable {
    public private(set) var at = DispatchTime.now()
    public private(set) var result = KERN_SUCCESS
    private let done = DispatchSemaphore(value: 0)

    public init(_ maker: GPUConnection, promise: UInt32, deadline: DispatchTime) {
        DispatchQueue.global().asyncAfter(deadline: deadline) { [self] in
            at = DispatchTime.now()
            result = PromiseCancelPathTest.cancel(promise, maker)
            done.signal()
        }
    }

    public func wait() { done.wait() }
}
