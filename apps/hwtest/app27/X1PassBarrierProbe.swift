import Foundation
import HWTestCore
import HWTestGPU
import Metal

/// barrier.pass_pixel (plan plan_hazard.cpp CrossPassPixel): between pass A, which renders into a target, and
/// pass B, which samples it, the tiled flush A ends with and PIXEL_SHADER_BARRIER with its pixel-ordered texture
/// invalidate (0x0f74) order B's reads after A's writes, with no WAIT_FOR_IDLE or shader-cache flush. Each trial is A
/// then B in one command buffer, eight a batch; the targets rotate between two, so a read too early, or through a
/// texture cache still holding the last trial's lines, copies another seed's texels. Arms: control (today's
/// switch_gm20b_pass_barrier, run until every seed the cell's trials use has its reference; nothing judges its later
/// trials), pixel (the
/// planner's form), none (no barrier: the arm that shows a cell can see the
/// hazard), each with today's engine changes and job entry; rule forces nothing, so production's rules pick every barrier
/// (pass_hazard.h: the pixel barrier only where every dependency is a cell this line held), rule_passes= the passes
/// it opened with the pixel barrier, and a cell where rule read other texels than control fails the line. Cells: format x
/// layout x read shape x size. 0x1288 in place of 0x0f74 after the barrier is never sent: F-v1
/// read it wrong in every 64 x 64 cell (bgra8_bl_same_s 623 of 1,008 trials). Run All runs `quick` trials an arm a
/// cell, and a cell whose none arm never differed in them reads blind, never held; a clean claim there is PASS_QUICK,
/// not proof. Long runs (LongRuns) run each cell's `trials` within its `seconds` (the 64 x 64 cells' four times T-v2's, the F-v1 count). none_cells= each cell's none
/// trials and how many differed.
enum X1PassBarrierProbe {
    static let probe = X1Probe(
        id: "gpu.x1.pass_pixel_barrier",
        name: "A pixel barrier between passes orders a pass's samples after the last's",
        probe: "barrier.pass_pixel", timeout: 600, body: run
    )

    static let arms = [
        ("control", "pass=today switch=today entry=today"), ("pixel", "pass=pixel switch=today entry=today"),
        ("none", "pass=none switch=today entry=today"), ("rule", ""),
    ]
    static let batch = 8
    static let seeds = 16
    static let quick = ["s": 64, "m": 32, "f": 8]

    enum Shape: String {
        case same, stride, flip, pyramid, mip, waw
    }

    struct Cell {
        let format: MTLPixelFormat
        let layout: BarrierKit.Layout
        let shape: Shape
        let width: Int, height: Int
        let trials: Int
        let seconds: Double

        var size: String { width == 1280 ? "f" : width == 64 ? "s" : "m" }
        var target: Int { LongRuns.on ? trials : X1PassBarrierProbe.quick[size] ?? trials }
    }

    static var cells: [Cell] {
        var out: [Cell] = []
        for format in [MTLPixelFormat.bgra8Unorm, .rgba16Float] {
            for shape in [Shape.same, .stride, .flip, .pyramid] {
                out.append(
                    Cell(
                        format: format, layout: .blockLinear, shape: shape, width: 64, height: 64, trials: 1504,
                        seconds: 6.5
                    )
                )
                out.append(
                    Cell(
                        format: format, layout: .blockLinear, shape: shape, width: 320, height: 180,
                        trials: 1504, seconds: shape == .stride ? 11 : 3.2
                    )
                )
            }
            out.append(
                Cell(
                    format: format, layout: .blockLinear, shape: .same, width: 1280, height: 720,
                    trials: 600, seconds: 9.5
                )
            )
            out.append(
                Cell(
                    format: format, layout: .blockLinear, shape: .stride, width: 1280, height: 720,
                    trials: 600, seconds: 29
                )
            )
            out.append(
                Cell(
                    format: format, layout: .blockLinear, shape: .pyramid, width: 1280, height: 720,
                    trials: 600, seconds: 7.2
                )
            )
            out.append(
                Cell(
                    format: format, layout: .blockLinear, shape: .waw, width: 1280, height: 720,
                    trials: 600, seconds: 9.5
                )
            )
            for layout in [BarrierKit.Layout.pitch, .compressed] {
                for shape in [Shape.same, .pyramid] {
                    out.append(
                        Cell(
                            format: format, layout: layout, shape: shape, width: 320, height: 180,
                            trials: 1504, seconds: 3.2
                        )
                    )
                }
            }
            for shape in [Shape.same, .pyramid] {
                out.append(
                    Cell(
                        format: format, layout: .compressed, shape: shape, width: 1280, height: 720,
                        trials: 600, seconds: 9.5
                    )
                )
            }
            out.append(
                Cell(
                    format: format, layout: .blockLinear, shape: .mip, width: 320, height: 180, trials: 1504,
                    seconds: 3.2
                )
            )
            out.append(
                Cell(
                    format: format, layout: .blockLinear, shape: .waw, width: 320, height: 180, trials: 1504,
                    seconds: 3.2
                )
            )
        }
        for (width, height, trials, seconds) in [(64, 64, 1504, 5.0), (320, 180, 1504, 3.2), (1280, 720, 600, 9.5)] {
            out.append(
                Cell(
                    format: .depth32Float, layout: .blockLinear, shape: .same, width: width, height: height,
                    trials: trials, seconds: seconds
                )
            )
        }
        return out
    }

