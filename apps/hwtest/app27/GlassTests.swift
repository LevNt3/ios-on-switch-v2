import Foundation
import HWTestCommon
import HWTestCore
import HWTestGPU
import HWTestKit
import HWTestShared
import UIKit

/// A Liquid Glass panel (UIGlassEffect, regular) across the middle of vertical stripes and of flat grey. Outside it the
/// composited picture must match the CPU's. Inside, away from the lensing at its edges, each column over the stripes
/// stays constant down its length (no streak or block: column_spread at most Apple's) and the grey stays flat
/// (grey_spread at most Apple's) and not black. The stripes' remaining contrast is reported (contrast=) but not judged:
/// how much glass blurs is UIKit's choice, not the GPU's. Apple's own render of this scene (the iOS 27 simulator, iPad
/// Pro 11-inch: out/agent-scratch/x1-glass/ref) measures column_spread=8 contrast=29 (reference=) with that folder's
/// measure.py over the glass band (rows 902-1527 of ref.png, inset an eighth of the band), and grey_spread=8 over the
/// grey half of the same crop (blue 203-211). The run arms the render server's split capture (split-capture:
/// `SwitchMetal: splitcap` lines of the glass shape's draws, tools/benchloop/capture.py). A failed run saves its
/// picture (composited.png).
struct UIGlassTest: HWTest {
    let id = "ui.glass"
    let name = "UIGlassEffect over stripes and flat grey"
    let subsystem = Subsystem.compositor

    static let reference = (columnSpread: 8, contrast: 29, greySpread: 8)

    func run(_ context: TestContext) async throws -> Outcome {
        DriverSwitch.post("split-capture")
        let (outside, inside) = await Self.snapshot(context)
        DriverSwitch.post("split-capture-off")
        var metrics = Metrics()
        metrics.set("reference", "\(Self.reference.columnSpread)/\(Self.reference.contrast)")
        var reasons: [String] = []
        outside.judge(&metrics, &reasons, "outside")
        let (stripes, grey) = Self.measure(inside)
        let columnSpread = Int((stripes.columnSpread * 255).rounded())
        metrics.set("column_spread", columnSpread)
        metrics.set("contrast", Int((stripes.contrast * 255).rounded()))
        let greySpread = Int((grey.spread * 255).rounded())
        metrics.set("grey_spread", greySpread)
        metrics.set("grey_mean", grey.mean.map { String(Int(($0 * 255).rounded())) }.joined(separator: ","))
        let checks: [(String, Bool)] = [
            (
                "each column constant down the glass (spread <= \(Self.reference.columnSpread), Apple's)",
                columnSpread <= Self.reference.columnSpread
            ),
            (
                "grey stays flat (spread <= \(Self.reference.greySpread), Apple's)",
                greySpread <= Self.reference.greySpread
            ),
            ("grey not black", grey.mean.prefix(3).reduce(0, +) > 0.12),
        ]
        reasons += checks.filter { !$0.1 }.map(\.0)
        if !reasons.isEmpty { UISceneTests.saveComposited(inside, to: context.documents, id: id) }
        return reasons.isEmpty ? .pass(metrics) : .fail(LogLine.fitted(reasons), metrics)
    }

    static func measure(_ inside: Raster) -> (Backdrop.Stripes, (spread: Float, mean: [Float])) {
        UISceneTests.measureBackdrop(inside, inset: inside.height / 16)
    }

    static func snapshot(_ context: TestContext) async -> (CompositeCheck, Raster) {
        await UISceneTests.backdropEffectSnapshot(
            context, effect: { UIGlassEffect(style: .regular) }, label: "outside the glass"
        )
    }
}

/// ui.glass while the stripes under the glass and the glass itself move, so the render server captures and blurs a new
/// backdrop for each frame. In every one of the composited frames the glass over the grey must not be black. Each black
/// frame is listed (black=) with its time from the first frame's snapshot (black_at_ms=, frames_ms= the last one's), so
/// it can be found among the render server's command buffers, and saved as black-<frame>.png with the frames either
/// side (frame-<n>.png). encodings= is each frame's encoding (GlassRecording: A regenerated the backdrop pyramid, B
/// reused it, - unrecorded) and black_sig= the first black frame's command buffers (draws/encoders[Llevels]).
struct UIGlassMotionTest: HWTest {
    let id = "ui.glass_motion"
    let name = "UIGlassEffect while its backdrop and the glass move"
    let subsystem = Subsystem.compositor
    static let frames = 24

