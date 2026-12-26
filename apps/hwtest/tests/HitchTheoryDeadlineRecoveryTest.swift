import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import HWTestShared
import Metal
import QuartzCore
import UIKit

struct HitchTheoryDeadlineRecoveryTest: HWTest {
    let id = "hitch.theory.deadline_recovery"
    let name = "Hitch theory E: single 18-22 ms overrun recovery vs multi-frame cascade"
    let subsystem = Subsystem.compositor
    var timeout: TimeInterval { 35 }

    static let injectionCount = 12

    func run(_ context: TestContext) async throws -> Outcome {
        let done = Waiter<Bool>()
        let stage = await context.onStage(fullScreen: true) { DeadlineRecoveryStage($0, done: done) }
        await MainActor.run { stage.start() }
        _ = await done.wait(timeout: 20)
        try await Task.sleep(nanoseconds: 200_000_000)
        await stage.stop()
        let (report, device, paths) = await MainActor.run { (stage.report(), stage.device, stage.paths) }
        await context.clearStage()
        return Self.judge(report, device: device, paths: paths)
    }

    static func judge(_ report: DeadlineRecoveryReport, device: MTLDevice?, paths: CommandPaths) -> Outcome {
        let presentP99 = Stats.percentile(report.activePresentMs, 0.99)
        let presentMax = report.activePresentMs.max() ?? 0
        let recoveryP99 = Stats.percentile(report.recoveryMs, 0.99)
        let fps1Pct = Stats.onePercentLowFPS(intervalsMs: report.activePresentMs)
        let hitches = report.activePresentMs.filter { $0 > HitchTheory.hitchThresholdMs }.count
        let probeMax = report.probePresentMs.max() ?? 0
        let probeHitches = report.probePresentMs.filter { $0 > HitchTheory.hitchThresholdMs }.count

        var metrics = Metrics()
        metrics.set("injections", report.injections)
        metrics.set("overrun_p50_ms", Stats.percentile(report.overrunMs, 0.5), digits: 2)
        metrics.set("overrun_max_ms", report.overrunMs.max() ?? 0, digits: 2)
        metrics.set("single_miss_count", report.singleMissCount)
        metrics.set("zero_miss_count", report.zeroMissCount)
        metrics.set("cascade_events", report.cascadeEvents)
        metrics.set("cascade_frames_max", report.cascadeFramesMax)
        HitchTheory.recordDistribution(&metrics, prefix: "recovery_", values: report.recoveryMs)
        metrics.set("frames", report.activePresentMs.count)
        metrics.set("p50_ms", Stats.percentile(report.activePresentMs, 0.5), digits: 2)
        metrics.set("p99_ms", presentP99, digits: 2)
        metrics.set("max_ms", presentMax, digits: 2)
        metrics.set("fps_1pct", fps1Pct, digits: 1)
        metrics.set("hitches", hitches)
        metrics.set("present_p99_ms", presentP99, digits: 2)
        metrics.set("present_max_ms", presentMax, digits: 2)
        metrics.set("present_hist", report.activePresentHist)
        metrics.set("base_present_max_ms", report.basePresentMs.max() ?? 0, digits: 2)
        metrics.set("link_p99_ms", Stats.percentile(report.activeLinkMs, 0.99), digits: 2)
        metrics.set("link_max_ms", report.activeLinkMs.max() ?? 0, digits: 2)
        metrics.set("drawable_wait_p99_ms", Stats.percentile(report.drawableWaitMs, 0.99), digits: 2)
        metrics.set("drawable_wait_max_ms", report.drawableWaitMs.max() ?? 0, digits: 2)
        metrics.set("nil_drawables", report.nilDrawables)
        metrics.set("probe_p99_ms", Stats.percentile(report.probePresentMs, 0.99), digits: 2)
        metrics.set("probe_max_ms", probeMax, digits: 2)
        metrics.set("probe_hitches", probeHitches)

        var checks: [(String, Bool)] = [
            ("baseline captured >= 40 frames (\(report.basePresentMs.count))", report.basePresentMs.count >= 40),
            (
                "all \(Self.injectionCount) overruns injected (\(report.injections))",
                report.injections == Self.injectionCount
            ),
            ("captured >= 200 active frames (\(report.activePresentMs.count))", report.activePresentMs.count >= 200),
            ("zero nil drawables (\(report.nilDrawables))", report.nilDrawables == 0),
            ("cascade frames max <= 1 (\(report.cascadeFramesMax))", report.cascadeFramesMax <= 1),
            ("recovery p99 < 75 ms (\(String(format: "%.1f", recoveryP99)) ms)", recoveryP99 < 75),
            ("present max < 85 ms (\(String(format: "%.1f", presentMax)) ms)", presentMax < 85),
        ]
        if report.probePresentMs.count >= 100 {
            checks.append(("corner probe max < 75 ms (\(String(format: "%.1f", probeMax)) ms)", probeMax < 75))
        }
        return .judged(checks, metrics).onRawPath(paths, device: device)
    }
}

