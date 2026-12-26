import Foundation
import HWTestCommon
import HWTestCore
import HWTestKit
import HWTestShared
import IOSurface
import QuartzCore
import UIKit

enum HitchTheoryTests {
    static let all: [any HWTest] = [
        HitchTheoryVMMadviseChurnTest(),
        HitchTheoryViewMaterialBurstTest(),
        HitchTheorySurfaceSizeChurnTest(),
        HitchTheoryStorageIOScrollTest(),
        HitchTheoryDeadlineRecoveryTest(),
    ]
}

enum HitchTheory {
    static let period = 1.0 / 60.0
    static let hitchThresholdMs = 25.0

    static var usesGlass: Bool {
        if #available(iOS 26.0, *) { return true }
        return false
    }

    static func materialEffect() -> UIVisualEffect {
        UIVisualEffect.glassOrBlur(blurStyle: .systemThinMaterial)
    }

    @MainActor
    static func screenBounds(for view: UIView) -> CGRect { view.screenBounds }

    @MainActor
    static func makeDisplayLink(target: Any, selector: Selector) -> CADisplayLink {
        CADisplayLink.make60Hz(target: target, selector: selector)
    }

    static func intervalsMs(from times: [Double]) -> [Double] { Stats.intervalsMs(from: times) }

    static func launchWorker(_ group: DispatchGroup, qos: QualityOfService, _ body: @escaping () -> Void) {
        group.enter()
        let thread = Thread {
            body()
            group.leave()
        }
        thread.qualityOfService = qos
        thread.start()
    }

    static func recordDistribution(_ metrics: inout Metrics, prefix: String, values: [Double]) {
        metrics.setDistribution(prefix, values: values)
    }

    static func runScrollSession<Setup, Result>(
        _ context: TestContext,
        layout: HitchTheoryScrollStage.Layout,
        baselineSeconds: Double = 1.5,
        setup: @escaping @MainActor @Sendable (UIView, HitchTheoryScrollStage) -> Setup,
        workload: (HitchTheoryScrollStage, Setup) async throws -> Result
    ) async throws -> (base: HitchTheoryWindow, active: HitchTheoryWindow, result: Result, state: Setup) {
        let (stage, state) = await context.onStage(fullScreen: true) { view -> (HitchTheoryScrollStage, Setup) in
            let scroll = HitchTheoryScrollStage(view, layout: layout)
            return (scroll, setup(view, scroll))
        }
        await MainActor.run { stage.start() }
        try await Task.sleep(nanoseconds: 300_000_000)

        let baseStart = CACurrentMediaTime()
        try await Task.sleep(nanoseconds: UInt64(baselineSeconds * 1e9))
        let baseEnd = CACurrentMediaTime()

        let activeStart = CACurrentMediaTime()
        let result = try await workload(stage, state)
        let activeEnd = CACurrentMediaTime()

        try await Task.sleep(nanoseconds: 150_000_000)
        await stage.stop()
        let (base, active) = await MainActor.run {
            (stage.window(from: baseStart, to: baseEnd), stage.window(from: activeStart, to: activeEnd))
        }
        await context.clearStage()
        return (base, active, result, state)
    }

    static func runScrollSession<Result>(
        _ context: TestContext,
        layout: HitchTheoryScrollStage.Layout,
        baselineSeconds: Double = 1.5,
        workload: (HitchTheoryScrollStage) async throws -> Result
    ) async throws -> (base: HitchTheoryWindow, active: HitchTheoryWindow, result: Result) {
        let run = try await runScrollSession(
            context, layout: layout, baselineSeconds: baselineSeconds, setup: { _, _ in () }
        ) { stage, _ in try await workload(stage) }
        return (run.base, run.active, run.result)
    }

    static func scrollPacingChecks(
        base: HitchTheoryWindow,
        active: HitchTheoryWindow,
        activeLabel: String,
        workloadCheck: (String, Bool),
        extra: [(String, Bool)] = []
    ) -> [(String, Bool)] {
        let presentP99 = Stats.percentile(active.presentMs, 0.99)
        let presentMax = active.presentMs.max() ?? 0
        return [
            ("baseline captured >= 60 frames (\(base.presentMs.count))", base.presentMs.count >= 60),
            ("\(activeLabel) captured >= 140 frames (\(active.presentMs.count))", active.presentMs.count >= 140),
            workloadCheck,
            ("present p99 < 50 ms (\(String(format: "%.1f", presentP99)) ms)", presentP99 < 50),
            ("present max < 150 ms (\(String(format: "%.1f", presentMax)) ms)", presentMax < 150),
            ("1%-low fps >= 20 (\(String(format: "%.1f", active.fps1Pct)))", active.fps1Pct >= 20),
        ] + extra + [
            (
                "hitches (\(active.presentHitches)) within baseline + 12 (\(base.presentHitches + 12))",
                active.presentHitches <= base.presentHitches + 12
            ),
        ]
    }

