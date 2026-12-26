import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import Metal
import QuartzCore
import UIKit

/// One client's raw channel killed while other clients render: this process's channel runs a deliberately illegal
/// method in a scratch command buffer, committed right behind eight others and ahead of eight committed once it failed,
/// all on one queue. Two bench raw devices (each a connection and channel of its own) work throughout, read back against
/// their fill (RecoverBystander): one on the 2D engine, one through the copy engine. A probe layer another bench raw
/// device fills shows that the compositor kept presenting. Exactly the poisoned command buffer fails, the eight before
/// it keep their completion and bytes, the eight after it complete on the channel made again, neither bystander sees an
/// error or a kill (its reopen), the GR one no gap past the bound, and this channel one reopen. The poisoned command
/// buffer is the process's only failure, with no predicate (error:none: the kernel's kill names none; failed_cbs=,
/// failed_why=). kill_ms= from the end of the command buffer before the poisoned one to the
/// poisoned one's failed end: the app's view of GR's error to the kernel's "channel killed" line.
struct RecoverKillOneTest: HWTest {
    let id = "gpu.recover.kill_one"
    let name = "A killed raw channel: others render on, raw comes back, only the poisoned command buffer fails"
    let subsystem = Subsystem.metal
    var timeout: TimeInterval { 45 }

    static let around = 8, slice = 4096
    static let gapBoundMs = 100.0
    // MAXWELL_B SET_ALPHA_CIRCULAR_BUFFER_SIZE: GM20B traps it as a software method (L4T's nvgpu emulates it in
    // gr_gm20b_handle_sw_method); nouveau's GR interrupt reports it ILLEGAL_MTHD and the kernel kills the channel
    static let illegalMethod = 0x02dc, illegalValue = 0x800

    func run(_ context: TestContext) async throws -> Outcome {
        let gpu = try FacadeRun.device()
        try Self.settle(gpu)
        let start = GM20BFacade.counters(of: gpu.device)
        guard start["reopen_us"] != nil else { return .skip(GM20BFacade.missing("reopen_us", on: gpu.device)) }
        let bystander: RecoverBystander
        let copier: RecoverBystander
        let probeBench: BenchRunner
        do {
            bystander = try RecoverBystander(try BenchRunner.open())
            copier = try RecoverBystander(try BenchRunner.open(), on: .copy)
            probeBench = try BenchRunner.open()
        } catch {
            return .fail("a bench raw device did not open: \(error)")
        }
        let compositor = try await RecoverCompositorProbe.stageAndWarmUp(
            context, device: gpu.device, bench: probeBench, bystanders: [bystander, copier]
        )

        let ring = try gpu.buffer((2 * Self.around + 1) * Self.slice)
        let scratch = try gpu.texture(.bgra8Unorm, 16, 16, usage: [.shaderRead])
        let ends = CompletionTimes()
        let before = try (0 ..< Self.around).map { try fill(gpu, ring, slot: $0, ends) }
        let (poisoned, refusal) = try poison(gpu, ring, slot: Self.around, scratch, ends)
        let killDone = await ends.wait(before + [poisoned], seconds: 10)
        let after = try (0 ..< Self.around).map { try fill(gpu, ring, slot: Self.around + 1 + $0, ends) }
        let afterDone = await ends.wait(after, seconds: 10)
        try await Task.sleep(nanoseconds: 300_000_000)

        let bystanderStopped = bystander.stop(seconds: 5)
        let copierStopped = copier.stop(seconds: 5)
        let probeReport = await RecoverCompositorProbe.stopAndClear(compositor, context)
        let end = GM20BFacade.counters(of: gpu.device)

        let bytes = UnsafeRawBufferPointer(start: ring.contents(), count: ring.length)
        let kept = { (slots: Range<Int>) in
            slots.filter { slot in
                bytes[(slot * Self.slice) ..< ((slot + 1) * Self.slice)].allSatisfy { $0 == UInt8(slot + 1) }
            }.count
        }
        let beforeOK = before.filter { $0.status == .completed && $0.error == nil }.count
        let afterOK = after.filter { $0.status == .completed && $0.error == nil }.count
        let beforeKept = kept(0 ..< Self.around)
        let afterKept = kept((Self.around + 1) ..< (2 * Self.around + 1))
        let delta = { (key: String) in (end[key] ?? 0) - (start[key] ?? 0) }
        let recoverMs = ends.millisecondsBetween(poisoned, after.last)
        let killMs = ends.millisecondsBetween(before.last ?? poisoned, poisoned)
        let paths = Set((before + after).map(GM20BFacade.path(of:)))

        var metrics = Metrics()
        metrics.set("killed", poisoned.status == .error)
        metrics.set("before_ok", "\(beforeOK)/\(Self.around)")
        metrics.set("after_ok", "\(afterOK)/\(Self.around)")
        bystander.recordMetrics(&metrics, prefix: "bystander_")
        copier.recordMetrics(&metrics, prefix: "ce_bystander_")
        probeReport.recordMetrics(&metrics, gapBoundMs: Self.gapBoundMs, includeFirstError: true)
        metrics.set("reopens", delta("reopens"))
        var own = PathTally()
        for buffer in before + [poisoned] + after { own.add(GM20BFacade.path(of: buffer)) }
        let failed = FailedCounts.judged(before: start, after: end, expecting: ["none": 1], own: own, &metrics)
        metrics.set("reopen_us", end["reopen_us"] ?? 0)
        metrics.set("recover_ms", recoverMs, digits: 1)
        metrics.set("kill_ms", killMs, digits: 1)
        metrics.set("poisoned_path", GM20BFacade.path(of: poisoned))
        metrics.set("poisoned_error", (poisoned.error as NSError?).map { "\($0.code)" } ?? "none")
        metrics.set("before_bytes", beforeKept)
        metrics.set("after_bytes", afterKept)
        metrics.set("paths", String(paths.sorted().joined(separator: ",").prefix(80)))
        if let refusal { return .fail("the illegal method was refused: \(refusal)", metrics) }
        if poisoned.status == .completed && delta("reopens") == 0 {
            return .fail("the illegal method did not kill the channel: b197 0x02dc completed, no reopen", metrics)
        }
        return .judged(
            [
                ("every command buffer ended (none hung)", killDone && afterDone),
                (
                    "the poisoned command buffer failed, error:none",
                    poisoned.status == .error && GM20BFacade.path(of: poisoned) == "error:none"
                ),
                failed,
                (
                    "the ones before it kept their completion and bytes",
                    beforeOK == Self.around && beforeKept == Self.around
                ),
                (
                    "the ones after it completed raw",
                    afterOK == Self.around && afterKept == Self.around && paths == ["gm20b"]
                ),
                ("the kernel's kill made one reopen of this channel (\(delta("reopens")))", delta("reopens") == 1),
                bystander.errorCheck(stopped: bystanderStopped),
                copier.errorCheck(stopped: copierStopped),
                ("\(bystander.role.rawValue) never waited past the bound", bystander.gapMs <= Self.gapBoundMs),
                probeReport.presentCheck(gapBoundMs: Self.gapBoundMs),
                probeReport.fillCheck,
            ], metrics
        )
    }