    /// Pass A's extra work per texel, rotating per trial. T-v2's none arm fired in 16 cells and was blind in 14, all of
    /// them 320 x 180 or larger, where B's taps meet texels A finished long before: there A spins up to three times longer
    static func spinLadder(_ cell: Cell) -> [Int] {
        switch cell.size {
        case "s": return [0, 6, 34, 80]
        case "m": return [0, 12, 60, 240]
        default: return [0, 12, 60, 240]
        }
    }

    static func run(_ gpu: GPU) async throws -> ProbeFinding {
        let journal = ProbeJournal(probe: "gpu.x1.pass_pixel_barrier")
        var ledger = ProbeLedger()
        var skipped: [String] = []
        var controlVsCpu = 0
        var kits: [MTLPixelFormat: BarrierKit] = [:]
        for (index, cell) in cells.enumerated() {
            let kit = try kits[cell.format] ?? BarrierKit(gpu, cell.format)
            kits[cell.format] = kit
            let name = "\(kit.name)_\(cell.layout.rawValue)_\(cell.shape.rawValue)_\(cell.size)"
            guard let work = try CellWork(kit, cell) else {
                skipped.append(name)
                continue
            }
            journal.starting("\(name) arms=\(arms.map(\.0).joined(separator: "/"))")
            var references: [Int: [UInt8]] = [:]
            let started = Date()
            let plan = IterationPlan(cells: arms.count, target: cell.target, batch: batch)
            var trial = [Int](repeating: 0, count: arms.count)
            for step in plan.order {
                if Date().timeIntervalSince(started) > cell.seconds && step.cell == 0 { break }
                let (arm, forms) = arms[step.cell]
                if arm == "control" && references.count == seeds { continue }
                if arm == "none" && !ledger.tally(name, arm).clean && step.round > 4 { continue }
                let first = trial[step.cell]
                let trialSeeds = (0 ..< batch).map { probeSeed(trial: first + $0, cell: index, seeds: seeds) }
                let spins = (0 ..< batch).map { spinLadder(cell)[(first + $0) % 4] }
                let ran = try await gpu.run(forms: forms) { commands in
                    work.encode(commands, seeds: trialSeeds, spins: spins)
                }
                var tally = ledger.tally(name, arm)
                for k in 0 ..< batch {
                    let got = kit.tile(work.readback, k)
                    let seed = trialSeeds[k]
                    if arm == "control" {
                        if references[seed] == nil {
                            references[seed] = Array(got)
                            if let expected = work.expected(seed: seed), !expected.elementsEqual(got) {
                                controlVsCpu += 1
                            }
                        }
                    }
                    guard let want = references[seed] else { continue }
                    want.withUnsafeBytes {
                        tally.compare(
                            got, $0, trial: first + k, width: BarrierKit.tile, bytesPerTexel: kit.bytesPerTexel
                        )
                    }
                }
                trial[step.cell] += batch
                ledger.store(name, arm, tally, ran)
            }
        }
        var finding = ledger.finding(
            relaxed: ["pixel", "rule"], none: "none", control: "control",
            takenKey: "passes", rule: "barrier.pass_pixel"
        )
        if ledger.failed("rule", none: "none") > 0 {
            finding.verdict = .fail
            finding.note = "production's pass barriers read other texels than today's"
        }
        finding.metrics.set("none_cells", ledger.cellSummary("none"))
        finding.metrics.set("control_vs_cpu", controlVsCpu)
        finding.metrics.set("skipped", skipped.isEmpty ? "-" : skipped.joined(separator: ","))
        if controlVsCpu > 0 {
            finding.verdict = .inconclusive
            finding.note = "the control's reads are not the CPU's reading of the pattern"
        }
        finding.quick(unless: LongRuns.on)
        return finding
    }

    /// One cell's targets and what a batch of trials draws through them.
    struct CellWork {
        let kit: BarrierKit
        let cell: Cell
        let targets: [MTLTexture]
        let views: [MTLTexture]
        let levels: [MTLTexture]
        let mipViews: [[MTLTexture]]
        let atlas: MTLTexture
        let readback: MTLBuffer