    static func recordPrimaryWindow(_ metrics: inout Metrics, window: HitchTheoryWindow) {
        metrics.set("frames", window.presentMs.count)
        metrics.set("p50_ms", Stats.percentile(window.presentMs, 0.5), digits: 2)
        metrics.set("p99_ms", Stats.percentile(window.presentMs, 0.99), digits: 2)
        metrics.set("max_ms", window.presentMs.max() ?? 0, digits: 2)
        metrics.set("fps_1pct", window.fps1Pct, digits: 1)
        metrics.set("hitches", window.presentHitches)
        metrics.set("present_p99_ms", Stats.percentile(window.presentMs, 0.99), digits: 2)
        metrics.set("present_max_ms", window.presentMs.max() ?? 0, digits: 2)
        metrics.set("present_hist", window.presentPacing.histogramText)
        metrics.set("link_p99_ms", Stats.percentile(window.linkMs, 0.99), digits: 2)
        metrics.set("link_max_ms", window.linkMs.max() ?? 0, digits: 2)
        metrics.set("link_hitches", window.linkHitches)
        metrics.set("late", window.lateCallbacks)
    }

    static func recordBaseline(_ metrics: inout Metrics, window: HitchTheoryWindow) {
        metrics.set("base_frames", window.presentMs.count)
        metrics.set("base_present_p99_ms", Stats.percentile(window.presentMs, 0.99), digits: 2)
        metrics.set("base_present_max_ms", window.presentMs.max() ?? 0, digits: 2)
        metrics.set("base_hitches", window.presentHitches)
    }

    static func overlapCount(
        presentedTimes: [Double],
        thresholdMs: Double,
        events: [(start: Double, end: Double)]
    ) -> Int {
        let sorted = presentedTimes.filter { $0 > 0 }.sorted()
        guard sorted.count > 1, !events.isEmpty else { return 0 }
        var count = 0
        for (prev, curr) in zip(sorted, sorted.dropFirst()) {
            guard (curr - prev) * 1000 > thresholdMs else { continue }
            if events.contains(where: { $0.start <= curr && $0.end >= prev }) { count += 1 }
        }
        return count
    }
}

struct HitchTheoryWindow {
    let presentedTimes: [Double]
    let presentMs: [Double]
    let linkMs: [Double]
    let presentPacing: Pacing
    let linkPacing: Pacing
    let presentHitches: Int
    let linkHitches: Int
    let lateCallbacks: Int
    let fps1Pct: Double
    let lateFrames: LateFrames

    init(presentedTimes: [Double], linkTimes: [Double], lateCallbacks: Int) {
        let sortedPresent = presentedTimes.filter { $0 > 0 }.sorted()
        let sortedLink = linkTimes.filter { $0 > 0 }.sorted()
        self.presentedTimes = sortedPresent
        presentPacing = Pacing(times: sortedPresent, period: HitchTheory.period)
        linkPacing = Pacing(times: sortedLink, period: HitchTheory.period)
        presentMs = presentPacing.intervals
        linkMs = linkPacing.intervals
        presentHitches = presentMs.filter { $0 > HitchTheory.hitchThresholdMs }.count
        linkHitches = linkMs.filter { $0 > HitchTheory.hitchThresholdMs }.count
        self.lateCallbacks = lateCallbacks
        fps1Pct = Stats.onePercentLowFPS(intervalsMs: presentMs)
        lateFrames = LateFrames(presented: sortedPresent, period: HitchTheory.period)
    }
}

struct HitchTheoryTickSample {
    let time: Double
    let late: Bool
}

@MainActor
final class HitchTheoryScrollStage: NSObject {
    enum Layout {
        case list
        case backdropWithPreview
    }

    private let stage: UIView
    private let stripes: UIView
    private let table: UITableView?
    private let previewLayer: CALayer?
    private let probe: FrameProbe
    private var link: CADisplayLink?
    private var ticks: [HitchTheoryTickSample] = []
    private var frame = 0
    var onTick: ((Int) -> Void)?

