import AVFoundation
import CommonCrypto
import CoreMotion
import Darwin
import Foundation
import HWTestCommon
import HWTestCore
import HWTestGPU
import HWTestKit
import HWTestScenes
import HWTestShared
import QuartzCore
import UIKit

/// End-to-end interactive deep sleep (SC7) verification.
/// Confirms hardware PSCI SYSTEM_SUSPEND actually ran (`sleeps` incremented, `asleep_ms > 0`, every sleep/wake
/// DAG step ran, zero SMMU swgroups lost, zero BPMP aborts, gauge sampled sleep current, `SwitchXUDC` dropped
/// out of `IdleSleepPreventers` while unplugged), then runs post-SC7 health checks across Display, GPU, Audio,
/// Storage, SOC_THERM, IMU, Crypto, and Battery.
struct DeepSleepTest: HWTest {
    let id = "power.sc7_sleep"
    let name = "Real SC7 deep sleep cycle and post-wake subsystem health"
    let subsystem = Subsystem.system
    let interactive = true

    var timeout: TimeInterval { 240 }

    static let socThermSysctl = "kern.switch_soctherm"

    func run(_ context: TestContext) async throws -> Outcome {
        try await KernelSysctl.withSuspendStatus { before in
            guard before.sc7Ready && before.blocker == "none" && before.socRtc else {
                var metrics = Metrics()
                metrics.set("sc7", before.sc7Ready ? 1 : 0)
                metrics.set("blocker", before.blocker)
                metrics.set("soc_rtc", before.socRtc ? 1 : 0)
                return .fail(
                    "SC7 not ready before sleep (blocker=\(before.blocker), soc_rtc=\(before.socRtc ? 1 : 0))",
                    metrics
                )
            }

            let observers = await MainActor.run { WakeObservers() }
            let active = await context.interact(
                "Unplug USB, press the power button to turn the screen off, wait 45 seconds for deep sleep (SC7), wake it and come back to this app",
                timeout: 180
            ) { (waiter: Waiter<CFTimeInterval>) in observers.watch(waiter) }
            await MainActor.run { observers.stop() }
            guard let active else { return .skip("did not leave and return to the app (or Skip)") }

            let done = Waiter<Bool>()
            let recorder = await context.onStage(fullScreen: true) { stage -> PacingRun in
                let recorder = PacingRun(seconds: 2, animate: { _ in }, done: done)
                recorder.probe.frame = UIScreen.main.bounds
                stage.layer.addSublayer(recorder.probe)
                return recorder
            }
            await MainActor.run { recorder.start() }
            _ = await done.wait(timeout: 10)
            try await Task.sleep(nanoseconds: 200_000_000)
            let (first, presented) = await MainActor.run { (recorder.firstPresented, recorder.presented) }
            await context.clearStage()
            let shown = Pacing(times: presented.sorted(), period: 1.0 / 60)

            let afterRead = KernelSysctl.string(KernelSysctl.suspendStatus)
            guard case .value(let afterLine) = afterRead, let after = PowerSuspendStatus.parse(afterLine) else {
                return .fail("could not read \(KernelSysctl.suspendStatus) after wake")
            }

            let (batteryState, batteryLevel) = await MainActor.run { () -> (UIDevice.BatteryState, Float) in
                UIDevice.current.isBatteryMonitoringEnabled = true
                return (UIDevice.current.batteryState, UIDevice.current.batteryLevel)
            }
            let onBattery = batteryState == .unplugged
            let badIdle = PowerPreventerAudit.unexpectedIdlePreventers(in: after.idlePreventers, onBattery: onBattery)

            let sleepsDelta = after.sleeps >= before.sleeps ? after.sleeps - before.sleeps : 0
            let abortsDelta = after.sc7Aborts >= before.sc7Aborts ? after.sc7Aborts - before.sc7Aborts : 0
            let missingSteps = PowerSleepStepAudit.missingSteps(in: after.steps)

            let gpu = try await GPUSceneTest(scene: Scenes.firstSurface).run(context)
            let audioResult = await Self.probeSilentAudio()
            let storageOk = Self.probeSyncedStorage()
            let socThermOk = Self.probeSocTherm()
            let imuResult = await Self.probeAccelerometer()
            let cryptoOk = Self.probeCrypto()

            var metrics = Metrics()
            metrics.set("sleeps_delta", Int(sleepsDelta))
            metrics.set("aborts_delta", Int(abortsDelta))
            metrics.set("asleep_ms", Int(after.asleepMs))
            metrics.set("reason", after.reason)
            metrics.set("wake_type", after.wakeType)
            metrics.set("sleep_ms", Int(after.sleepMs))
            metrics.set("wake_dev_ms", Int(after.wakeMs))
            metrics.set("gauge_ok", after.gaugeOk ? 1 : 0)
            metrics.set("avg_ma", after.avgMa)
            metrics.set("smmu_lost", after.smmuLost)
            metrics.set("steps_missing", missingSteps.count)
            metrics.set("wowl_armed", after.wowlArmed ? 1 : 0)
            metrics.set("wowl_resumes", Int(after.wowlResumes))
            metrics.set("wowl_fallbacks", Int(after.wowlFallbacks))
            metrics.set("on_battery", onBattery ? 1 : 0)
            metrics.set(
                "idle_preventers",
                after.idlePreventers.isEmpty ? "none" : after.idlePreventers.joined(separator: ",")
            )
            metrics.set("wake_ms", first > 0 ? (first - active) * 1000 : -1, digits: 1)
            metrics.merge(shown.metrics(prefix: "present_"))
            metrics.merge(gpu.metrics, prefix: "gpu_")
            metrics.set("audio_callbacks", audioResult.callbacks)
            metrics.set("storage_ok", storageOk ? 1 : 0)
            metrics.set("soctherm_ok", socThermOk ? 1 : 0)
            metrics.set("imu_samples", imuResult.count)
            metrics.set("imu_g", imuResult.gravityG, digits: 2)
            metrics.set("crypto_ok", cryptoOk ? 1 : 0)
            metrics.set("battery_level", Double(batteryLevel), digits: 2)

            return .judged(
                [
                    ("hardware SC7 entered (sleeps_delta >= 1)", sleepsDelta >= 1),
                    ("Tegra RTC measured time asleep (asleep_ms > 0)", after.asleepMs > 0),
                    ("a known PMC wake source woke the console", after.reason != "none" && after.reason != "unknown"),
                    ("no BPMP SC7 entry aborts", abortsDelta == 0),
                    ("no SMMU swgroups lost across SC7", after.smmuLost == 0),
                    (
                        "all SC7 sleep and wake steps ran (missing: \(missingSteps.joined(separator: ",")))",
                        missingSteps.isEmpty
                    ),
                    ("MAX17050 gauge sampled sleep current", after.gaugeOk),
                    (
                        "no unexpected IdleSleepPreventers after wake (\(badIdle.joined(separator: ",")))",
                        badIdle.isEmpty
                    ),
                    ("first frame shown within 500 ms of wake", first > 0 && first - active <= 0.5),
                    ("no display frames missed after wake", shown.frames > 0 && shown.missed == 0),
                    ("GPU firstSurface scene passed after SC7: \(gpu.detail)", gpu.verdict == .pass),
                    ("audio APE/codec rendered frames after SC7 (\(audioResult.detail))", audioResult.ok),
                    ("synced SD storage write/readback succeeded after SC7", storageOk),
                    ("SOC_THERM resumed with gpu_depth=0 after SC7", socThermOk),
                    ("IMU accelerometer streaming after SC7", imuResult.ok),
                    ("AES crypto round-trip passed after SC7", cryptoOk),
                    ("battery state readable after SC7", batteryState != .unknown),
                ], metrics
            )
        }
    }

