import Foundation
import HWTestCommon
import HWTestCore
import HWTestKit
import HWTestShared
import QuartzCore
import UIKit

struct HitchTheoryViewMaterialBurstTest: HWTest {
    let id = "hitch.theory.view_material_burst"
    let name = "Hitch theory B: isolated plain views vs SF Symbols vs material burst and flush"
    let subsystem = Subsystem.compositor
    var timeout: TimeInterval { 45 }

    static let roundsPerArm = 5

    func run(_ context: TestContext) async throws -> Outcome {
        let stage = await context.onStage(fullScreen: true) { ControlTileBurstStage($0) }
        await MainActor.run { stage.start() }
        try await Task.sleep(nanoseconds: 300_000_000)

        var reports: [BurstArmKind: BurstArmSummary] = [:]
        for kind in BurstArmKind.allCases {
            reports[kind] = try await runArm(kind, on: stage)
        }
        await stage.stop()
        await context.clearStage()
        return Self.judge(reports)
    }

    private func runArm(_ kind: BurstArmKind, on stage: ControlTileBurstStage) async throws -> BurstArmSummary {
        var buildMs: [Double] = [], flushMs: [Double] = []
        var presentDelayMs: [Double] = [], openTotalMs: [Double] = []
        var presentIntervals: [Double] = [], linkIntervals: [Double] = []
        var presentedCount = 0

        for _ in 0 ..< Self.roundsPerArm {
            let stamp = await MainActor.run { stage.showBurst(kind) }
            try await Task.sleep(nanoseconds: 320_000_000)
            await MainActor.run { stage.hideBurst() }
            try await Task.sleep(nanoseconds: 240_000_000)
            let roundEnd = CACurrentMediaTime()
            let (firstShown, intervals) = await MainActor.run { () -> (Double, (present: [Double], link: [Double])) in
                stage.forceClearOverlay()
                return (stage.firstPresented(after: stamp.commit), stage.intervals(from: stamp.trigger, to: roundEnd))
            }
            buildMs.append((stamp.built - stamp.trigger) * 1000)
            flushMs.append((stamp.commit - stamp.built) * 1000)
            if firstShown > 0 {
                presentedCount += 1
                presentDelayMs.append((firstShown - stamp.commit) * 1000)
                openTotalMs.append((firstShown - stamp.trigger) * 1000)
            }
            presentIntervals += intervals.present
            linkIntervals += intervals.link
            try await Task.sleep(nanoseconds: 100_000_000)
        }
        return BurstArmSummary(
            kind: kind, roundsPresented: presentedCount, buildMs: buildMs, flushMs: flushMs,
            presentDelayMs: presentDelayMs, openTotalMs: openTotalMs, presentIntervalsMs: presentIntervals,
            linkIntervalsMs: linkIntervals
        )
    }

