import Darwin
import Foundation
import HWTestCommon
import HWTestCore
import HWTestGPU
import HWTestKit
import HWTestShared
import Metal
import QuartzCore
import SwitchSchedProbe
import UIKit

struct OSPulseTest: HWTest {
    let id = "system.os_pulse"
    let name = "Whole-OS stall and 4 ms timer wakeup jitter: idle vs active GPU + storage + UI"
    let subsystem = Subsystem.system
    var timeout: TimeInterval { 30 }

    static let idleSeconds = 2.0
    static let loadSeconds = 3.0
    static let timerPeriodUs = 4_000.0
    static let heartbeatPeriodUs = 1_000.0
    static let stallOverlapUs = 5_000.0

    func run(_ context: TestContext) async throws -> Outcome {
        await context.clearStage()
        try await Task.sleep(nanoseconds: 200_000_000)

        let idle = await Self.measureWindow(seconds: Self.idleSeconds)

        let ioURL = Disk.file("os_pulse_io.bin")
        defer { try? FileManager.default.removeItem(at: ioURL) }
        try Disk.prepareFile(ioURL, size: 4 << 20, seed: 19)

        let scene = await context.onStage(fullScreen: true) { stage -> ProbedLinkDriver in
            let screen = stage.screenBounds
            let stripes = BackdropStripes(frame: screen.insetBy(dx: -64, dy: 0))
            stage.addSubview(stripes)
            let blur = UIVisualEffectView(effect: UIVisualEffect.glassOrBlur())
            blur.frame = screen.insetBy(dx: 48, dy: 48)
            blur.layer.cornerRadius = 24
            blur.clipsToBounds = true
            stage.addSubview(blur)
            return ProbedLinkDriver(stage: stage) { _, frame in
                stripes.transform = CGAffineTransform(translationX: CGFloat(frame % 32) * 2 - 32, y: 0)
            }
        }
        await MainActor.run { scene.start() }
        try await Task.sleep(nanoseconds: 200_000_000)

        let loadController = PulseLoadController(ioURL: ioURL)
        loadController.start()
        let loadStart = CACurrentMediaTime()
        let load = await Self.measureWindow(seconds: Self.loadSeconds)
        let loadEnd = CACurrentMediaTime()
        let loadCounts = await loadController.stop()

        try await Task.sleep(nanoseconds: 100_000_000)
        await scene.stop()
        let uiIntervals = await MainActor.run { scene.presentIntervals(from: loadStart, to: loadEnd) }
        await context.clearStage()

        return Self.judge(idle: idle, load: load, uiIntervals: uiIntervals, counts: loadCounts)
    }

    static func measureWindow(seconds: Double) async -> PulseWindow {
        await withCheckedContinuation { continuation in
            let startTicks = mach_absolute_time()
            let endTicks = startTicks + SchedProbe.ticks(microseconds: seconds * 1e6)
            let collector = PulseCollector()
            let group = DispatchGroup()
            let heartbeatThreads = min(2, max(1, ProcessInfo.processInfo.activeProcessorCount))

            SchedProbe.start(.userInteractive, group) {
                let period = SchedProbe.ticks(microseconds: Self.timerPeriodUs)
                let rt = switch_sched_make_realtime(period, period / 10, period / 2)
                var lateUs: [Double] = []
                var stalls: [(UInt64, UInt64)] = []
                lateUs.reserveCapacity(Int(seconds * 260))
                var deadline = mach_absolute_time() + period
                while deadline < endTicks {
                    mach_wait_until(deadline)
                    let now = mach_absolute_time()
                    let deltaUs = now > deadline ? SchedProbe.microseconds(now - deadline) : 0
                    lateUs.append(deltaUs)
                    if deltaUs > Self.stallOverlapUs { stalls.append((deadline, now)) }
                    deadline = now + period
                }
                collector.setTimer(realtime: rt, lateUs: lateUs, stalls: stalls)
            }

            for index in 0 ..< heartbeatThreads {
                SchedProbe.start(.userInteractive, group) {
                    let period = SchedProbe.ticks(microseconds: Self.heartbeatPeriodUs)
                    if index > 0 { mach_wait_until(mach_absolute_time() + period / 2) }
                    var gapsUs: [Double] = []
                    var stalls: [(UInt64, UInt64)] = []
                    gapsUs.reserveCapacity(Int(seconds * 1050))
                    var last = mach_absolute_time()
                    var mix: UInt64 = UInt64(index + 1) &* 0x9E37_79B9_7F4A_7C15
                    while last < endTicks {
                        for _ in 0 ..< 128 { mix = mix &* 6_364_136_223_846_793_005 &+ 1 }
                        mach_wait_until(last + period)
                        let now = mach_absolute_time()
                        let gapUs = now > last ? SchedProbe.microseconds(now - last) : 0
                        gapsUs.append(gapUs)
                        if gapUs > Self.stallOverlapUs { stalls.append((last, now)) }
                        last = now
                    }
                    collector.addHeartbeat(gapsUs: gapsUs, stalls: stalls, sink: mix)
                }
            }

            group.notify(queue: DispatchQueue.global(qos: .userInitiated)) {
                continuation.resume(returning: collector.finish())
            }
        }
    }

