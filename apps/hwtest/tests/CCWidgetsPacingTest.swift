import CoreVideo
import Foundation
import HWTestCommon
import HWTestCore
import HWTestGPU
import HWTestKit
import HWTestShared
import IOSurface
import Metal
import QuartzCore
import UIKit

struct CCWidgetsPacingTest: HWTest {
    let id = "ui.cc_widgets_pacing"
    let name = "Control-Center-style multi-glass reveal and live widget grid scroll pacing"
    let subsystem = Subsystem.compositor
    var timeout: TimeInterval { 30 }

    static let revealRounds = 5, widgetCount = 8, gridSeconds = 3.0, hitchThresholdMs = 25.0

    func run(_ context: TestContext) async throws -> Outcome {
        let reveal = try await runRevealPart(context)
        let grid = try await runWidgetGridPart(context)
        await context.clearStage()
        return Self.judge(
            openMs: reveal.openMs, openBuildMs: reveal.buildMs, openFlushMs: reveal.flushMs,
            openPresentMs: reveal.presentMs, revealMs: reveal.intervalsMs, gridMs: grid.presentMs, linkMs: grid.linkMs
        )
    }

    private func runRevealPart(
        _ context: TestContext
    ) async throws -> (
        openMs: [Double], buildMs: [Double], flushMs: [Double], presentMs: [Double], intervalsMs: [Double]
    ) {
        let stage = await context.onStage(fullScreen: true) { ControlTileBurstStage($0) }
        await MainActor.run { stage.start() }
        try await Task.sleep(nanoseconds: 300_000_000)
        var openMs: [Double] = [], buildMs: [Double] = [], flushMs: [Double] = [], presentMs: [Double] = []
        var intervalsMs: [Double] = []
        for _ in 0 ..< Self.revealRounds {
            let stamp = await MainActor.run { stage.showBurst(.full, offsetY: -32, duration: 0.28) }
            try await Task.sleep(nanoseconds: 420_000_000)
            await MainActor.run { stage.hideBurst(offsetY: -24, duration: 0.22) }
            try await Task.sleep(nanoseconds: 300_000_000)
            let roundEnd = CACurrentMediaTime()
            let (firstShown, shown) = await MainActor.run {
                (stage.firstPresented(after: stamp.commit), stage.presented(from: stamp.trigger, to: roundEnd))
            }
            if firstShown > 0 {
                openMs.append((firstShown - stamp.trigger) * 1000)
                buildMs.append((stamp.built - stamp.trigger) * 1000)
                flushMs.append((stamp.commit - stamp.built) * 1000)
                presentMs.append((firstShown - stamp.commit) * 1000)
            }
            intervalsMs += Stats.intervalsMs(from: shown)
            try await Task.sleep(nanoseconds: 160_000_000)
        }
        await stage.stop()
        return (openMs, buildMs, flushMs, presentMs, intervalsMs)
    }

    private func runWidgetGridPart(_ context: TestContext) async throws -> (presentMs: [Double], linkMs: [Double]) {
        let gpu = try? GPU.make()
        let stage = await context.onStage(fullScreen: true) { WidgetGridStage($0, gpu: gpu, count: Self.widgetCount) }
        await MainActor.run { stage.start() }
        try await Task.sleep(nanoseconds: 300_000_000)
        let from = CACurrentMediaTime()
        try await Task.sleep(nanoseconds: UInt64(Self.gridSeconds * 1e9))
        let to = CACurrentMediaTime()
        try await Task.sleep(nanoseconds: 150_000_000)
        await stage.stop()
        return await MainActor.run { stage.summary(from: from, to: to) }
    }

