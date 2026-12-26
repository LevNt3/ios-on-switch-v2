import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import HWTestShared
import SwiftUI
import UIKit

public enum UISceneTests {
    static let all: [any HWTest] = [
        UITextTest(), UIBlurTest(), UIListTest(), UIRenderBoxTest(), CompressedImageTest(), UISpinnerTest(),
    ]

    /// Shows `build`'s views full screen, waits for them to reach the screen, and returns what `measure` makes of them.
    public static func staged<V, R>(
        _ context: TestContext, _ build: @escaping @MainActor (UIView, CGRect) -> V,
        _ measure: @escaping @MainActor (V) -> R
    ) async -> R {
        let views = await context.onStage(fullScreen: true) { stage in build(stage, UIScreen.main.bounds) }
        await Snapshots.settle()
        return await MainActor.run { measure(views) }
    }

    public static func outcome(
        _ checks: [(String, CompositeCheck)], _ context: TestContext, id: String, metrics: Metrics = Metrics()
    )
        -> Outcome
    {
        var metrics = metrics
        var reasons: [String] = []
        for (prefix, check) in checks {
            let before = reasons.count
            check.judge(&metrics, &reasons, prefix)
            if reasons.count > before { check.save(to: context.documents, id: id, stem: prefix) }
        }
        return reasons.isEmpty ? .pass(metrics) : .fail(LogLine.fitted(reasons), metrics)
    }

    public static func backdropEffectSnapshot(
        _ context: TestContext, effect: @escaping @MainActor () -> UIVisualEffect, label: String
    ) async -> (CompositeCheck, Raster) {
        await staged(context) { stage, screen -> UIView in
            let root = UIView(frame: Snapshots.aligned(screen))
            root.addSubview(BackdropStripes(frame: CGRect(x: 0, y: 0, width: screen.width / 2, height: screen.height)))
            let grey = UIView(frame: CGRect(x: screen.width / 2, y: 0, width: screen.width / 2, height: screen.height))
            grey.backgroundColor = UIColor(white: 0.5, alpha: 1)
            root.addSubview(grey)
            let view = UIVisualEffectView(effect: effect())
            view.frame = Snapshots.aligned(
                CGRect(x: 0, y: screen.height / 4, width: screen.width, height: screen.height / 2)
            )
            root.addSubview(view)
            stage.addSubview(root)
            return root
        } _: { root -> (CompositeCheck, Raster) in
            let (composited, cpu) = (Snapshots.composited(root), Snapshots.cpu(root))
            let band = composited.height / 4
            return (
                CompositeCheck(
                    label: label,
                    composited: composited.cropped(x: 0, y: 0, width: composited.width, height: band - 2),
                    cpu: cpu.cropped(x: 0, y: 0, width: cpu.width, height: band - 2)
                ),
                composited
            )
        }
    }

    public static func measureBackdrop(
        _ inside: Raster, inset: Int
    ) -> (Backdrop.Stripes, (spread: Float, mean: [Float])) {
        let (top, height, half) = (inside.height / 4 + inset, inside.height / 2 - 2 * inset, inside.width / 2)
        return (
            Backdrop.overStripes(inside.cropped(x: inset, y: top, width: half - 2 * inset, height: height)),
            Backdrop.overUniform(inside.cropped(x: half + inset, y: top, width: half - 2 * inset, height: height))
        )
    }

    public static func saveComposited(_ image: Raster, to documents: URL, id: String) {
        let directory = documents.appendingPathComponent("ui").appendingPathComponent(id)
        try? FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        try? image.png()?.place(at: directory.appendingPathComponent("composited.png"))
    }

    public static func pacingEffectOver(
        inset: CGFloat = 0, _ effect: @escaping @MainActor @Sendable () -> UIVisualEffect
    ) -> @MainActor @Sendable (UIView, CGRect) -> (Int) -> Void {
        { stage, screen in
            stage.addSubview(BackdropStripes(frame: screen))
            let view = UIVisualEffectView(effect: effect())
            view.frame = inset == 0 ? screen : screen.insetBy(dx: inset, dy: inset)
            stage.addSubview(view)
            let veil = UIView(frame: screen)
            stage.addSubview(veil)
            return { frame in
                veil.backgroundColor = UIColor(
                    hue: CGFloat(frame % 120) / 120, saturation: 0.7, brightness: 0.9, alpha: 0.35
                )
                veil.transform = CGAffineTransform(translationX: CGFloat(frame % 40) - 20, y: 0)
            }
        }
    }

