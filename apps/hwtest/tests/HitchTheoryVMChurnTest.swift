import CoreGraphics
import Darwin
import Foundation
import HWTestCore
import HWTestKit
import QuartzCore
import UIKit

struct HitchTheoryVMMadviseChurnTest: HWTest {
    let id = "hitch.theory.vm_madvise_churn"
    let name = "Hitch theory A: VM/madvise/malloc and layer churn during live scroll"
    let subsystem = Subsystem.compositor
    var timeout: TimeInterval { 35 }

    static let baselineSeconds = 1.5
    static let churnSeconds = 3.5

    func run(_ context: TestContext) async throws -> Outcome {
        let (base, active, stats, churner) = try await HitchTheory.runScrollSession(
            context, layout: .list, baselineSeconds: Self.baselineSeconds,
            setup: { view, scroll -> MainLayerChurner in
                let screen = view.screenBounds
                let rect = CGRect(x: 12, y: screen.height - 116, width: 104, height: 104)
                let layerChurner = MainLayerChurner(hostFrame: rect)
                scroll.addChurnLayer(layerChurner.layer)
                return layerChurner
            }
        ) { stage, churner in
            await MainActor.run {
                stage.onTick = { frame in
                    if frame % 3 == 0 { churner.step(frame: frame) }
                }
            }
            let stats = await VMChurnRunner.run(duration: Self.churnSeconds)
            await MainActor.run { stage.onTick = nil }
            return stats
        }
        let mainLayerMs = await MainActor.run { churner.timingsMs }
        return Self.judge(base: base, active: active, stats: stats, mainLayerMs: mainLayerMs)
    }

    static func judge(
        base: HitchTheoryWindow,
        active: HitchTheoryWindow,
        stats: VMChurnStats,
        mainLayerMs: [Double]
    ) -> Outcome {
        var metrics = Metrics()
        HitchTheory.recordPrimaryWindow(&metrics, window: active)
        HitchTheory.recordBaseline(&metrics, window: base)
        metrics.set("alloc_ops", stats.allocMs.count)
        HitchTheory.recordDistribution(&metrics, prefix: "alloc_", values: stats.allocMs)
        metrics.set("vm_alloc_p99_ms", Stats.percentile(stats.vmAllocMs, 0.99), digits: 2)
        metrics.set("madvise_p99_ms", Stats.percentile(stats.madviseMs, 0.99), digits: 2)
        metrics.set("madvise_max_ms", stats.madviseMs.max() ?? 0, digits: 2)
        metrics.set("vm_dealloc_p99_ms", Stats.percentile(stats.vmDeallocMs, 0.99), digits: 2)
        metrics.set("malloc_p99_ms", Stats.percentile(stats.mallocMs, 0.99), digits: 2)
        metrics.set("main_layer_p99_ms", Stats.percentile(mainLayerMs, 0.99), digits: 2)
        metrics.set("main_layer_max_ms", mainLayerMs.max() ?? 0, digits: 2)
        metrics.set(
            "hitch_overlap_madvise",
            HitchTheory.overlapCount(
                presentedTimes: active.presentedTimes,
                thresholdMs: HitchTheory.hitchThresholdMs,
                events: stats.madviseSpikes
            )
        )
        metrics.set("vm_failures", stats.vmFailures)

        let linkP99 = Stats.percentile(active.linkMs, 0.99)
        return .judged(
            HitchTheory.scrollPacingChecks(
                base: base, active: active, activeLabel: "churn",
                workloadCheck: (
                    "VM/malloc churn ran cleanly (\(stats.allocMs.count) ops, \(stats.vmFailures) fail)",
                    stats.allocMs.count >= 50 && stats.vmFailures == 0
                ),
                extra: [("link p99 < 50 ms (\(String(format: "%.1f", linkP99)) ms)", linkP99 < 50)]
            ),
            metrics
        )
    }
}

struct VMChurnStats {
    let allocMs: [Double]
    let vmAllocMs: [Double]
    let madviseMs: [Double]
    let vmDeallocMs: [Double]
    let mallocMs: [Double]
    let madviseSpikes: [(start: Double, end: Double)]
    let vmFailures: Int
}