    init(_ stage: UIView, layout: Layout) {
        self.stage = stage
        let screen = HitchTheory.screenBounds(for: stage)
        stripes = BackdropStripes(frame: screen.insetBy(dx: -64, dy: 0))
        stage.addSubview(stripes)
        switch layout {
        case .list:
            let list = SettingsList.make(screen)
            list.backgroundColor = .clear
            stage.addSubview(list)
            table = list
            previewLayer = nil
        case .backdropWithPreview:
            table = nil
            let glass = UIVisualEffectView(effect: HitchTheory.materialEffect())
            glass.frame = CGRect(x: 24, y: 24, width: screen.width - 48, height: screen.height - 48)
            glass.layer.cornerRadius = 24
            glass.clipsToBounds = true
            stage.addSubview(glass)
            let layer = CALayer()
            layer.frame = CGRect(
                x: 24, y: 24, width: glass.bounds.width - 48, height: glass.bounds.height - 48
            )
            layer.cornerRadius = 16
            layer.masksToBounds = true
            layer.contentsGravity = .resizeAspect
            glass.contentView.layer.addSublayer(layer)
            previewLayer = layer
        }
        probe = FrameProbe(frame: CGRect(x: screen.width - 58, y: 10, width: 48, height: 48))
        stage.layer.addSublayer(probe.layer)
        super.init()
    }

    func start() {
        probe.start()
        link = HitchTheory.makeDisplayLink(target: self, selector: #selector(tick))
    }

    func stop() async {
        onTick = nil
        link?.invalidate()
        link = nil
        previewLayer?.contents = nil
        await probe.stop()
    }

    func addChurnLayer(_ layer: CALayer) {
        stage.layer.addSublayer(layer)
        stage.layer.addSublayer(probe.layer)
    }

    func setPreviewSurface(_ surface: IOSurface) {
        previewLayer?.contents = surface
    }

    func window(from start: Double, to end: Double) -> HitchTheoryWindow {
        let shown = probe.presented(from: start, to: end)
        let inWindow = ticks.filter { $0.time >= start && $0.time <= end }
        return HitchTheoryWindow(
            presentedTimes: shown,
            linkTimes: inWindow.map(\.time),
            lateCallbacks: inWindow.filter(\.late).count
        )
    }

    @objc private func tick(_ link: CADisplayLink) {
        frame += 1
        let now = CACurrentMediaTime()
        ticks.append(HitchTheoryTickSample(time: now, late: now > link.targetTimestamp))
        stripes.transform = CGAffineTransform(translationX: CGFloat(frame % 32) * 2 - 32, y: 0)
        if let table {
            let maxY = max(240, table.contentSize.height - table.bounds.height)
            let wave = (1 - cos(CGFloat(frame) / 60 * .pi)) * 0.5
            table.contentOffset = CGPoint(x: 0, y: wave * maxY)
        }
        onTick?(frame)
    }
}

enum BurstArmKind: String, CaseIterable {
    case plain
    case symbols
    case material
    case full
}

struct BurstCommitStamp {
    let trigger: Double
    let built: Double
    let commit: Double
}

@MainActor
final class ControlTileBurstStage: NSObject {
    private static let tiles: [(String, String, UIColor)] = [
        ("Wi-Fi", "wifi", .systemBlue), ("Bluetooth", "dot.radiowaves.left.and.right", .systemBlue),
        ("AirDrop", "airplayaudio", .systemCyan), ("Focus", "moon.fill", .systemIndigo),
        ("Brightness", "sun.max.fill", .systemYellow), ("Volume", "speaker.wave.3.fill", .systemPink),
        ("Timer", "timer", .systemOrange), ("Camera", "camera.fill", .systemTeal),
    ]

    private let stage: UIView
    private let stripes: UIView
    private var driver: ProbedLinkDriver!
    private var overlay: UIView?
    private var ticks: [Double] = []

    init(_ stage: UIView) {
        self.stage = stage
        let screen = stage.screenBounds
        stripes = BackdropStripes(frame: screen.insetBy(dx: -64, dy: 0))
        stage.addSubview(stripes)
        super.init()
        driver = ProbedLinkDriver(stage: stage) { [weak self] _, frame in
            guard let self else { return }
            self.ticks.append(CACurrentMediaTime())
            self.stripes.transform = CGAffineTransform(translationX: CGFloat(frame % 32) * 2 - 32, y: 0)
        }
    }

