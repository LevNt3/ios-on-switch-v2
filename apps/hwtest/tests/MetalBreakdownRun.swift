import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import HWTestShared
import Metal
import QuartzCore
import UIKit

struct MetalBreakdownSnapshot {
    let frames, nilDrawables, failed, ringTimeouts: Int
    let encodeMs, drawableWaitMs, queueMs, gpuMs, wallMs, presentedTimes: [Double]
    let gpuClock: String
}

final class MetalBreakdownCollector: @unchecked Sendable {
    private let lock = NSLock()
    private var frames = 0, nilDrawables = 0, failed = 0, ringTimeouts = 0, nsClocks = 0, hostClocks = 0
    private var encodeMs: [Double] = [], drawableWaitMs: [Double] = [], queueMs: [Double] = []
    private var gpuMs: [Double] = [], wallMs: [Double] = [], presentedTimes: [Double] = []
    let commandPaths = CommandPaths()

    func recordNilDrawable() { lock.withLock { nilDrawables += 1 } }
    func recordRingTimeout() { lock.withLock { ringTimeouts += 1 } }
    func recordPresented(_ time: Double) { lock.withLock { presentedTimes.append(time) } }

    func recordSubmitted(encodeMs: Double, drawableWaitMs: Double) {
        lock.withLock {
            frames += 1
            self.encodeMs.append(encodeMs)
            self.drawableWaitMs.append(drawableWaitMs)
        }
    }

    func recordCompleted(_ buffer: MTLCommandBuffer, commitAt: Double, recordWallAndClock: Bool) {
        let doneAt = recordWallAndClock ? CACurrentMediaTime() : 0
        let kStart = buffer.kernelStartTime, kEnd = buffer.kernelEndTime
        let gStart = buffer.gpuStartTime, gEnd = buffer.gpuEndTime
        let hasGPU = gStart > 0 && gEnd >= gStart, hasKernel = kStart > 0 && kEnd >= kStart
        let clock = recordWallAndClock ? GM20BFacade.gpuClock(of: buffer) : nil
        let queueDelay: Double? =
            hasGPU && hasKernel ? max(0, (gStart - kStart) * 1000)
            : hasGPU ? max(0, (gStart - commitAt) * 1000)
            : hasKernel ? max(0, (kEnd - kStart) * 1000) : nil
        lock.withLock {
            if buffer.status == .error { failed += 1 }
            if let queueDelay { queueMs.append(queueDelay) }
            if hasGPU { gpuMs.append((gEnd - gStart) * 1000) }
            if recordWallAndClock {
                wallMs.append(max(0, (doneAt - commitAt) * 1000))
                if clock == "ns" { nsClocks += 1 } else if clock == "host" { hostClocks += 1 }
            }
        }
    }

    func snapshot() -> MetalBreakdownSnapshot {
        lock.withLock {
            let clock = nsClocks > 0 ? (hostClocks > 0 ? "mixed" : "ns") : (hostClocks > 0 ? "host" : "device")
            return MetalBreakdownSnapshot(
                frames: frames, nilDrawables: nilDrawables, failed: failed, ringTimeouts: ringTimeouts,
                encodeMs: encodeMs, drawableWaitMs: drawableWaitMs, queueMs: queueMs, gpuMs: gpuMs,
                wallMs: wallMs, presentedTimes: presentedTimes, gpuClock: clock
            )
        }
    }
}

@MainActor
private final class MetalBreakdownDriver: NSObject {
    private let layer: CAMetalLayer
    private let queue: MTLCommandQueue
    private let warmupFrames: Int
    private let totalFrames: Int
    private let ringSlots: Int
    private let recordWallAndClock: Bool
    private let inFlight: DispatchSemaphore?
    private let encode: (MTLCommandBuffer, MTLTexture, Int, Int) -> Bool
    private let collector: MetalBreakdownCollector
    private let done: Waiter<Bool>
    private var link: CADisplayLink?
    private var frame = 0
    private var lastBuffer: MTLCommandBuffer?

    init(
        layer: CAMetalLayer, queue: MTLCommandQueue, warmupFrames: Int, totalFrames: Int,
        ringSlots: Int, recordWallAndClock: Bool, collector: MetalBreakdownCollector, done: Waiter<Bool>,
        encode: @escaping (MTLCommandBuffer, MTLTexture, Int, Int) -> Bool
    ) {
        self.layer = layer
        self.queue = queue
        self.warmupFrames = warmupFrames
        self.totalFrames = totalFrames
        self.ringSlots = ringSlots
        self.recordWallAndClock = recordWallAndClock
        inFlight = ringSlots > 0 ? DispatchSemaphore(value: ringSlots) : nil
        self.encode = encode
        self.collector = collector
        self.done = done
        super.init()
    }