    static func judge(_ reports: [BurstArmKind: BurstArmSummary]) -> Outcome {
        let plain = reports[.plain]!, symbols = reports[.symbols]!
        let material = reports[.material]!, full = reports[.full]!
        let allPresent = BurstArmKind.allCases.flatMap { reports[$0]?.presentIntervalsMs ?? [] }
        let allLink = BurstArmKind.allCases.flatMap { reports[$0]?.linkIntervalsMs ?? [] }
        let warmFlush = Array(material.flushMs.dropFirst()) + Array(full.flushMs.dropFirst())
        let fullWarmOpen = Array(full.openTotalMs.dropFirst())

        let presentP99 = Stats.percentile(allPresent, 0.99)
        let presentMax = allPresent.max() ?? 0
        let fps1Pct = Stats.onePercentLowFPS(intervalsMs: allPresent)
        let hitches = allPresent.filter { $0 > HitchTheory.hitchThresholdMs }.count
        let fullWarmMax = fullWarmOpen.max() ?? 0
        let totalPresented = BurstArmKind.allCases.reduce(0) { $0 + (reports[$1]?.roundsPresented ?? 0) }

        var metrics = Metrics()
        metrics.set("material", HitchTheory.usesGlass ? "glass" : "blur")
        Self.recordArm(&metrics, prefix: "plain_", summary: plain)
        Self.recordArm(&metrics, prefix: "symbols_", summary: symbols)
        Self.recordArm(&metrics, prefix: "material_", summary: material)
        metrics.set("plain_flush_p50_ms", Stats.percentile(Array(plain.flushMs.dropFirst()), 0.5), digits: 2)
        metrics.set("symbols_flush_p50_ms", Stats.percentile(Array(symbols.flushMs.dropFirst()), 0.5), digits: 2)
        metrics.set("flush_p50_ms", Stats.percentile(warmFlush, 0.5), digits: 2)
        metrics.set("flush_max_ms", warmFlush.max() ?? 0, digits: 2)
        metrics.set("full_build_p50_ms", Stats.percentile(Array(full.buildMs.dropFirst()), 0.5), digits: 2)
        metrics.set("full_present_p50_ms", Stats.percentile(Array(full.presentDelayMs.dropFirst()), 0.5), digits: 1)
        metrics.set("full_open_cold_ms", full.openTotalMs.first ?? 0, digits: 1)
        metrics.set("full_open_p50_ms", Stats.percentile(fullWarmOpen, 0.5), digits: 1)
        metrics.set("full_open_max_ms", fullWarmMax, digits: 1)
        metrics.set("full_hitches", full.presentIntervalsMs.filter { $0 > HitchTheory.hitchThresholdMs }.count)
        metrics.set("frames", allPresent.count)
        metrics.set("p50_ms", Stats.percentile(allPresent, 0.5), digits: 2)
        metrics.set("p99_ms", presentP99, digits: 2)
        metrics.set("max_ms", presentMax, digits: 2)
        metrics.set("present_p99_ms", presentP99, digits: 2)
        metrics.set("present_max_ms", presentMax, digits: 2)
        metrics.set("fps_1pct", fps1Pct, digits: 1)
        metrics.set("hitches", hitches)
        metrics.set("link_max_ms", allLink.max() ?? 0, digits: 2)

        let expectedRounds = BurstArmKind.allCases.count * roundsPerArm
        return .judged(
            [
                ("all \(expectedRounds) burst rounds presented (\(totalPresented))", totalPresented == expectedRounds),
                ("captured >= 120 frames (\(allPresent.count))", allPresent.count >= 120),
                ("warm full burst open max < 250 ms (\(String(format: "%.1f", fullWarmMax)) ms)", fullWarmMax < 250),
                ("present p99 < 50 ms (\(String(format: "%.1f", presentP99)) ms)", presentP99 < 50),
                ("present max < 150 ms (\(String(format: "%.1f", presentMax)) ms)", presentMax < 150),
                ("1%-low fps >= 20 (\(String(format: "%.1f", fps1Pct)))", fps1Pct >= 20),
            ],
            metrics
        )
    }

    private static func recordArm(_ metrics: inout Metrics, prefix: String, summary: BurstArmSummary) {
        let warmBuild = Array(summary.buildMs.dropFirst())
        let warmOpen = Array(summary.openTotalMs.dropFirst())
        metrics.set(prefix + "cold_ms", summary.buildMs.first ?? 0, digits: 2)
        metrics.set(prefix + "p50_ms", Stats.percentile(warmBuild, 0.5), digits: 2)
        metrics.set(prefix + "open_p50_ms", Stats.percentile(warmOpen, 0.5), digits: 1)
        metrics.set(prefix + "hitches", summary.presentIntervalsMs.filter { $0 > HitchTheory.hitchThresholdMs }.count)
    }
}

struct BurstArmSummary {
    let kind: BurstArmKind
    let roundsPresented: Int
    let buildMs: [Double]
    let flushMs: [Double]
    let presentDelayMs: [Double]
    let openTotalMs: [Double]
    let presentIntervalsMs: [Double]
    let linkIntervalsMs: [Double]
}