        init?(_ kit: BarrierKit, _ cell: Cell) throws {
            self.kit = kit
            self.cell = cell
            var targets: [MTLTexture] = []
            var mipViews: [[MTLTexture]] = []
            for _ in 0 ..< 2 {
                if cell.shape == .mip {
                    let descriptor = MTLTextureDescriptor.texture2D(
                        kit.format,
                        cell.width,
                        cell.height,
                        mipmapped: true,
                        usage: [.renderTarget, .shaderRead],
                        storage: .private,
                        mipmaps: 4
                    )
                    guard let t = kit.gpu.device.makeTexture(descriptor: descriptor) else { return nil }
                    targets.append(t)
                    var perTarget: [MTLTexture] = []
                    for l in 0 ..< 4 {
                        guard let v = t.makeTextureView(
                            pixelFormat: kit.format, textureType: .type2D, levels: l ..< (l + 1), slices: 0 ..< 1
                        ) else { return nil }
                        perTarget.append(v)
                    }
                    mipViews.append(perTarget)
                } else {
                    guard let t = try kit.target(cell.width, cell.height, cell.layout) else { return nil }
                    targets.append(t)
                }
            }
            self.targets = targets
            self.mipViews = mipViews
            views = cell.shape == .waw ? targets.compactMap { $0.makeTextureView(pixelFormat: kit.format) } : []
            var levels: [MTLTexture] = []
            if cell.shape == .pyramid {
                var (w, h) = (cell.width, cell.height)
                for _ in 0 ..< 3 {
                    (w, h) = (max(1, w / 2), max(1, h / 2))
                    levels.append(try kit.gpu.texture(kit.format, w, h, usage: [.renderTarget, .shaderRead]))
                }
            }
            self.levels = levels
            atlas = try kit.atlas(X1PassBarrierProbe.batch)
            readback = try kit.gpu.buffer(kit.tileBytes * X1PassBarrierProbe.batch)
        }

        /// The tap's base and step for the cell's shape over a source of width x height
        func taps(_ width: Int, _ height: Int) -> (SIMD2<Int32>, SIMD2<Int32>) {
            let t = BarrierKit.tile
            let stride = SIMD2<Int32>(Int32(max(1, width / t)), Int32(max(1, height / t)))
            switch cell.shape {
            case .same, .waw: return (SIMD2(Int32(max(0, width - t)), Int32(max(0, height - t))), SIMD2(1, 1))
            case .stride:
                // The last tap is the bottom-right texel, which pass A writes last: from the top-left the taps end
                // short of A's last strip at 320 x 180 and 1280 x 720 and never meet the hazard.
                let end = SIMD2<Int32>(Int32(width - 1), Int32(height - 1)) &- stride &* Int32(t - 1)
                return (SIMD2(max(0, end.x), max(0, end.y)), stride)
            case .pyramid, .mip: return (SIMD2(0, 0), stride)
            case .flip: return (SIMD2(Int32(width - 1), Int32(height - 1)), SIMD2<Int32>(0, 0) &- stride)
            }
        }

        func encode(_ commands: MTLCommandBuffer, seeds: [Int], spins: [Int]) {
            for (k, seed) in seeds.enumerated() {
                let target = targets[k % 2]
                kit.seed(commands, target, seed: seed, spin: spins[k])
                var source = target
                if cell.shape == .waw, k % 2 < views.count {
                    let t = BarrierKit.tile
                    kit.seed(
                        commands, views[k % 2], seed: seed ^ 0x5555, spin: 0,
                        window: (cell.width - t, cell.height - t, cell.width, cell.height)
                    )
                }
                if cell.shape == .mip, k % 2 < mipViews.count {
                    let chainViews = mipViews[k % 2]
                    for l in 1 ..< chainViews.count {
                        let pass = BarrierKit.pass(target)
                        pass.colorAttachments[0].level = l
                        let encoder = commands.makeRenderCommandEncoder(descriptor: pass)!
                        encoder.setRenderPipelineState(kit.box)
                        encoder.setFragmentTexture(chainViews[l - 1], index: 0)
                        var corners = GPU.fullScreen
                        encoder.setVertexBytes(&corners, length: 64, index: 0)
                        encoder.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4)
                        encoder.endEncoding()
                    }
                    source = chainViews[chainViews.count - 1]
                }
                for level in levels {
                    kit.level(commands, source, into: level)
                    source = level
                }
                let (base, step) = taps(source.width, source.height)
                kit.tap(commands, source, into: atlas, index: k, base: base, step: step)
            }
            kit.readback(commands, atlas, into: readback)
        }

        /// The CPU's reading where the tile copies texels of one seed's pattern
        func expected(seed: Int) -> [UInt8]? {
            guard cell.shape != .pyramid && cell.shape != .mip && cell.shape != .waw else { return nil }
            let (base, step) = taps(cell.width, cell.height)
            return kit.expectedTap(seed: seed, base: base, step: step, width: cell.width, height: cell.height)
        }
    }
}