    private final class AtomicCounter: @unchecked Sendable {
        private let lock = NSLock()
        private var count = 0
        func bump() {
            lock.lock()
            count += 1
            lock.unlock()
        }
        var value: Int {
            lock.lock()
            defer { lock.unlock() }
            return count
        }
    }

    private static func probeSilentAudio() async -> (ok: Bool, callbacks: Int, detail: String) {
        let session = AVAudioSession.sharedInstance()
        do {
            try session.setCategory(.playback, mode: .default)
            try session.setPreferredSampleRate(48_000)
            try session.setActive(true)
        } catch {
            return (false, 0, "session_activate:\(error.localizedDescription)")
        }
        defer {
            try? session.setActive(false, options: .notifyOthersOnDeactivation)
        }
        let rate = session.sampleRate > 0 ? session.sampleRate : 48_000
        guard let format = AVAudioFormat(standardFormatWithSampleRate: rate, channels: 2) else {
            return (false, 0, "bad_format")
        }
        let callbacks = AtomicCounter()
        let source = AVAudioSourceNode(format: format) { _, _, count, buffers in
            let list = UnsafeMutableAudioBufferListPointer(buffers)
            for buffer in list {
                if let ptr = buffer.mData {
                    memset(ptr, 0, Int(count) * MemoryLayout<Float>.size)
                }
            }
            callbacks.bump()
            return noErr
        }
        let engine = AVAudioEngine()
        engine.attach(source)
        engine.connect(source, to: engine.mainMixerNode, format: format)
        do {
            try engine.start()
            try await Task.sleep(nanoseconds: 350_000_000)
            engine.stop()
        } catch {
            engine.stop()
            return (false, callbacks.value, "engine_start:\(error.localizedDescription)")
        }
        let count = callbacks.value
        return (count >= 3, count, count >= 3 ? "ok" : "callbacks=\(count)")
    }

