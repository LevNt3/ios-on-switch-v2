import Foundation
import HWTestCore
import HWTestKit
import HWTestShared
import QuartzCore
import UIKit

struct TouchScrollABTest: HWTest {
    let id = "ui.touch_scroll_ab"
    let name = "Programmatic vs finger-touch scroll A/B pacing"
    let subsystem = Subsystem.compositor
    let interactive = true
    var timeout: TimeInterval { 90 }

    static let durationSeconds = 4.0
    static let hitchThresholdMs = 25.0

    func run(_ context: TestContext) async throws -> Outcome {
        let stage = await context.onStage(fullScreen: true) { TouchScrollStage($0) }
        await MainActor.run { stage.startProgrammatic() }
        try await Task.sleep(nanoseconds: 300_000_000)

        let progStart = CACurrentMediaTime()
        try await Task.sleep(nanoseconds: UInt64(Self.durationSeconds * 1e9))
        let progEnd = CACurrentMediaTime()
        try await Task.sleep(nanoseconds: 150_000_000)
        let progIntervals = await MainActor.run { stage.stopProgrammatic(from: progStart, to: progEnd) }

        var metrics = Metrics()
        let progHitches = Self.recordPhase(&metrics, prefix: "prog_", intervals: progIntervals)

        let touchResult: TouchWindowResult? = await context.interact(
            "Continuously drag and scroll the list up and down for 4 seconds", timeout: 45
        ) { waiter in
            stage.startTouchPhase(duration: Self.durationSeconds, waiter: waiter)
        }
        try await Task.sleep(nanoseconds: 150_000_000)
        await stage.stop()
        await context.clearStage()

        guard let touch = touchResult else {
            return .skip("no touch scroll (skipped or timed out)", metrics)
        }
        let touchIntervals = await MainActor.run { stage.presentedIntervals(from: touch.start, to: touch.end) }
        let touchHitches = Self.recordPhase(&metrics, prefix: "touch_", intervals: touchIntervals)
        metrics.set("touch_events", touch.events)
        metrics.set("touch_gap_max_ms", touch.maxGapMs, digits: 2)

        let touchP99 = Stats.percentile(touchIntervals, 0.99)
        let touchMax = touchIntervals.max() ?? 0
        let touch1Pct = Stats.onePercentLowFPS(intervalsMs: touchIntervals)
        let hitchLimit = max(progHitches + 12, progHitches * 3 + 6)
        return .judged(
            [
                ("programmatic baseline captured >= 160 frames (\(progIntervals.count))", progIntervals.count >= 160),
                ("touch phase captured >= 160 frames (\(touchIntervals.count))", touchIntervals.count >= 160),
                ("touch drag delivered >= 30 events (\(touch.events))", touch.events >= 30),
                ("touch p99 < 50 ms (\(String(format: "%.1f", touchP99)) ms)", touchP99 < 50),
                ("touch max < 150 ms (\(String(format: "%.1f", touchMax)) ms)", touchMax < 150),
                ("touch 1%-low fps >= 20 (\(String(format: "%.1f", touch1Pct)))", touch1Pct >= 20),
                ("touch hitches (\(touchHitches)) within A/B bound (\(hitchLimit))", touchHitches <= hitchLimit),
            ],
            metrics
        )
    }

    static func recordPhase(_ metrics: inout Metrics, prefix: String, intervals: [Double]) -> Int {
        let hitches = intervals.filter { $0 > hitchThresholdMs }.count
        metrics.set(prefix + "frames", intervals.count)
        metrics.set(prefix + "p50_ms", Stats.percentile(intervals, 0.5), digits: 2)
        metrics.set(prefix + "p99_ms", Stats.percentile(intervals, 0.99), digits: 2)
        metrics.set(prefix + "max_ms", intervals.max() ?? 0, digits: 2)
        metrics.set(prefix + "fps_1pct", Stats.onePercentLowFPS(intervalsMs: intervals), digits: 1)
        metrics.set(prefix + "hitches", hitches)
        return hitches
    }
}

private struct TouchWindowResult {
    let start: Double
    let end: Double
    let events: Int
    let maxGapMs: Double
}

private final class TouchScrollObserver: UIGestureRecognizer, UIGestureRecognizerDelegate {
    var onTouch: ((Double, Bool) -> Void)?

    init() {
        super.init(target: nil, action: nil)
        cancelsTouchesInView = false
        delaysTouchesBegan = false
        delaysTouchesEnded = false
        delegate = self
    }