    public static func pacingEffectUnder(
        inset: CGFloat = 0, _ effect: @escaping @MainActor @Sendable () -> UIVisualEffect
    ) -> @MainActor @Sendable (UIView, CGRect) -> (Int) -> Void {
        { stage, screen in
            let stripes = BackdropStripes(frame: screen.insetBy(dx: -64, dy: 0))
            stage.addSubview(stripes)
            let view = UIVisualEffectView(effect: effect())
            view.frame = inset == 0 ? screen : screen.insetBy(dx: inset, dy: inset)
            stage.addSubview(view)
            return { frame in stripes.transform = CGAffineTransform(translationX: CGFloat(frame % 32) * 2 - 32, y: 0) }
        }
    }
}

/// UILabels at every system text style, dark on light and light on dark, as the render server composites their
/// backing stores against the CPU's drawing of the same layers.
public struct UITextTest: HWTest {
    public let id = "ui.text"
    public let name = "Text at every system text style, composited against the CPU"
    public let subsystem = Subsystem.compositor

    public static let styles: [UIFont.TextStyle] = [
        .largeTitle, .title1, .title2, .title3, .headline, .body, .callout, .subheadline, .footnote, .caption1,
        .caption2,
    ]

    public init() {}

    public func run(_ context: TestContext) async throws -> Outcome {
        let checks = await UISceneTests.staged(context) { stage, screen -> [UIView] in
            [(UIColor.white, UIColor.black), (UIColor(white: 0.11, alpha: 1), UIColor.white)].enumerated().map {
                index, colors in
                let width = (screen.width - 30) / 2
                let panel = UIView(
                    frame: Snapshots.aligned(
                        CGRect(x: 10 + CGFloat(index) * (width + 10), y: 10, width: width, height: screen.height - 20)
                    )
                )
                panel.backgroundColor = colors.0
                let row = panel.bounds.height / CGFloat(Self.styles.count)
                for (line, style) in Self.styles.enumerated() {
                    let label = UILabel(
                        frame: Snapshots.aligned(CGRect(x: 8, y: CGFloat(line) * row, width: width - 16, height: row))
                    )
                    label.font = UIFont.preferredFont(forTextStyle: style)
                    label.textColor = line % 3 == 2 ? .systemBlue : colors.1
                    label.text = "Wi-Fi  Bluetooth  General 0123"
                    panel.addSubview(label)
                }
                stage.addSubview(panel)
                return panel
            }
        } _: { panels in
            zip(["light", "dark"], panels).map { name, panel in
                (name, CompositeCheck(label: name, composited: Snapshots.composited(panel), cpu: Snapshots.cpu(panel)))
            }
        }
        return UISceneTests.outcome(checks, context, id: id)
    }
}

/// A UIVisualEffectView blur across the middle of vertical stripes and of flat grey. Outside it the composited
/// picture must match the CPU's; inside, over the stripes, each column stays constant down its length (no streak or
/// block), neighbouring columns stay close (no sharp edge left) and the stripes lose most of their contrast; over the
/// grey it stays flat and not black.
struct UIBlurTest: HWTest {
    let id = "ui.blur"
    let name = "UIVisualEffectView blur over stripes and flat grey"
    let subsystem = Subsystem.compositor