    private static func probeSyncedStorage() -> Bool {
        let url = FileManager.default.temporaryDirectory.appendingPathComponent("sc7-probe-\(UUID().uuidString).bin")
        defer { try? FileManager.default.removeItem(at: url) }
        let payload = Data((0 ..< 65_536).map { UInt8(truncatingIfNeeded: $0 &* 73 &+ 19) })
        let fd = open(url.path, O_CREAT | O_TRUNC | O_RDWR, 0o600)
        guard fd >= 0 else { return false }
        let written = payload.withUnsafeBytes { raw -> Int in
            guard let base = raw.baseAddress else { return -1 }
            return write(fd, base, payload.count)
        }
        let synced = written == payload.count && fcntl(fd, F_FULLFSYNC) == 0
        close(fd)
        guard synced, let readBack = try? Data(contentsOf: url) else { return false }
        return readBack == payload
    }

    private static func probeSocTherm() -> Bool {
        guard case .value(let line) = KernelSysctl.string(Self.socThermSysctl), line != "down" else {
            return false
        }
        let fields = KernelLine.fields(line)
        return fields["global"] == "on" && fields["gpu_depth"] == "0"
    }

    private final class AccelSink: @unchecked Sendable {
        private let lock = NSLock()
        private var samples: [Double] = []
        func add(_ g: Double) {
            lock.lock()
            samples.append(g)
            lock.unlock()
        }
        var snapshot: [Double] {
            lock.lock()
            defer { lock.unlock() }
            return samples
        }
    }

    private static func probeAccelerometer() async -> (ok: Bool, count: Int, gravityG: Double) {
        let manager = CMMotionManager()
        guard manager.isAccelerometerAvailable else { return (false, 0, 0) }
        let queue = OperationQueue()
        let sink = AccelSink()
        manager.accelerometerUpdateInterval = 0.01
        manager.startAccelerometerUpdates(to: queue) { data, _ in
            guard let a = data?.acceleration else { return }
            sink.add(sqrt(a.x * a.x + a.y * a.y + a.z * a.z))
        }
        try? await Task.sleep(nanoseconds: 350_000_000)
        manager.stopAccelerometerUpdates()
        let samples = sink.snapshot
        guard samples.count >= 5 else { return (false, samples.count, 0) }
        let mean = samples.reduce(0, +) / Double(samples.count)
        return (mean > 0.5 && mean < 1.5, samples.count, mean)
    }

    private static func probeCrypto() -> Bool {
        let input = Data((0 ..< 262_144).map { UInt8(truncatingIfNeeded: $0 &* 131 &+ 7) })
        let key = (0 ..< 16).map { UInt8($0 &* 11) }
        let iv = (0 ..< 16).map { UInt8($0 &* 5) }
        var enc = Data(count: input.count + kCCBlockSizeAES128)
        var encLen = 0
        let encCap = enc.count
        let s1 = enc.withUnsafeMutableBytes { out in
            input.withUnsafeBytes { inp in
                CCCrypt(
                    CCOperation(kCCEncrypt), CCAlgorithm(kCCAlgorithmAES), CCOptions(kCCOptionPKCS7Padding),
                    key, key.count, iv, inp.baseAddress, input.count, out.baseAddress, encCap, &encLen
                )
            }
        }
        guard s1 == kCCSuccess else { return false }
        var dec = Data(count: encLen + kCCBlockSizeAES128)
        var decLen = 0
        let decCap = dec.count
        let s2 = dec.withUnsafeMutableBytes { out in
            enc.withUnsafeBytes { inp in
                CCCrypt(
                    CCOperation(kCCDecrypt), CCAlgorithm(kCCAlgorithmAES), CCOptions(kCCOptionPKCS7Padding),
                    key, key.count, iv, inp.baseAddress, encLen, out.baseAddress, decCap, &decLen
                )
            }
        }
        return s2 == kCCSuccess && dec.prefix(decLen) == input
    }
}