    func fill(_ gpu: GPU, _ ring: MTLBuffer, slot: Int, _ ends: CompletionTimes) throws -> MTLCommandBuffer {
        guard let commands = gpu.queue.makeCommandBuffer(), let blit = commands.makeBlitCommandEncoder() else {
            throw TestFailure("no command buffer")
        }
        blit.fill(buffer: ring, range: (slot * Self.slice) ..< ((slot + 1) * Self.slice), value: UInt8(slot + 1))
        blit.endEncoding()
        ends.track(commands)
        commands.commit()
        return commands
    }

    /// A fill whose blit encoder ends with the illegal method (TegraGM20BMetalProbe.mm switchMetalProbeEngine:); the refusal
    /// where the facade took none
    func poison(
        _ gpu: GPU, _ ring: MTLBuffer, slot: Int, _ scratch: MTLTexture, _ ends: CompletionTimes
    ) throws
        -> (MTLCommandBuffer, String?)
    {
        guard let commands = gpu.queue.makeCommandBuffer(), let blit = commands.makeBlitCommandEncoder() else {
            throw TestFailure("no command buffer")
        }
        blit.fill(buffer: ring, range: (slot * Self.slice) ..< ((slot + 1) * Self.slice), value: UInt8(slot + 1))
        let selector = NSSelectorFromString("switchMetalProbeEngine:")
        let op: NSDictionary = [
            "kind": "method", "method": Self.illegalMethod, "value": Self.illegalValue, "written": scratch,
        ]
        let refusal: String? =
            (commands as AnyObject).responds(to: selector)
            ? (commands as AnyObject).perform(selector, with: op)?.takeUnretainedValue() as? String
            : "the command buffer has no raw probe channel"
        blit.endEncoding()
        ends.track(commands)
        commands.commit()
        return (commands, refusal)
    }
}

/// When each tracked command buffer ended (its completed handler), and a wait for a set of them bounded by a timeout,
/// so a command buffer that never ends fails the test instead of hanging it
final class CompletionTimes: @unchecked Sendable {
    private let lock = NSLock()
    private var ended: [ObjectIdentifier: UInt64] = [:]
    private var waiting: (Set<ObjectIdentifier>, Waiter<Bool>)?

    func track(_ buffer: MTLCommandBuffer) {
        let key = ObjectIdentifier(buffer)
        buffer.addCompletedHandler { [self] _ in
            lock.lock()
            ended[key] = DispatchTime.now().uptimeNanoseconds
            let done = waiting.map { $0.0.isSubset(of: Set(ended.keys)) } ?? false
            let waiter = done ? waiting?.1 : nil
            lock.unlock()
            waiter?.resume(true)
        }
    }

    func wait(_ buffers: [MTLCommandBuffer], seconds: Double) async -> Bool {
        let keys = Set(buffers.map(ObjectIdentifier.init))
        let waiter = Waiter<Bool>()
        lock.lock()
        waiting = (keys, waiter)
        let done = keys.isSubset(of: Set(ended.keys))
        lock.unlock()
        if done { waiter.resume(true) }
        return await waiter.wait(timeout: seconds) == true
    }

    func millisecondsBetween(_ first: MTLCommandBuffer, _ last: MTLCommandBuffer?) -> Double {
        lock.lock()
        defer { lock.unlock() }
        guard let last, let from = ended[ObjectIdentifier(first)], let to = ended[ObjectIdentifier(last)], to >= from
        else { return 0 }
        return Double(to - from) / 1e6
    }
}