    func run(_ context: TestContext) async throws -> Outcome {
        let (outside, inside) = await UISceneTests.backdropEffectSnapshot(
            context, effect: { UIBlurEffect(style: .regular) }, label: "outside the blur"
        )
        var metrics = Metrics()
        var reasons: [String] = []
        outside.judge(&metrics, &reasons, "outside")
        let (stripes, grey) = UISceneTests.measureBackdrop(inside, inset: 40)
        metrics.set("column_spread", Int((stripes.columnSpread * 255).rounded()))
        metrics.set("step", Int((stripes.step * 255).rounded()))
        metrics.set("contrast", Int((stripes.contrast * 255).rounded()))
        metrics.set("grey_spread", Int((grey.spread * 255).rounded()))
        metrics.set("grey_mean", grey.mean.map { String(Int(($0 * 255).rounded())) }.joined(separator: ","))
        let checks: [(String, Bool)] = [
            ("each column constant down the blur (spread <= 6)", stripes.columnSpread <= 6.0 / 255),
            ("no edge left (step <= 64)", stripes.step <= 64.0 / 255),
            ("stripes blurred (contrast <= 70%)", stripes.contrast <= 0.7),
            ("grey stays flat (spread <= 6)", grey.spread <= 6.0 / 255),
            ("grey not black", grey.mean.prefix(3).reduce(0, +) > 0.12),
        ]
        reasons += checks.filter { !$0.1 }.map(\.0)
        if !reasons.isEmpty { UISceneTests.saveComposited(inside, to: context.documents, id: id) }
        return reasons.isEmpty ? .pass(metrics) : .fail(LogLine.fitted(reasons), metrics)
    }
}

/// Vertical stripes 16 points wide, red and blue, drawn by Core Animation (no backing store).
public final class BackdropStripes: UIView {
    override public init(frame: CGRect) {
        super.init(frame: frame)
        backgroundColor = .blue
        for x in stride(from: CGFloat(0), to: frame.width, by: 32) {
            let stripe = UIView(frame: Snapshots.aligned(CGRect(x: x, y: 0, width: 16, height: frame.height)))
            stripe.backgroundColor = .red
            addSubview(stripe)
        }
    }

    required init?(coder: NSCoder) { nil }
}

/// A Settings-like inset grouped list (symbols, labels, disclosure indicators, separators) scrolled part way down.
struct UIListTest: HWTest {
    let id = "ui.list"
    let name = "Inset grouped list, composited against the CPU"
    let subsystem = Subsystem.compositor

    func run(_ context: TestContext) async throws -> Outcome {
        let check = await UISceneTests.staged(context) { stage, screen -> UITableView in
            let table = SettingsList.make(Snapshots.aligned(screen))
            stage.addSubview(table)
            table.layoutIfNeeded()
            table.contentOffset = CGPoint(x: 0, y: 400)
            return table
        } _: { table in
            CompositeCheck(label: "list", composited: Snapshots.composited(table), cpu: Snapshots.cpu(table))
        }
        return UISceneTests.outcome([("list", check)], context, id: id)
    }
}

/// The same SwiftUI picture twice: once through .drawingGroup(), which RenderBox renders with Metal in this process
/// (its pack states draw on the driver), once as plain Core Animation layers. Their composited pictures must agree to
/// within anti-aliasing, none of RenderBox's command buffers may fail (failed_cbs=, failed_why=; foreign_why=:
/// RenderBox's are none of the test's own) and none of its calls be skipped (skipped_calls=, skipped_why=).
struct UIRenderBoxTest: HWTest {
    let id = "ui.renderbox"
    let name = "SwiftUI drawingGroup (RenderBox in process) against plain layers"
    let subsystem = Subsystem.compositor

    func run(_ context: TestContext) async throws -> Outcome {
        let device = MTLCreateSystemDefaultDevice()
        let before = device.map(GM20BFacade.counters) ?? [:]
        let check = await UISceneTests.staged(context) {
            stage, screen -> [UIHostingController<RenderBoxPicture>] in
            [true, false].enumerated().map { index, grouped in
                let host = UIHostingController(rootView: RenderBoxPicture(grouped: grouped))
                host.view.frame = Snapshots.aligned(
                    CGRect(
                        x: 10 + CGFloat(index) * (screen.width / 2), y: 10, width: screen.width / 2 - 20,
                        height: screen.height - 20
                    )
                )
                stage.addSubview(host.view)
                return host
            }
        } _: { hosts in
            let views = hosts.map(\.view!)
            return CompositeCheck(
                label: "drawingGroup", composited: Snapshots.composited(views[0]), cpu: Snapshots.composited(views[1])
            )
        }
        var metrics = Metrics()
        var checks: [(String, Bool)] = []
        if let device, GM20BFacade.kind(of: device) == "gm20b" {
            checks = FailedCounts.judgedFramework(
                before: before, after: GM20BFacade.counters(of: device), own: PathTally(), &metrics
            )
        }
        return checks.reduce(UISceneTests.outcome([("group", check)], context, id: id, metrics: metrics)) {
            $0.failing(unless: $1)
        }
    }
}

