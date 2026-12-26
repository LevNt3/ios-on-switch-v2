import Foundation
import HWTestCore
import HWTestGPU
import HWTestGPUModels
import HWTestKit
import Metal

/// A state that fetches its own colour, by its storage form (the fetch, and the pipeline's blend where it has one, inside
/// the pixel interlock) against its barrier twin (the colour read through the texture unit behind the fetch barrier, the
/// ROP blending), both forced through the facade's probe channel (fetch_rungs.h): the twin a triangle at a time
/// (twin1) and as one draw behind one barrier (twinw). Per state, keyed by its program's size: worst_<arm>_<scene> the
/// largest difference in codes from the storage form's colour, on convex quads (CAStateSweep's strip and rectangle), a
/// strip folded back over its first triangle and a quad crossing w = 0 under perspective; us_<arm>_<target>_<quads> one
/// draw's GPU time from the facade's stamps, `quads` overlapping full-target quads into 64x64 or 1280x720. twins= the
/// draws the facade counted on a twin. verdict=PASS: twin1 within the bound everywhere and twinw within it on the convex
/// quads, every forced draw counted; the folded quad's twinw difference is the measurement's proof that it sees a
/// draw's own triangles out of order (folded_seen). The rule arm forces nothing, so rule fetch.twin (twin_rule.h)
/// picks the form: the scenes again over 64x64 against the storage form there (worst_rule_<scene>), us_rule_* beside
/// us_storage_*, rule_twins= the draws the facade counted on the twin by that rule and rule_free= those a fetch-free
/// rung took first (every rule arm draw is a shape and area the twin rule takes), and verdict=PASS also needs those
/// within the bound, all counted and none slower than the storage form. The bound's shapes are measured, not judged:
/// mesh<size>_<n>_<state> and quad<size>_<n>_<state> are one draw's GPU time as storage/twin1/rule in us and the form
/// the rule took (s or t), n triangles as a mesh over about 5% of the target (BlendTwinScene.mesh) or as n/2 overlapping
/// full quads, at 720p (4-32) and 256x256 (8, 32), where the rule's area threshold is read from. Debug builds only (the
/// probe channel).
struct BlendTwinTest: HWTest {
    let id = "gpu.gm20b.blend_twin"
    let name = "Storage form against barrier twin: codes, ordering and GPU time of Core Animation's fetching states"
    let subsystem = Subsystem.metal
    var timeout: TimeInterval { 600 }

    static let bound = 2
    static let draws = 8
    static let runs = 5

    /// The program sizes the comparison is about: a small pipeline-blended state (its colour matrix on the destination),
    /// the colour-matrix fragment blend, and harmony (iOS 17's QuartzCore only)
    static let states: [(label: String, key: String)] = [
        ("PBGRABdinXm_Tc3bA2Xhf_Idst", "small"), ("PBGRAXmw_TimgBvcmA3Xhf_Isrc", "vcm"),
        ("PBGRABaddXm_ThrmA2Xhf", "harmony"),
    ]
    static let arms: [(rung: Int, name: String)] = [
        (BlendTwinScene.twinTriangles, "twin1"), (BlendTwinScene.twinWhole, "twinw"),
    ]
    static let sizes: [(name: String, width: Int, height: Int, quads: [Int])] = [
        ("64", 64, 64, [1, 4, 16]), ("720p", 1280, 720, [1]),
    ]
    static let rule = 0
    static let ruleSide = 64
    static let shapes: [(name: String, width: Int, height: Int, triangles: [Int])] = [
        ("720p", 1280, 720, [4, 8, 16, 32]), ("256", 256, 256, [8, 32]),
    ]