    func start() { driver.start() }

    func stop() async {
        forceClearOverlay()
        await driver.stop()
    }

    func showBurst(
        _ kind: BurstArmKind = .full, offsetY: CGFloat = -28, duration: TimeInterval = 0.24
    ) -> BurstCommitStamp {
        overlay?.removeFromSuperview()
        let trigger = CACurrentMediaTime()
        let screen = stage.screenBounds
        let container = UIView(frame: screen)
        let cols = 4, rows = 2, margin: CGFloat = 32, gap: CGFloat = 16
        let tileW = (screen.width - margin * 2 - gap * CGFloat(cols - 1)) / CGFloat(cols)
        let tileH = min(140, (screen.height - margin * 2 - gap) / CGFloat(rows))
        let startY = (screen.height - (tileH * CGFloat(rows) + gap)) / 2
        for (index, item) in Self.tiles.enumerated() {
            let rect = CGRect(
                x: margin + CGFloat(index % cols) * (tileW + gap),
                y: startY + CGFloat(index / cols) * (tileH + gap), width: tileW, height: tileH
            )
            container.addSubview(Self.makeTile(item, frame: rect, kind: kind))
        }
        container.alpha = 0
        container.transform = CGAffineTransform(translationX: 0, y: offsetY).scaledBy(x: 0.94, y: 0.94)
        stage.addSubview(container)
        stage.layer.addSublayer(driver.probe.layer)
        overlay = container
        UIView.animate(withDuration: duration, delay: 0, options: [.curveEaseOut]) {
            container.alpha = 1
            container.transform = .identity
        }
        let built = CACurrentMediaTime()
        CATransaction.flush()
        return BurstCommitStamp(trigger: trigger, built: built, commit: CACurrentMediaTime())
    }

    func hideBurst(offsetY: CGFloat = -20, duration: TimeInterval = 0.16) {
        guard let current = overlay else { return }
        overlay = nil
        UIView.animate(
            withDuration: duration, delay: 0, options: [.curveEaseIn],
            animations: {
                current.alpha = 0
                current.transform = CGAffineTransform(translationX: 0, y: offsetY).scaledBy(x: 0.96, y: 0.96)
            },
            completion: { _ in current.removeFromSuperview() }
        )
        CATransaction.flush()
    }

    func forceClearOverlay() {
        overlay?.removeFromSuperview()
        overlay = nil
    }

    func firstPresented(after time: Double) -> Double { driver.probe.firstPresented(after: time) }
    func presented(from start: Double, to end: Double) -> [Double] { driver.probe.presented(from: start, to: end) }

    func intervals(from start: Double, to end: Double) -> (present: [Double], link: [Double]) {
        (
            driver.presentIntervals(from: start, to: end),
            Stats.intervalsMs(from: ticks.filter { $0 >= start && $0 <= end })
        )
    }

    private static func makeTile(_ item: (String, String, UIColor), frame: CGRect, kind: BurstArmKind) -> UIView {
        let useMaterial = kind == .material || kind == .full
        let useSymbols = kind == .symbols || kind == .full
        let tile: UIView
        let contentHost: UIView
        if useMaterial {
            let effectView = UIVisualEffectView(effect: HitchTheory.materialEffect())
            effectView.frame = frame
            tile = effectView
            contentHost = effectView.contentView
        } else {
            let plain = UIView(frame: frame)
            plain.backgroundColor = UIColor(white: 0.18, alpha: 0.88)
            tile = plain
            contentHost = plain
        }
        tile.layer.cornerRadius = 22
        tile.clipsToBounds = true
        if useSymbols {
            let icon = UIImageView(image: UIImage(systemName: item.1))
            icon.tintColor = item.2
            icon.frame = CGRect(x: 16, y: 16, width: 28, height: 28)
            icon.contentMode = .scaleAspectFit
            contentHost.addSubview(icon)
        } else {
            let badge = UIView(frame: CGRect(x: 16, y: 16, width: 28, height: 28))
            badge.backgroundColor = item.2
            badge.layer.cornerRadius = 14
            contentHost.addSubview(badge)
        }
        let title = UILabel(frame: CGRect(x: 16, y: frame.height - 38, width: frame.width - 32, height: 24))
        title.text = item.0
        title.font = .systemFont(ofSize: 15, weight: .semibold)
        title.textColor = .white
        contentHost.addSubview(title)
        return tile
    }
}