struct RenderBoxPicture: View {
    let grouped: Bool

    var body: some View {
        if grouped { picture.drawingGroup() } else { picture }
    }

    var picture: some View {
        ZStack {
            LinearGradient(colors: [.orange, .purple], startPoint: .top, endPoint: .bottom)
            VStack(spacing: 12) {
                Text("Wi-Fi").font(.largeTitle.bold()).foregroundStyle(.white)
                Text("Bluetooth  General  0123").font(.body).foregroundStyle(.white)
                HStack(spacing: 8) {
                    ForEach(0 ..< 6) { index in
                        RoundedRectangle(cornerRadius: 6).fill(
                            Color(hue: Double(index) / 6, saturation: 0.8, brightness: 0.9)
                        )
                        .frame(width: 28, height: 28)
                    }
                }
                Circle().stroke(.white, lineWidth: 3).frame(width: 60, height: 60)
            }
        }
    }
}

/// Centered white spinners on black (UIActivityIndicatorView and CAReplicatorLayer): compares the render server's
/// composite against CPU rendering, then animates a full-screen shutdown-style spinner and reads back Window A's live
/// scanout buffer to verify the displayed pixels match the compositor's framebuffer.
struct UISpinnerTest: HWTest {
    let id = "ui.spinner"
    let name = "Activity spinner rendering and Window A scanout on black"
    let subsystem = Subsystem.compositor