private struct VMLoopBatch {
    let cycles: [Double]
    let alloc: [Double]
    let madvise: [Double]
    let dealloc: [Double]
    let spikes: [(start: Double, end: Double)]
    let failures: Int
}

private final class VMChurnCollector: @unchecked Sendable {
    private let lock = NSLock()
    private var allocMs: [Double] = []
    private var vmAllocMs: [Double] = []
    private var madviseMs: [Double] = []
    private var vmDeallocMs: [Double] = []
    private var mallocMs: [Double] = []
    private var madviseSpikes: [(start: Double, end: Double)] = []
    private var vmFailures = 0

    func recordVM(_ batch: VMLoopBatch) {
        lock.withLock {
            allocMs += batch.cycles
            vmAllocMs += batch.alloc
            madviseMs += batch.madvise
            vmDeallocMs += batch.dealloc
            madviseSpikes += batch.spikes
            vmFailures += batch.failures
        }
    }

    func recordMalloc(_ samples: [Double]) {
        lock.withLock {
            allocMs += samples
            mallocMs += samples
        }
    }

    func finish() -> VMChurnStats {
        lock.withLock {
            VMChurnStats(
                allocMs: allocMs,
                vmAllocMs: vmAllocMs,
                madviseMs: madviseMs,
                vmDeallocMs: vmDeallocMs,
                mallocMs: mallocMs,
                madviseSpikes: madviseSpikes,
                vmFailures: vmFailures
            )
        }
    }
}

private enum VMChurnRunner {
    static let vmSizes = [64 << 10, 256 << 10, 512 << 10, 1 << 20]
    static let mallocSizes = [16 << 10, 64 << 10, 128 << 10, 256 << 10, 512 << 10]
    static let ringCapacity = 12
    static let spikeThresholdMs = 4.0

    static func run(duration: Double) async -> VMChurnStats {
        await withCheckedContinuation { continuation in
            let deadline = CACurrentMediaTime() + duration
            let collector = VMChurnCollector()
            let group = DispatchGroup()

            HitchTheory.launchWorker(group, qos: .userInitiated) {
                runVMLoop(deadline: deadline, collector: collector)
            }
            HitchTheory.launchWorker(group, qos: .utility) {
                runMallocImageLoop(deadline: deadline, collector: collector)
            }

            group.notify(queue: DispatchQueue.global(qos: .userInitiated)) {
                continuation.resume(returning: collector.finish())
            }
        }
    }

    private static func runVMLoop(deadline: Double, collector: VMChurnCollector) {
        let pageSize = max(4096, Int(getpagesize()))
        var cycles: [Double] = [], allocSamples: [Double] = []
        var madviseSamples: [Double] = [], deallocSamples: [Double] = []
        var spikes: [(start: Double, end: Double)] = []
        var failures = 0
        var index = 0
        cycles.reserveCapacity(2048)

        while CACurrentMediaTime() < deadline {
            let size = vmSizes[index % vmSizes.count]
            index += 1
            let t0 = CACurrentMediaTime()
            var address: vm_address_t = 0
            let status = vm_allocate(mach_task_self_, &address, vm_size_t(size), VM_FLAGS_ANYWHERE)
            guard status == KERN_SUCCESS, let pointer = UnsafeMutableRawPointer(bitPattern: UInt(address)) else {
                failures += 1
                continue
            }
            touchPages(pointer, size: size, pageSize: pageSize, seed: UInt8(truncatingIfNeeded: index))
            let t1 = CACurrentMediaTime()
            _ = madvise(pointer, size, MADV_FREE_REUSABLE)
            _ = madvise(pointer, size, MADV_FREE_REUSE)
            pointer.storeBytes(of: UInt8(truncatingIfNeeded: index &+ 1), as: UInt8.self)
            pointer.storeBytes(of: UInt8(truncatingIfNeeded: index &+ 2), toByteOffset: size - 1, as: UInt8.self)
            let t2 = CACurrentMediaTime()
            _ = vm_deallocate(mach_task_self_, address, vm_size_t(size))
            let t3 = CACurrentMediaTime()

            let adviseMs = (t2 - t1) * 1000
            allocSamples.append((t1 - t0) * 1000)
            madviseSamples.append(adviseMs)
            deallocSamples.append((t3 - t2) * 1000)
            cycles.append((t3 - t0) * 1000)
            if adviseMs > spikeThresholdMs { spikes.append((start: t1, end: t2)) }
        }
        collector.recordVM(
            VMLoopBatch(
                cycles: cycles,
                alloc: allocSamples,
                madvise: madviseSamples,
                dealloc: deallocSamples,
                spikes: spikes,
                failures: failures
            )
        )
    }