struct DeadlineRecoveryReport {
    let injections: Int
    let overrunMs: [Double]
    let singleMissCount: Int
    let zeroMissCount: Int
    let cascadeEvents: Int
    let cascadeFramesMax: Int
    let recoveryMs: [Double]
    let basePresentMs: [Double]
    let activePresentMs: [Double]
    let activePresentHist: String
    let activeLinkMs: [Double]
    let drawableWaitMs: [Double]
    let nilDrawables: Int
    let probePresentMs: [Double]
}

private final class PresentedFrameStore: @unchecked Sendable {
    struct Entry {
        let index: Int
        let committed: Double
        var presented: Double
    }

    private let lock = NSLock()
    private var entries: [Entry] = []

    func append(index: Int, committed: Double) -> Int {
        lock.withLock {
            let slot = entries.count
            entries.append(Entry(index: index, committed: committed, presented: 0))
            return slot
        }
    }

    func setPresented(slot: Int, time: Double) {
        lock.withLock {
            if slot < entries.count { entries[slot].presented = time }
        }
    }

    func snapshot() -> [Entry] {
        lock.withLock { entries }
    }
}

private struct OverrunInjection {
    let frameIndex: Int
    let overrunMs: Double
}

@MainActor
private final class DeadlineRecoveryStage: NSObject {
    static let warmupFrames = 20
    static let baselineFrames = 60
    static let injectionCount = HitchTheoryDeadlineRecoveryTest.injectionCount
    static let injectionStride = 24
    static let tailFrames = 24
    static let overrunTargetsMs = [18.5, 19.5, 20.5, 21.5]
    static let lateIntervalThresholdMs = 22.0

    private static var spinSink: UInt64 = 0

    let device: MTLDevice?
    let paths = CommandPaths()

    private let metalLayer = CAMetalLayer()
    private let queue: MTLCommandQueue?
    private let accentBar: UIView
    private let statusLabel: UILabel
    private let probe: FrameProbe
    private let done: Waiter<Bool>
    private let frameStore = PresentedFrameStore()
    private var link: CADisplayLink?
    private var frame = 0
    private var activeStartTime = 0.0
    private var activeEndTime = 0.0
    private var activeLinkTimes: [Double] = []
    private var drawableWaitMs: [Double] = []
    private var nilDrawables = 0
    private var injections: [OverrunInjection] = []

    private static var baselineEndFrame: Int { warmupFrames + baselineFrames }
    private static var totalFrames: Int {
        baselineEndFrame + injectionCount * injectionStride + tailFrames
    }