    static func judge(
        openMs: [Double], openBuildMs: [Double] = [], openFlushMs: [Double] = [], openPresentMs: [Double] = [],
        revealMs: [Double], gridMs: [Double], linkMs: [Double]
    ) -> Outcome {
        let warm = Array(openMs.dropFirst()), warmMax = warm.max() ?? 0
        let revealMax = revealMs.max() ?? 0, reveal1Pct = Stats.onePercentLowFPS(intervalsMs: revealMs)
        let gridP99 = Stats.percentile(gridMs, 0.99), gridMax = gridMs.max() ?? 0
        let grid1Pct = Stats.onePercentLowFPS(intervalsMs: gridMs)

        var metrics = Metrics()
        metrics.set("material", HitchTheory.usesGlass ? "glass" : "blur")
        metrics.set("open_cold_ms", openMs.first ?? 0, digits: 1)
        metrics.set("open_warm_p50_ms", Stats.percentile(warm, 0.5), digits: 1)
        metrics.set("open_warm_max_ms", warmMax, digits: 1)
        if openBuildMs.count > 1 {
            metrics.set("open_build_p50_ms", Stats.percentile(Array(openBuildMs.dropFirst()), 0.5), digits: 1)
            metrics.set("open_flush_p50_ms", Stats.percentile(Array(openFlushMs.dropFirst()), 0.5), digits: 1)
            metrics.set("open_present_p50_ms", Stats.percentile(Array(openPresentMs.dropFirst()), 0.5), digits: 1)
        }
        metrics.set("reveal_frames", revealMs.count)
        metrics.set("reveal_p99_ms", Stats.percentile(revealMs, 0.99), digits: 2)
        metrics.set("reveal_max_ms", revealMax, digits: 2)
        metrics.set("reveal_fps_1pct", reveal1Pct, digits: 1)
        metrics.set("reveal_hitches", revealMs.filter { $0 > hitchThresholdMs }.count)
        metrics.set("grid_frames", gridMs.count)
        metrics.set("grid_p50_ms", Stats.percentile(gridMs, 0.5), digits: 2)
        metrics.set("grid_p99_ms", gridP99, digits: 2)
        metrics.set("grid_max_ms", gridMax, digits: 2)
        metrics.set("grid_fps_1pct", grid1Pct, digits: 1)
        metrics.set("grid_hitches", gridMs.filter { $0 > hitchThresholdMs }.count)
        metrics.set("grid_link_p99_ms", Stats.percentile(linkMs, 0.99), digits: 2)
        metrics.set("grid_link_max_ms", linkMs.max() ?? 0, digits: 2)
        return .judged(
            [
                ("all 5 reveals presented (\(openMs.count))", openMs.count == revealRounds),
                ("warm reveal max < 250 ms (\(String(format: "%.1f", warmMax)) ms)", warmMax < 250),
                ("reveal captured >= 60 frames (\(revealMs.count))", revealMs.count >= 60),
                ("reveal max frame < 150 ms (\(String(format: "%.1f", revealMax)) ms)", revealMax < 150),
                ("reveal 1%-low fps >= 20 (\(String(format: "%.1f", reveal1Pct)))", reveal1Pct >= 20),
                ("grid captured >= 120 frames (\(gridMs.count))", gridMs.count >= 120),
                ("grid p99 < 50 ms (\(String(format: "%.1f", gridP99)) ms)", gridP99 < 50),
                ("grid max < 150 ms (\(String(format: "%.1f", gridMax)) ms)", gridMax < 150),
                ("grid 1%-low fps >= 20 (\(String(format: "%.1f", grid1Pct)))", grid1Pct >= 20),
            ], metrics
        )
    }
}

@MainActor
private final class WidgetGridStage: NSObject {
    private struct WidgetTile {
        let surfaceLayer: CALayer
        let surfaces: [IOSurface]
        let textures: [MTLTexture]
        var flip = 0
    }

    private let scroll: UIScrollView
    private var driver: ProbedLinkDriver!
    private let gpu: GPU?
    private let pipeline: MTLRenderPipelineState?
    private var tiles: [WidgetTile] = [], ticks: [Double] = []
    private var frame = 0, maxOffset: CGFloat = 200

    init(_ stage: UIView, gpu: GPU?, count: Int) {
        let screen = stage.screenBounds
        self.gpu = gpu
        pipeline = try? gpu?.render(fragment: "solid_fragment", format: .bgra8Unorm)
        stage.addSubview(BackdropStripes(frame: screen))
        scroll = UIScrollView(frame: screen)
        scroll.backgroundColor = .clear
        stage.addSubview(scroll)
        let cols = 2, rows = (count + 1) / 2, margin: CGFloat = 24, gap: CGFloat = 16
        let tileW = (screen.width - margin * 2 - gap) / CGFloat(cols), tileH = max(170, screen.height * 0.34)
        let contentH = margin * 2 + CGFloat(rows) * tileH + CGFloat(rows - 1) * gap
        scroll.contentSize = CGSize(width: screen.width, height: contentH)
        maxOffset = max(120, contentH - screen.height)
        super.init()
        driver = ProbedLinkDriver(stage: stage) { [weak self] _, f in
            self?.step(f)
        }
        for index in 0 ..< count {
            let rect = CGRect(
                x: margin + CGFloat(index % cols) * (tileW + gap),
                y: margin + CGFloat(index / cols) * (tileH + gap), width: tileW, height: tileH
            )
            buildTile(index: index, frame: rect)
        }
    }