    func run(_ context: TestContext) async throws -> Outcome {
        let stage = await context.onStage(fullScreen: true) { GlassStage($0) }
        await Snapshots.settle()
        var black: [Int] = []
        var blackAt: [Int] = []
        var darkest: Float = 3
        var saved: [String] = []
        var previous: Raster?
        var saveNext = false
        let started = Date()
        let directory = context.documents.appendingPathComponent("ui").appendingPathComponent(id)
        for frame in 0 ..< Self.frames {
            let composited = await MainActor.run { () -> Raster in
                stage.stripes.transform = CGAffineTransform(translationX: CGFloat(frame % 8) * 8, y: 0)
                stage.glass.transform = CGAffineTransform(translationX: 0, y: CGFloat(frame % 4) * 4)
                return Snapshots.composited(stage.root)
            }
            let level = GlassStage.level(composited)
            darkest = min(darkest, level)
            let isBlack = GlassStage.black(level)
            if isBlack || saveNext {
                try? FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
            }
            if isBlack {
                black.append(frame)
                blackAt.append(Int(Date().timeIntervalSince(started) * 1000))
                if let previous, frame > 0, !black.contains(frame - 1) {
                    saved.append(Self.save(previous, "frame-\(frame - 1).png", directory))
                }
                saved.append(Self.save(composited, "black-\(frame).png", directory))
            } else if saveNext {
                saved.append(Self.save(composited, "frame-\(frame).png", directory))
            }
            saveNext = isBlack
            previous = composited
        }
        await context.clearStage()
        var metrics = Metrics()
        metrics.set("black_frames", black.count)
        metrics.set("frames", Self.frames)
        metrics.set("first_black", black.first ?? -1)
        metrics.set("black", black.isEmpty ? "-" : black.map(String.init).joined(separator: ","))
        metrics.set("black_at_ms", blackAt.isEmpty ? "-" : blackAt.map(String.init).joined(separator: ","))
        metrics.set("frames_ms", Int(Date().timeIntervalSince(started) * 1000))
        metrics.set("darkest", Int((darkest / 3 * 255).rounded()))
        metrics.set("pngs", saved.isEmpty ? "-" : String(saved.joined(separator: ",").prefix(200)))
        return black.isEmpty
            ? .pass(metrics)
            : .fail("\(black.count) of \(Self.frames) frames show the glass over the grey black", metrics)
    }

    static func save(_ picture: Raster, _ name: String, _ directory: URL) -> String {
        try? picture.png()?.place(at: directory.appendingPathComponent(name))
        return name
    }
}

struct UIGlassFirstFrameTest: HWTest {
    let id = "ui.glass_first"
    let name = "UIGlassEffect's first composited frame, over a newly built hierarchy each round"
    let subsystem = Subsystem.compositor
    static let rounds = 6

    func run(_ context: TestContext) async throws -> Outcome {
        var black: [Int] = []
        var darkest: Float = 3
        var saved: [String] = []
        let directory = context.documents.appendingPathComponent("ui").appendingPathComponent(id)
        for round in 0 ..< Self.rounds {
            let result = await GlassRound.run(context)
            darkest = min(darkest, result.level)
            if result.black {
                black.append(round)
                try? FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
                saved.append(UIGlassMotionTest.save(result.picture, "black-\(round).png", directory))
            }
        }
        var metrics = Metrics()
        metrics.set("black_rounds", black.count)
        metrics.set("rounds", Self.rounds)
        metrics.set("black", black.isEmpty ? "-" : black.map(String.init).joined(separator: ","))
        metrics.set("darkest", Int((darkest / 3 * 255).rounded()))
        metrics.set("pngs", saved.isEmpty ? "-" : saved.joined(separator: ","))
        return black.isEmpty
            ? .pass(metrics)
            : .fail("\(black.count) of \(Self.rounds) first frames show the glass over the grey black", metrics)
    }
}

/// pacing.blur_over and pacing.blur_under with Liquid Glass in the blur's place: iOS 27 draws glass under every bar,
/// button and sheet, so it must hold 60 Hz like any other scene.
enum GlassPacing {
    static let over = PacingTest(
        id: "pacing.glass_over", name: "Pacing: a full-screen layer animated over Liquid Glass", probeSize: 48,
        build: UISceneTests.pacingEffectOver(inset: 40) { UIGlassEffect(style: .regular) }
    )

    static let under = PacingTest(
        id: "pacing.glass_under", name: "Pacing: a backdrop moving under Liquid Glass", probeSize: 48,
        build: UISceneTests.pacingEffectUnder(inset: 40) { UIGlassEffect(style: .regular) }
    )
}