    init(_ stage: UIView, done: Waiter<Bool>) {
        let screen = HitchTheory.screenBounds(for: stage)
        let scene = UIApplication.shared.connectedScenes.compactMap { $0 as? UIWindowScene }.first
        let screenScale = stage.window?.windowScene?.screen.scale
            ?? scene?.screen.scale ?? stage.traitCollection.displayScale
        let mtlDevice = MTLCreateSystemDefaultDevice()
        device = mtlDevice
        queue = mtlDevice?.makeCommandQueue()
        self.done = done

        metalLayer.device = mtlDevice
        metalLayer.pixelFormat = .bgra8Unorm
        metalLayer.framebufferOnly = true
        metalLayer.maximumDrawableCount = 3
        metalLayer.frame = screen
        metalLayer.contentsScale = screenScale
        stage.layer.addSublayer(metalLayer)

        accentBar = UIView(frame: CGRect(x: 32, y: screen.height * 0.5 - 24, width: 120, height: 48))
        accentBar.backgroundColor = .systemTeal
        accentBar.layer.cornerRadius = 12
        stage.addSubview(accentBar)

        statusLabel = UILabel(frame: CGRect(x: 32, y: 48, width: screen.width - 120, height: 32))
        statusLabel.font = .monospacedDigitSystemFont(ofSize: 18, weight: .semibold)
        statusLabel.textColor = .white
        stage.addSubview(statusLabel)

        probe = FrameProbe(frame: CGRect(x: screen.width - 58, y: 10, width: 48, height: 48))
        stage.layer.addSublayer(probe.layer)
        super.init()
    }