    func run(_ context: TestContext) async throws -> Outcome {
        let checks = await UISceneTests.staged(context) { stage, screen -> (UIView, UIView, UIView) in
            let half = screen.height / 2
            let indicatorPanel = UIView(frame: Snapshots.aligned(CGRect(x: 0, y: 0, width: screen.width, height: half)))
            indicatorPanel.backgroundColor = .black
            let small = UIActivityIndicatorView(style: .large)
            small.color = .white
            small.hidesWhenStopped = false
            small.center = CGPoint(x: indicatorPanel.bounds.midX - 70, y: indicatorPanel.bounds.midY)
            indicatorPanel.addSubview(small)

            let large = UIActivityIndicatorView(style: .large)
            large.color = .white
            large.hidesWhenStopped = false
            large.transform = CGAffineTransform(scaleX: 2.5, y: 2.5)
            large.center = CGPoint(x: indicatorPanel.bounds.midX + 60, y: indicatorPanel.bounds.midY)
            indicatorPanel.addSubview(large)
            stage.addSubview(indicatorPanel)
            indicatorPanel.layoutIfNeeded()
            small.startAnimating()
            small.stopAnimating()
            large.startAnimating()
            large.stopAnimating()

            let replicatorFrame = Snapshots.aligned(
                CGRect(x: 0, y: half, width: screen.width, height: screen.height - half)
            )
            let replicatorPanel = UIView(frame: replicatorFrame)
            replicatorPanel.backgroundColor = .black
            let box: CGFloat = 104
            let repFrame = Snapshots.aligned(
                CGRect(
                    x: replicatorPanel.bounds.midX - box / 2, y: replicatorPanel.bounds.midY - box / 2,
                    width: box, height: box
                )
            )
            let rep = CAReplicatorLayer()
            rep.frame = repFrame
            rep.instanceCount = 12
            rep.instanceTransform = CATransform3DMakeRotation(2 * .pi / 12, 0, 0, 1)
            rep.instanceAlphaOffset = -0.075
            let spoke = CALayer()
            spoke.backgroundColor = UIColor.white.cgColor
            spoke.frame = CGRect(x: box / 2 - 4, y: 4, width: 8, height: 28)
            spoke.cornerRadius = 4
            rep.addSublayer(spoke)
            replicatorPanel.layer.addSublayer(rep)
            stage.addSubview(replicatorPanel)

            // CALayer.render(in:) does not replicate CAReplicatorLayer instances, so build an explicit 12-spoke CPU reference.
            let replicatorRef = UIView(frame: replicatorFrame)
            replicatorRef.backgroundColor = .black
            let refGroup = CALayer()
            refGroup.frame = repFrame
            for i in 0 ..< 12 {
                let slot = CALayer()
                slot.frame = CGRect(x: 0, y: 0, width: box, height: box)
                slot.transform = CATransform3DMakeRotation(CGFloat(i) * 2 * .pi / 12, 0, 0, 1)
                slot.opacity = max(0, 1 - Float(i) * 0.075)
                let refSpoke = CALayer()
                refSpoke.backgroundColor = UIColor.white.cgColor
                refSpoke.frame = CGRect(x: box / 2 - 4, y: 4, width: 8, height: 28)
                refSpoke.cornerRadius = 4
                slot.addSublayer(refSpoke)
                refGroup.addSublayer(slot)
            }
            replicatorRef.layer.addSublayer(refGroup)
            return (indicatorPanel, replicatorPanel, replicatorRef)
        } _: { panels in
            let (indicatorPanel, replicatorPanel, replicatorRef) = panels
            return [
                ("indicator", CompositeCheck(
                    label: "indicator", composited: Snapshots.composited(indicatorPanel),
                    cpu: Snapshots.cpu(indicatorPanel)
                )),
                ("replicator", CompositeCheck(
                    label: "replicator", composited: Snapshots.composited(replicatorPanel),
                    cpu: Snapshots.cpu(replicatorRef)
                )),
            ]
        }

        var metrics = Metrics()
        var reasons: [String] = []
        for (prefix, check) in checks {
            let lit = Self.litPixels(check.composited)
            metrics.set(prefix + "_lit", lit)
            let before = reasons.count
            check.judge(&metrics, &reasons, prefix)
            if lit < 80 { reasons.append("\(prefix): spinner rendered blank (\(lit) lit pixels)") }
            if reasons.count > before { check.save(to: context.documents, id: id, stem: prefix) }
        }

        let live = await context.onStage(fullScreen: true) { stage -> UIView in
            let root = UIView(frame: Snapshots.aligned(UIScreen.main.bounds))
            root.backgroundColor = .black
            let spinner = UIActivityIndicatorView(style: .large)
            spinner.color = .white
            spinner.transform = CGAffineTransform(scaleX: 2.5, y: 2.5)
            spinner.center = CGPoint(x: root.bounds.midX, y: root.bounds.midY)
            root.addSubview(spinner)
            let tick = UIView(frame: CGRect(x: 0, y: 0, width: 2, height: 2))
            tick.backgroundColor = UIColor(white: 0.05, alpha: 1)
            tick.tag = 1
            root.addSubview(tick)
            stage.addSubview(root)
            root.layoutIfNeeded()
            spinner.startAnimating()
            return root
        }
        await Snapshots.settle()
        switch await ScanoutReadback.capture(includeRasters: true, nudge: {
            if let tick = live.viewWithTag(1) { tick.alpha = tick.alpha > 0.5 ? 0.25 : 1.0 }
        }) {
        case .frame(let frame):
            metrics.set("scanout_direct", frame.direct ? 1 : 0)
            metrics.set("scanout_copy_rows", frame.copyRows)
            let center = frame.scanout.cropped(
                x: max(0, frame.scanout.width / 2 - 120), y: max(0, frame.scanout.height / 2 - 120),
                width: min(240, frame.scanout.width), height: min(240, frame.scanout.height)
            )
            let centerLit = Self.litPixels(center)
            metrics.set("scanout_center_lit", centerLit)
            let before = reasons.count
            if frame.copyRows > 0 { reasons.append("scanout differs from framebuffer on \(frame.copyRows) rows") }
            if centerLit < 80 { reasons.append("scanout center blank (\(centerLit) lit pixels)") }
            if reasons.count > before {
                let dir = context.documents.appendingPathComponent("ui").appendingPathComponent(id)
                try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
                try? frame.framebuffer.png()?.place(at: dir.appendingPathComponent("scanout-fb.png"))
                try? frame.scanout.png()?.place(at: dir.appendingPathComponent("scanout-winA.png"))
            }
        case .unavailable(let why):
            metrics.set("scanout_unavailable", why)
        }
        return reasons.isEmpty ? .pass(metrics) : .fail(LogLine.fitted(reasons), metrics)
    }

    static func litPixels(_ raster: Raster) -> Int {
        var count = 0
        for y in 0 ..< raster.height {
            for x in 0 ..< raster.width where raster.pixel(x, y).contains(where: { $0 > 0.2 }) { count += 1 }
        }
        return count
    }
}