    static func judge(
        idle: PulseWindow, load: PulseWindow, uiIntervals: [Double], counts: (gpu: Int, io: Int)
    ) -> Outcome {
        let realtime = idle.realtime && load.realtime
        var metrics = Metrics()
        metrics.set("realtime", realtime)
        Self.recordWindow(&metrics, prefix: "idle_", window: idle)
        Self.recordWindow(&metrics, prefix: "load_", window: load)
        metrics.set("load_coincident_stalls", load.coincidentStalls)
        metrics.set("load_ui_p99_ms", Stats.percentile(uiIntervals, 0.99), digits: 2)
        metrics.set("load_ui_max_ms", uiIntervals.max() ?? 0, digits: 2)
        metrics.set("load_gpu_ops", counts.gpu)
        metrics.set("load_io_ops", counts.io)

        let idleTimerP99 = Stats.percentile(idle.timerLateUs, 0.99)
        let idleTimerMax = idle.timerLateUs.max() ?? 0
        let idleSchedMaxMs = (idle.heartbeatGapsUs.max() ?? 0) / 1000
        let loadTimerP99 = Stats.percentile(load.timerLateUs, 0.99)
        let loadTimerMax = load.timerLateUs.max() ?? 0
        let loadSchedMaxMs = (load.heartbeatGapsUs.max() ?? 0) / 1000

        return .judged(
            [
                ("timer probe ran as realtime", realtime),
                ("active GPU and storage load ran", counts.gpu > 0 && counts.io > 0),
                ("idle 4 ms timer p99 < 2000 us (\(Int(idleTimerP99)) us)", idleTimerP99 < 2_000),
                ("idle 4 ms timer max < 10000 us (\(Int(idleTimerMax)) us)", idleTimerMax < 10_000),
                ("idle heartbeat max < 20 ms (\(String(format: "%.1f", idleSchedMaxMs)) ms)", idleSchedMaxMs < 20),
                ("load 4 ms timer p99 < 4000 us (\(Int(loadTimerP99)) us)", loadTimerP99 < 4_000),
                ("load 4 ms timer max < 25000 us (\(Int(loadTimerMax)) us)", loadTimerMax < 25_000),
                ("load heartbeat max < 50 ms (\(String(format: "%.1f", loadSchedMaxMs)) ms)", loadSchedMaxMs < 50),
                ("zero whole-OS coincident stalls > 5 ms (\(load.coincidentStalls))", load.coincidentStalls == 0),
            ],
            metrics
        )
    }

    static func recordWindow(_ metrics: inout Metrics, prefix: String, window: PulseWindow) {
        metrics.set(prefix + "timer4_p50_us", Stats.percentile(window.timerLateUs, 0.5), digits: 0)
        metrics.set(prefix + "timer4_p99_us", Stats.percentile(window.timerLateUs, 0.99), digits: 0)
        metrics.set(prefix + "timer4_max_us", window.timerLateUs.max() ?? 0, digits: 0)
        metrics.set(prefix + "timer4_late_gt2ms", window.timerLateUs.filter { $0 > 2_000 }.count)
        metrics.set(prefix + "sched_p99_us", Stats.percentile(window.heartbeatGapsUs, 0.99), digits: 0)
        metrics.set(prefix + "sched_max_ms", (window.heartbeatGapsUs.max() ?? 0) / 1000, digits: 2)
    }
}

struct PulseWindow {
    let realtime: Bool
    let timerLateUs: [Double]
    let heartbeatGapsUs: [Double]
    let coincidentStalls: Int
}

private final class PulseCollector: @unchecked Sendable {
    private let lock = NSLock()
    private var realtime = false
    private var timerLateUs: [Double] = []
    private var timerStalls: [(UInt64, UInt64)] = []
    private var heartbeatGapsUs: [Double] = []
    private var heartbeatStalls: [(UInt64, UInt64)] = []
    private var sink: UInt64 = 0