    override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent) {
        super.touchesBegan(touches, with: event)
        onTouch?(CACurrentMediaTime(), true)
    }

    override func touchesMoved(_ touches: Set<UITouch>, with event: UIEvent) {
        super.touchesMoved(touches, with: event)
        guard let touch = touches.first else { return }
        let coalesced = event.coalescedTouches(for: touch) ?? [touch]
        for sample in coalesced { onTouch?(sample.timestamp, false) }
    }

    func gestureRecognizer(
        _ gestureRecognizer: UIGestureRecognizer,
        shouldRecognizeSimultaneouslyWith otherGestureRecognizer: UIGestureRecognizer
    ) -> Bool {
        true
    }
}

@MainActor
private final class TouchScrollStage: NSObject {
    private let table: UITableView
    private let probe: FrameProbe
    private let observer = TouchScrollObserver()
    private var link: CADisplayLink?
    private var programmatic = false
    private var frame = 0
    private var touchStart: Double = 0
    private var touchDuration: Double = 0
    private var lastTouchTimestamp: Double = 0
    private var touchEvents = 0
    private var touchMaxGapMs = 0.0
    private var touchWaiter: Waiter<TouchWindowResult>?

    init(_ stage: UIView) {
        let scene = UIApplication.shared.connectedScenes.compactMap { $0 as? UIWindowScene }.first
        let screen = stage.window?.windowScene?.screen.bounds ?? scene?.screen.bounds ?? stage.bounds
        table = SettingsList.make(screen)
        table.contentInset = UIEdgeInsets(top: 0, left: 0, bottom: 120, right: 0)
        stage.addSubview(table)
        probe = FrameProbe(frame: CGRect(x: screen.width - 58, y: 10, width: 48, height: 48))
        stage.layer.addSublayer(probe.layer)
        super.init()
        observer.onTouch = { [weak self] timestamp, began in
            self?.recordTouch(timestamp: timestamp, began: began)
        }
        table.addGestureRecognizer(observer)
    }

    func startProgrammatic() {
        programmatic = true
        probe.start()
        startLink()
    }

    func stopProgrammatic(from start: Double, to end: Double) -> [Double] {
        programmatic = false
        table.setContentOffset(.zero, animated: false)
        return presentedIntervals(from: start, to: end)
    }

    func startTouchPhase(duration: Double, waiter: Waiter<TouchWindowResult>) {
        touchStart = 0
        touchDuration = duration
        lastTouchTimestamp = 0
        touchEvents = 0
        touchMaxGapMs = 0
        touchWaiter = waiter
        if link == nil { startLink() }
    }

    func stop() async {
        link?.invalidate()
        link = nil
        touchWaiter = nil
        observer.onTouch = nil
        await probe.stop()
    }

    func presentedIntervals(from start: Double, to end: Double) -> [Double] {
        let times = probe.presented(from: start, to: end).filter { $0 > 0 }.sorted()
        return zip(times.dropFirst(), times).map { ($0 - $1) * 1000 }
    }

    private func startLink() {
        let link = CADisplayLink(target: self, selector: #selector(tick))
        link.preferredFrameRateRange = CAFrameRateRange(minimum: 60, maximum: 60, preferred: 60)
        link.add(to: .main, forMode: .common)
        self.link = link
    }

    private func recordTouch(timestamp: Double, began: Bool) {
        guard touchWaiter != nil else { return }
        if began {
            lastTouchTimestamp = 0
            return
        }
        let now = CACurrentMediaTime()
        if touchStart == 0 { touchStart = now }
        if lastTouchTimestamp > 0 && timestamp > lastTouchTimestamp {
            touchMaxGapMs = max(touchMaxGapMs, (timestamp - lastTouchTimestamp) * 1000)
        }
        lastTouchTimestamp = timestamp
        touchEvents += 1
    }

    @objc private func tick(_ link: CADisplayLink) {
        frame += 1
        if programmatic {
            let maxY = max(200, table.contentSize.height - table.bounds.height)
            let wave = (1 - cos(CGFloat(frame) / 60 * .pi)) * 0.5
            table.contentOffset = CGPoint(x: 0, y: wave * maxY)
            return
        }
        guard let waiter = touchWaiter, touchStart > 0 else { return }
        let now = CACurrentMediaTime()
        if now - touchStart >= touchDuration {
            touchWaiter = nil
            waiter.resume(
                TouchWindowResult(start: touchStart, end: now, events: touchEvents, maxGapMs: touchMaxGapMs)
            )
        }
    }
}