    func run(_ context: TestContext) async throws -> Outcome {
        let gpu = try FacadeRun.device()
        guard let statesURL = Bundle.main.url(forResource: "ca_states", withExtension: "log"),
              let text = try? String(contentsOf: statesURL, encoding: .utf8)
        else { return .fail("ca_states.log is not in the app's bundle") }
        let keys = Dictionary(uniqueKeysWithValues: Self.states.map { ($0.label, $0.key) })
        let lines = CAStateSweep.states(text, everyState: true).filter { keys[$0.shortLabel] != nil }
        if lines.isEmpty { return .skip("this QuartzCore makes none of the states") }
        let library = try gpu.device.makeLibrary(URL: CAState.library)
        var metrics = Metrics()
        var failures: [String] = []
        var unseen: [String] = []
        let before = GM20BFacade.counters(of: gpu.device)["fetch_blend_twin"] ?? 0
        let ruleKeys = ["fetch_twin_rule", "fetch_rung2", "fetch_rung3"]
        let ruleBefore = ruleKeys.map { GM20BFacade.counters(of: gpu.device)[$0] ?? 0 }
        var forcedDraws = 0
        var ruleDraws = 0
        var slower: [String] = []
        for line in lines {
            let key = keys[line.shortLabel]!
            guard let colour = line.colors.sorted(by: { $0.index < $1.index }).firstIndex(where: { $0.writeMask != 0 })
            else { continue }
            let scenes: [(name: String, draws: [[CAState.Vertex]])] = [
                ("convex", BlendTwinScene.convex()), ("folded", BlendTwinScene.folded()),
                ("perspective", BlendTwinScene.perspectiveCrossing()),
            ]
            for scene in scenes {
                let draw = {
                    try await BlendTwinScene.bytes(line, colour: colour, draws: scene.draws, library: library, gpu: gpu)
                }
                guard let storage = try await FetchRungScene.forcing(BlendTwinScene.storage, gpu.device, draw) else {
                    return .skip(GM20BFacade.missing("switchMetalProbeFetchRung:", on: gpu.device))
                }
                for arm in Self.arms {
                    guard let twin = try await FetchRungScene.forcing(arm.rung, gpu.device, draw) else { continue }
                    forcedDraws += scene.draws.count
                    let (worst, differing) = FetchRungScene.difference(storage.1, twin.1)
                    metrics.set("worst_\(arm.name)_\(scene.name)_\(key)", worst)
                    metrics.set("differing_\(arm.name)_\(scene.name)_\(key)", differing)
                    let mustHold = arm.rung == BlendTwinScene.twinTriangles || scene.name == "convex"
                    if mustHold && worst > Self.bound { failures.append("\(key) \(arm.name) \(scene.name)") }
                    if arm.rung == BlendTwinScene.twinWhole && scene.name == "folded" && worst <= Self.bound {
                        unseen.append(key)
                    }
                }
                let side = Self.ruleSide
                let ruled = {
                    try await BlendTwinScene.bytes(
                        line, colour: colour, draws: scene.draws, library: library, gpu: gpu, width: side, height: side
                    )
                }
                guard let storage64 = try await FetchRungScene.forcing(BlendTwinScene.storage, gpu.device, ruled),
                      let byRule = try await FetchRungScene.forcing(Self.rule, gpu.device, ruled)
                else { continue }
                ruleDraws += scene.draws.count
                let (worst, differing) = FetchRungScene.difference(storage64.1, byRule.1)
                metrics.set("worst_rule_\(scene.name)_\(key)", worst)
                metrics.set("differing_rule_\(scene.name)_\(key)", differing)
                if worst > Self.bound { failures.append("\(key) rule \(scene.name)") }
            }
            for size in Self.sizes {
                for quads in size.quads {
                    var times: [String: Double] = [:]
                    let arms =
                        [(BlendTwinScene.storage, "storage")] + Self.arms.map({ ($0.rung, $0.name) }) + [
                            (Self.rule, "rule"),
                        ]
                    for (rung, arm) in arms {
                        let us = try await FetchRungScene.forcing(rung, gpu.device) {
                            try await BlendTwinScene.microseconds(
                                line, quads: quads, width: size.width, height: size.height, library: library, gpu: gpu,
                                draws: Self.draws, runs: Self.runs
                            )
                        }
                        if rung == Self.rule {
                            ruleDraws += Self.draws * (Self.runs + 1)
                        } else if rung != BlendTwinScene.storage {
                            forcedDraws += Self.draws * (Self.runs + 1)
                        }
                        times[arm] = (us ?? nil) ?? 0
                        metrics.set("us_\(arm)_\(size.name)_\(quads)_\(key)", times[arm]!, digits: 1)
                    }
                    if !(times["rule"]! > 0 && times["rule"]! < times["storage"]!) {
                        slower.append("\(size.name)_\(quads)_\(key)")
                    }
                }
            }
            for shape in Self.shapes {
                for triangles in shape.triangles {
                    let kinds = [
                        ("mesh", BlendTwinScene.mesh(triangles)), ("quad", BlendTwinScene.overlapping(triangles / 2)),
                    ]
                    for (kind, vertices) in kinds {
                        var us: [Double] = []
                        var took = "s"
                        for rung in [BlendTwinScene.storage, BlendTwinScene.twinTriangles, Self.rule] {
                            let ruleTwins = GM20BFacade.counters(of: gpu.device)["fetch_twin_rule"] ?? 0
                            let time = try await FetchRungScene.forcing(rung, gpu.device) {
                                try await BlendTwinScene.microseconds(
                                    line, vertices: vertices, width: shape.width, height: shape.height,
                                    library: library, gpu: gpu, draws: Self.draws, runs: Self.runs
                                )
                            }
                            us.append((time ?? nil) ?? 0)
                            let after = GM20BFacade.counters(of: gpu.device)["fetch_twin_rule"] ?? 0
                            if rung == Self.rule && after > ruleTwins { took = "t" }
                        }
                        let times = String(format: "%.1f/%.1f/%.1f", us[0], us[1], us[2])
                        metrics.set("\(kind)\(shape.name)_\(triangles)_\(key)", "\(times):\(took)")
                    }
                }
            }
        }
        let counters = GM20BFacade.counters(of: gpu.device)
        let twins = (counters["fetch_blend_twin"] ?? 0) - before
        let ruleTaken = zip(ruleKeys, ruleBefore).map { (counters[$0.0] ?? 0) - $0.1 }
        let ruleTwins = ruleTaken[0], ruleFree = ruleTaken[1] + ruleTaken[2]
        metrics.set("twins", twins)
        metrics.set("forced_draws", forcedDraws)
        metrics.set("rule_twins", ruleTwins)
        metrics.set("rule_free", ruleFree)
        metrics.set("rule_draws", ruleDraws)
        metrics.set("states", lines.count)
        metrics.set("folded_seen", unseen.isEmpty ? "all" : "not:" + unseen.joined(separator: ","))
        let counted = twins >= forcedDraws && ruleTwins + ruleFree >= ruleDraws
        let verdict = failures.isEmpty && unseen.isEmpty && counted && slower.isEmpty ? "PASS" : "FAIL"
        metrics.set("verdict", verdict)
        if !failures.isEmpty { metrics.set("beyond", failures.joined(separator: ",")) }
        if !slower.isEmpty { metrics.set("rule_slower", slower.joined(separator: ",")) }
        if verdict == "PASS" { return .pass(metrics, proof: gpu.proof) }
        let uncounted =
            "the facade drew \(twins) of \(forcedDraws) forced and \(ruleTwins) of \(ruleDraws) rule draws on a twin"
        let why =
            !failures.isEmpty
                ? "a twin beyond the bound"
                : !unseen.isEmpty
                ? "the folded quad showed no difference on the whole twin draw"
                : !counted ? uncounted : "the rule's form was not faster than the storage form"
        return .fail(why, metrics)
    }
}