    func start() { link = CADisplayLink.make60Hz(target: self, selector: #selector(tick)) }

    func stop() -> MTLCommandBuffer? {
        link?.invalidate()
        link = nil
        return lastBuffer
    }

    @objc private func tick(_: CADisplayLink) {
        let currentFrame = frame
        let measuring = currentFrame >= warmupFrames
        frame += 1
        let tDrawable = CACurrentMediaTime()
        guard let drawable = layer.nextDrawable() else {
            if measuring { collector.recordNilDrawable() }
            return finishIfDone()
        }
        if let inFlight, inFlight.wait(timeout: .now() + .milliseconds(200)) != .success {
            if measuring { collector.recordRingTimeout() }
            return finishIfDone()
        }
        let tEncodeStart = CACurrentMediaTime()
        let slot = ringSlots > 0 ? currentFrame % ringSlots : 0
        guard let commands = queue.makeCommandBuffer(),
              encode(commands, drawable.texture, currentFrame, slot)
        else {
            inFlight?.signal()
            return finishIfDone()
        }
        let collector = collector, commitAt = CACurrentMediaTime(), sem = inFlight, wall = recordWallAndClock
        if measuring {
            drawable.addPresentedHandler { collector.recordPresented($0.presentedTime) }
            collector.commandPaths.watch(commands)
        }
        if sem != nil || measuring {
            commands.addCompletedHandler { buffer in
                sem?.signal()
                if measuring { collector.recordCompleted(buffer, commitAt: commitAt, recordWallAndClock: wall) }
            }
        }
        commands.present(drawable)
        commands.commit()
        let tCommitDone = CACurrentMediaTime()
        lastBuffer = commands
        if measuring {
            collector.recordSubmitted(
                encodeMs: (tCommitDone - tEncodeStart) * 1000, drawableWaitMs: (tEncodeStart - tDrawable) * 1000
            )
        }
        finishIfDone()
    }

    private func finishIfDone() {
        guard frame >= totalFrames else { return }
        link?.invalidate()
        link = nil
        done.resume(true)
    }
}

enum MetalBreakdownRun {
    static func execute(
        _ context: TestContext,
        gpu: GPU,
        warmupFrames: Int,
        measuredFrames: Int,
        ringSlots: Int = 0,
        recordWallAndClock: Bool = false,
        encode: @escaping @MainActor (MTLCommandBuffer, MTLTexture, Int, Int) -> Bool
    ) async throws -> (snapshot: MetalBreakdownSnapshot, paths: CommandPaths) {
        let collector = MetalBreakdownCollector()
        let done = Waiter<Bool>()
        let totalFrames = warmupFrames + measuredFrames

        let driver = await context.onStage(fullScreen: true) { stage -> MetalBreakdownDriver in
            let layer = CAMetalLayer.fullScreen(device: gpu.device, on: stage)
            return MetalBreakdownDriver(
                layer: layer, queue: gpu.queue, warmupFrames: warmupFrames, totalFrames: totalFrames,
                ringSlots: ringSlots, recordWallAndClock: recordWallAndClock, collector: collector, done: done,
                encode: encode
            )
        }

        await MainActor.run { driver.start() }
        _ = await done.wait(timeout: 20)
        let lastBuffer = await MainActor.run { driver.stop() }
        if let lastBuffer {
            let drained = Waiter<Bool>()
            lastBuffer.addCompletedHandler { _ in drained.resume(true) }
            _ = await drained.wait(timeout: 5)
        }
        try await Task.sleep(nanoseconds: 200_000_000)
        await context.clearStage()
        return (collector.snapshot(), collector.commandPaths)
    }

    static func recordTimings(
        _ metrics: inout Metrics,
        report: MetalBreakdownSnapshot,
        presentCount: Int,
        presentIntervals: [Double],
        fps1Pct: Double,
        includeWallIfUnpopulated: Bool = false,
        includeHitches: Bool = false
    ) {
        metrics.setDistribution("encode_", values: report.encodeMs)
        metrics.set("drawable_wait_p50_ms", Stats.percentile(report.drawableWaitMs, 0.5), digits: 2)
        metrics.set("drawable_wait_max_ms", report.drawableWaitMs.max() ?? 0, digits: 2)
        metrics.setDistribution("queue_", values: report.queueMs)
        metrics.setDistribution("gpu_", values: report.gpuMs)
        if includeWallIfUnpopulated && report.gpuMs.count < max(1, report.frames / 2) {
            metrics.set("wall_p50_ms", Stats.percentile(report.wallMs, 0.5), digits: 2)
            metrics.set("wall_p99_ms", Stats.percentile(report.wallMs, 0.99), digits: 2)
        }
        metrics.set("present_frames", presentCount)
        metrics.setDistribution("present_", values: presentIntervals)
        if includeHitches { metrics.set("hitches", presentIntervals.filter { $0 > 33.4 }.count) }
        metrics.set("fps_1pct", fps1Pct, digits: 1)
    }

    static func pacingChecks(
        _ report: MetalBreakdownSnapshot,
        presentCount: Int,
        presentP99: Double,
        presentMax: Double,
        fps1Pct: Double,
        extra: [(String, Bool)] = []
    ) -> [(String, Bool)] {
        [
            ("zero command buffer errors (\(report.failed))", report.failed == 0),
            ("zero nil drawables (\(report.nilDrawables))", report.nilDrawables == 0),
        ] + extra + [
            ("at least 100 of 120 frames presented (\(presentCount))", presentCount >= 100),
            ("present p99 < 50 ms (\(String(format: "%.1f", presentP99)) ms)", presentP99 < 50),
            ("present max < 150 ms (\(String(format: "%.1f", presentMax)) ms)", presentMax < 150),
            ("1%-low fps >= 20 (\(String(format: "%.1f", fps1Pct)))", fps1Pct >= 20),
        ]
    }
}