    func start() {
        probe.start()
        link = HitchTheory.makeDisplayLink(target: self, selector: #selector(tick))
    }

    func stop() async {
        link?.invalidate()
        link = nil
        await probe.stop()
    }

    func report() -> DeadlineRecoveryReport {
        let entries = frameStore.snapshot().filter { $0.presented > 0 }.sorted { $0.presented < $1.presented }
        let baseEntries = entries.filter { $0.index >= Self.warmupFrames && $0.index < Self.baselineEndFrame }
        let activeEntries = entries.filter { $0.index >= Self.baselineEndFrame }
        let basePresentMs = HitchTheory.intervalsMs(from: baseEntries.map(\.presented))
        let activePacing = Pacing(times: activeEntries.map(\.presented), period: HitchTheory.period)
        let probeWindow = activeStartTime > 0 && activeEndTime > activeStartTime
            ? HitchTheory.intervalsMs(from: probe.presented(from: activeStartTime, to: activeEndTime))
            : []
        let analysis = Self.analyzeInjections(injections, entries: entries)

        return DeadlineRecoveryReport(
            injections: injections.count,
            overrunMs: injections.map(\.overrunMs),
            singleMissCount: analysis.singleMiss,
            zeroMissCount: analysis.zeroMiss,
            cascadeEvents: analysis.cascadeEvents,
            cascadeFramesMax: analysis.cascadeMax,
            recoveryMs: analysis.recoveryMs,
            basePresentMs: basePresentMs,
            activePresentMs: activePacing.intervals,
            activePresentHist: activePacing.histogramText,
            activeLinkMs: HitchTheory.intervalsMs(from: activeLinkTimes),
            drawableWaitMs: drawableWaitMs,
            nilDrawables: nilDrawables,
            probePresentMs: probeWindow
        )
    }

    private struct InjectionAnalysis {
        let singleMiss: Int
        let zeroMiss: Int
        let cascadeEvents: Int
        let cascadeMax: Int
        let recoveryMs: [Double]
    }

    private static func analyzeInjections(
        _ injections: [OverrunInjection], entries: [PresentedFrameStore.Entry]
    ) -> InjectionAnalysis {
        var singleMiss = 0, zeroMiss = 0, cascadeEvents = 0, cascadeMax = 0
        var recoveryMs: [Double] = []
        for injection in injections {
            let anchor = entries.last { $0.index < injection.frameIndex }
            let post = entries.filter { $0.index >= injection.frameIndex && $0.index < injection.frameIndex + 12 }
            guard let anchor, !post.isEmpty else { continue }
            let times = [anchor.presented] + post.map(\.presented)
            let dts = zip(times.dropFirst(), times).map { ($0 - $1) * 1000 }
            let lateIndices = dts.enumerated().filter { $0.element > lateIntervalThresholdMs }.map(\.offset)
            let dropped = Stats.droppedFrames(intervals: dts, period: HitchTheory.period * 1000)

            if lateIndices.isEmpty && dropped == 0 {
                zeroMiss += 1
                recoveryMs.append(dts.first ?? 16.67)
            } else if dropped <= 1 && lateIndices.count == 1 {
                singleMiss += 1
                recoveryMs.append(dts[lateIndices[0]])
            } else {
                cascadeEvents += 1
                let extra = max(max(0, dropped - 1), max(0, lateIndices.count - 1))
                cascadeMax = max(cascadeMax, extra)
                if let first = lateIndices.first, let last = lateIndices.last {
                    recoveryMs.append(dts[first ... last].reduce(0, +))
                }
            }
        }
        return InjectionAnalysis(
            singleMiss: singleMiss,
            zeroMiss: zeroMiss,
            cascadeEvents: cascadeEvents,
            cascadeMax: cascadeMax,
            recoveryMs: recoveryMs
        )
    }

    @objc private func tick(_ link: CADisplayLink) {
        let index = frame
        frame += 1
        let now = CACurrentMediaTime()
        if index == Self.baselineEndFrame { activeStartTime = now }
        if index >= Self.baselineEndFrame { activeLinkTimes.append(now) }

        let phase = CGFloat(index % 120) / 120.0
        accentBar.transform = CGAffineTransform(translationX: phase * 320, y: sin(phase * .pi * 2) * 30)
        statusLabel.text = "Deadline recovery frame \(index)"

        let injectionSlot = injectionNumber(for: index)
        let holdDrawable = (injectionSlot ?? 0) % 2 == 1
        if let slot = injectionSlot, !holdDrawable {
            let actual = Self.busySpin(milliseconds: Self.overrunTargetsMs[slot % Self.overrunTargetsMs.count])
            injections.append(OverrunInjection(frameIndex: index, overrunMs: actual))
        }

        presentFrame(index: index, injectionSlot: holdDrawable ? injectionSlot : nil)

        if frame >= Self.totalFrames {
            activeEndTime = CACurrentMediaTime()
            link.invalidate()
            self.link = nil
            done.resume(true)
        }
    }

    private func injectionNumber(for index: Int) -> Int? {
        guard index >= Self.baselineEndFrame else { return nil }
        let offset = index - Self.baselineEndFrame
        guard offset % Self.injectionStride == 0 else { return nil }
        let slot = offset / Self.injectionStride
        return slot < Self.injectionCount ? slot : nil
    }

    private func presentFrame(index: Int, injectionSlot: Int?) {
        guard let queue else { return }
        let tDrawable = CACurrentMediaTime()
        guard let drawable = metalLayer.nextDrawable() else {
            if index >= Self.baselineEndFrame { nilDrawables += 1 }
            return
        }
        let waitMs = (CACurrentMediaTime() - tDrawable) * 1000
        if index >= Self.baselineEndFrame { drawableWaitMs.append(waitMs) }

        if let slot = injectionSlot {
            let actual = Self.busySpin(milliseconds: Self.overrunTargetsMs[slot % Self.overrunTargetsMs.count])
            injections.append(OverrunInjection(frameIndex: index, overrunMs: actual))
        }

        guard let commands = queue.makeCommandBuffer() else { return }
        let pass = MTLRenderPassDescriptor()
        let shade = Double(index % 60) / 60.0
        pass.colorAttachments[0].texture = drawable.texture
        pass.colorAttachments[0].loadAction = .clear
        pass.colorAttachments[0].clearColor = MTLClearColor(red: 0.1 + shade * 0.2, green: 0.15, blue: 0.35, alpha: 1)
        pass.colorAttachments[0].storeAction = .store
        commands.makeRenderCommandEncoder(descriptor: pass)?.endEncoding()

        let store = frameStore
        let slot = store.append(index: index, committed: CACurrentMediaTime())
        drawable.addPresentedHandler { store.setPresented(slot: slot, time: $0.presentedTime) }
        paths.watch(commands)
        commands.present(drawable)
        commands.commit()
    }

    private static func busySpin(milliseconds: Double) -> Double {
        let start = CACurrentMediaTime()
        let end = start + milliseconds / 1000.0
        var mix: UInt64 = 0x9E37_79B9_7F4A_7C15
        while CACurrentMediaTime() < end {
            for _ in 0 ..< 512 { mix = mix &* 6_364_136_223_846_793_005 &+ 1_442_695_040_888_963_407 }
        }
        spinSink ^= mix
        return (CACurrentMediaTime() - start) * 1000
    }
}