    private func buildTile(index: Int, frame: CGRect) {
        let card = UIView(frame: frame)
        card.layer.cornerRadius = 22
        card.clipsToBounds = true
        let blur = UIVisualEffectView(effect: HitchTheory.materialEffect())
        blur.frame = card.bounds
        card.addSubview(blur)
        let surfaceLayer = CALayer()
        surfaceLayer.frame = CGRect(x: 12, y: 44, width: frame.width - 24, height: frame.height - 56)
        surfaceLayer.cornerRadius = 12
        surfaceLayer.masksToBounds = true
        card.layer.addSublayer(surfaceLayer)
        let title = UILabel(frame: CGRect(x: 14, y: 12, width: frame.width - 28, height: 24))
        title.text = "Widget \(index + 1) · Live Surface"
        title.font = .systemFont(ofSize: 15, weight: .bold)
        title.textColor = .white
        card.addSubview(title)
        scroll.addSubview(card)
        let (surfaces, textures) = Self.makeWidgetBuffers(device: gpu?.device, index: index)
        surfaceLayer.contents = surfaces.first
        tiles.append(WidgetTile(surfaceLayer: surfaceLayer, surfaces: surfaces, textures: textures))
    }

    static func makeWidgetBuffers(device: MTLDevice?, index: Int) -> ([IOSurface], [MTLTexture]) {
        var surfaces: [IOSurface] = [], textures: [MTLTexture] = []
        let w = 256, h = 160
        let desc = MTLTextureDescriptor.texture2D(
            .bgra8Unorm, w, h, usage: [.renderTarget, .shaderRead], storage: .shared
        )
        for buf in 0 ..< 2 {
            guard let surface = try? GPU.makeBGRA8Surface(width: w, height: h) else { continue }
            fillSurface(surface, w: w, h: h, seed: index * 31 + buf * 13)
            surfaces.append(surface)
            if let tex = device?.makeTexture(
                descriptor: desc, iosurface: unsafeBitCast(surface, to: IOSurfaceRef.self), plane: 0
            ) { textures.append(tex) }
        }
        return (surfaces, textures)
    }

    static func fillSurface(_ surface: IOSurface, w: Int, h: Int, seed: Int) {
        surface.lock(options: [], seed: nil)
        for y in 0 ..< h {
            let row = surface.baseAddress + y * surface.bytesPerRow
            for x in 0 ..< w {
                let pixel = 0xFF00_0000 | (UInt32((x + seed) & 0xFF) << 16)
                    | (UInt32((y * 2 + seed) & 0xFF) << 8) | UInt32((180 + seed) & 0xFF)
                row.storeBytes(of: pixel, toByteOffset: x * 4, as: UInt32.self)
            }
        }
        surface.unlock(options: [], seed: nil)
    }

    func start() { driver.start() }
    func stop() async { await driver.stop() }

    func summary(from start: Double, to end: Double) -> (presentMs: [Double], linkMs: [Double]) {
        (
            driver.presentIntervals(from: start, to: end),
            Stats.intervalsMs(from: ticks.filter { $0 >= start && $0 <= end })
        )
    }

    private func applySurface(index: Int, flip: Int) {
        guard index < tiles.count, flip < tiles[index].surfaces.count else { return }
        tiles[index].surfaceLayer.contents = tiles[index].surfaces[flip]
    }

    private func step(_ f: Int) {
        frame = f
        ticks.append(CACurrentMediaTime())
        let wave = (1 - cos(CGFloat(frame) / 45 * .pi)) * 0.5
        scroll.contentOffset = CGPoint(x: 0, y: wave * maxOffset)
        if frame % 4 == 0, !tiles.isEmpty { updateWidget(index: (frame / 4) % tiles.count) }
    }

    private func updateWidget(index: Int) {
        guard let gpu, let pipeline, tiles[index].textures.count == 2 else { return }
        let nextFlip = 1 - tiles[index].flip
        tiles[index].flip = nextFlip
        guard let commands = gpu.queue.makeCommandBuffer() else { return }
        let hue = Double((frame + index * 19) % 120) / 120
        let pass = GPU.pass(
            tiles[index].textures[nextFlip],
            clear: MTLClearColor(red: 0.15 + hue * 0.3, green: 0.25, blue: 0.55 - hue * 0.2, alpha: 1)
        )
        if let enc = commands.makeRenderCommandEncoder(descriptor: pass) {
            enc.setRenderPipelineState(pipeline)
            let x0 = Float((frame % 40) - 20) / 25
            let quad = GPU.quad(x0: x0 - 0.3, y0: -0.5, x1: x0 + 0.3, y1: 0.5, z: 0.5)
            GPU.draw(enc, corners: quad, color: SIMD4(1, 0.7, 0.2, 1))
            enc.endEncoding()
        }
        commands.addCompletedHandler { [weak self] _ in
            Task { @MainActor [weak self] in self?.applySurface(index: index, flip: nextFlip) }
        }
        commands.commit()
    }
}