    func setTimer(realtime: Bool, lateUs: [Double], stalls: [(UInt64, UInt64)]) {
        lock.lock()
        self.realtime = realtime
        timerLateUs = lateUs
        timerStalls = stalls
        lock.unlock()
    }

    func addHeartbeat(gapsUs: [Double], stalls: [(UInt64, UInt64)], sink value: UInt64) {
        lock.lock()
        heartbeatGapsUs += gapsUs
        heartbeatStalls += stalls
        sink ^= value
        lock.unlock()
    }

    func finish() -> PulseWindow {
        lock.lock()
        defer { lock.unlock() }
        let coincident = timerStalls.filter { t in
            heartbeatStalls.contains { h in t.0 < h.1 && h.0 < t.1 }
        }.count
        return PulseWindow(
            realtime: realtime, timerLateUs: timerLateUs,
            heartbeatGapsUs: heartbeatGapsUs, coincidentStalls: coincident
        )
    }
}

private final class PulseLoadController: @unchecked Sendable {
    private let lock = NSLock()
    private let ioURL: URL
    private let group = DispatchGroup()
    private var running = false
    private var gpuOps = 0
    private var ioOps = 0

    init(ioURL: URL) {
        self.ioURL = ioURL
    }

    func start() {
        lock.lock()
        running = true
        lock.unlock()

        SchedProbe.start(.utility, group) { [self] in runGPULoad() }
        SchedProbe.start(.utility, group) { [self] in runStorageLoad() }
    }

    func stop() async -> (gpu: Int, io: Int) {
        signalStop()
        return await withCheckedContinuation { continuation in
            group.notify(queue: DispatchQueue.global(qos: .userInitiated)) { [self] in
                continuation.resume(returning: readCounts())
            }
        }
    }

    private func signalStop() {
        lock.lock()
        running = false
        lock.unlock()
    }

    private func readCounts() -> (gpu: Int, io: Int) {
        lock.lock()
        defer { lock.unlock() }
        return (gpuOps, ioOps)
    }

    private func isRunning() -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return running
    }

    private func runGPULoad() {
        guard let gpu = try? GPU.make(),
              let target = try? gpu.texture(.bgra8Unorm, 512, 512),
              let pipeline = try? gpu.render(fragment: "solid_fragment", format: .bgra8Unorm)
        else { return }
        var ops = 0
        while isRunning() {
            guard let commands = gpu.queue.makeCommandBuffer() else { break }
            let pass = GPU.pass(target, clear: MTLClearColor(red: 0.2, green: 0.4, blue: 0.6, alpha: 1))
            if let enc = commands.makeRenderCommandEncoder(descriptor: pass) {
                enc.setRenderPipelineState(pipeline)
                for i in 0 ..< 4 {
                    GPU.draw(enc, corners: GPU.fullScreen, color: SIMD4(Float(i) * 0.2, 0.5, 0.8, 1))
                }
                enc.endEncoding()
            }
            commands.commit()
            commands.waitUntilCompleted()
            ops += 1
            usleep(4_000)
        }
        lock.lock()
        gpuOps = ops
        lock.unlock()
    }

    private func runStorageLoad() {
        guard let fd = try? Disk.open(ioURL, write: false) else { return }
        defer { close(fd) }
        let writeFD = Darwin.open(ioURL.path, O_RDWR, 0o644)
        defer { if writeFD >= 0 { close(writeFD) } }
        if writeFD >= 0 { _ = fcntl(writeFD, F_NOCACHE, 1) }

        var raw: UnsafeMutableRawPointer?
        guard posix_memalign(&raw, Int(getpagesize()), 4096) == 0, let buf = raw else { return }
        defer { free(buf) }
        let writeBlock = Disk.block(32 << 10, seed: 55)
        var rng = SystemRandomNumberGenerator()
        var ops = 0
        while isRunning() {
            let offset = off_t(Int.random(in: 0 ..< 1024, using: &rng) * 4096)
            if pread(fd, buf, 4096, offset) > 0 { ops += 1 }
            if ops % 16 == 0, writeFD >= 0 {
                let writeOffset = off_t((ops % 64) * (32 << 10))
                _ = writeBlock.withUnsafeBytes { pwrite(writeFD, $0.baseAddress, 32 << 10, writeOffset) }
                _ = fsync(writeFD)
            }
        }
        lock.lock()
        ioOps = ops
        lock.unlock()
    }
}