    private static func runMallocImageLoop(deadline: Double, collector: VMChurnCollector) {
        let pageSize = max(4096, Int(getpagesize()))
        var ring: [UnsafeMutableRawPointer?] = Array(repeating: nil, count: ringCapacity)
        defer { for ptr in ring { if let ptr { free(ptr) } } }
        var samples: [Double] = []
        samples.reserveCapacity(2048)
        let colorSpace = CGColorSpaceCreateDeviceRGB()
        var index = 0

        while CACurrentMediaTime() < deadline {
            let slot = index % ringCapacity
            let size = mallocSizes[index % mallocSizes.count]
            index += 1
            let t0 = CACurrentMediaTime()
            if let old = ring[slot] {
                free(old)
                ring[slot] = nil
            }
            if let block = malloc(size) {
                touchPages(block, size: size, pageSize: pageSize, seed: UInt8(truncatingIfNeeded: index))
                ring[slot] = block
            }
            if index % 4 == 0 {
                _ = renderOffscreenImage(colorSpace: colorSpace, seed: index)
            }
            samples.append((CACurrentMediaTime() - t0) * 1000)
        }
        collector.recordMalloc(samples)
    }

    private static func touchPages(_ pointer: UnsafeMutableRawPointer, size: Int, pageSize: Int, seed: UInt8) {
        var offset = 0
        while offset < size {
            let byte = seed &+ UInt8(truncatingIfNeeded: offset >> 12)
            pointer.storeBytes(of: byte, toByteOffset: offset, as: UInt8.self)
            offset += pageSize
        }
    }

    private static func renderOffscreenImage(colorSpace: CGColorSpace, seed: Int) -> CGImage? {
        let side = 128
        guard let ctx = CGContext(
            data: nil,
            width: side,
            height: side,
            bitsPerComponent: 8,
            bytesPerRow: side * 4,
            space: colorSpace,
            bitmapInfo: CGImageAlphaInfo.premultipliedFirst.rawValue | CGBitmapInfo.byteOrder32Little.rawValue
        ) else { return nil }
        let tone = CGFloat(seed % 64) / 64.0
        ctx.setFillColor(red: 0.2 + tone * 0.5, green: 0.35, blue: 0.8 - tone * 0.4, alpha: 1)
        ctx.fill(CGRect(x: 0, y: 0, width: side, height: side))
        return ctx.makeImage()
    }
}

@MainActor
private final class MainLayerChurner {
    private let host = CALayer()
    private var tiles: [CALayer] = []
    private var samples: [Double] = []
    private let maxTiles = 4

    init(hostFrame: CGRect) {
        host.frame = hostFrame
        host.masksToBounds = true
    }

    var layer: CALayer { host }
    var timingsMs: [Double] { samples }

    func step(frame: Int) {
        let t0 = CACurrentMediaTime()
        let renderer = UIGraphicsImageRenderer(size: CGSize(width: 96, height: 96))
        let hue = CGFloat(frame % 120) / 120.0
        let image = renderer.image { ctx in
            UIColor(hue: hue, saturation: 0.7, brightness: 0.85, alpha: 1).setFill()
            ctx.fill(CGRect(x: 0, y: 0, width: 96, height: 96))
            UIColor.white.withAlphaComponent(0.35).setFill()
            ctx.fill(CGRect(x: 12, y: 12 + (frame % 48), width: 72, height: 18))
        }
        let slot = (frame / 3) % maxTiles
        let child = CALayer()
        child.frame = CGRect(x: CGFloat(slot % 2) * 52, y: CGFloat(slot / 2) * 52, width: 48, height: 48)
        child.cornerRadius = 8
        child.masksToBounds = true
        child.contents = image.cgImage
        host.addSublayer(child)
        tiles.append(child)
        if tiles.count > maxTiles {
            tiles.removeFirst().removeFromSuperlayer()
        }
        samples.append((CACurrentMediaTime() - t0) * 1000)
    }
}
