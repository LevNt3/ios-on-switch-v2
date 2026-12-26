import Foundation
import HWTestCore
import HWTestKit

/// system.dispatch_sync with locationd's waiters as its crash reports show them: workqueue threads draining a silo's
/// own serial queue (a workloop of its own) that dispatch_sync into another workloop's hierarchy, the cohort. Such a
/// waiter is the bound servicer of one kqworkloop while it waits in kevent_id(NOTE_WL_SYNC_WAIT) on another, a kernel
/// path system.dispatch_sync's plain threads and system.workloop_sync's probe never take.
struct DispatchSyncWorkloopTest: HWTest {
    let id = "system.dispatch_sync_workloops"
    let name = "dispatch_sync waiters that are workloop threads, into another workloop's serial hierarchy"
    let subsystem = Subsystem.system
    var timeout: TimeInterval { 150 }

    static let (homes, iterations, asyncEvery, rounds) = (8, 1_500, 8, 4)

    func run(_ context: TestContext) async throws -> Outcome {
        let homes = (0 ..< Self.homes).map {
            DispatchQueue(label: "com.brunostjohn.switch.hwtest.home\($0)", qos: .userInitiated)
        }
        return SyncHierarchy(silos: Self.homes).exercise(
            rounds: Self.rounds, roundKey: "rounds", workers: Self.homes, workerKey: "homes",
            iterations: Self.iterations, asyncEvery: Self.asyncEvery,
            roundCheck: "every round finished, each within 60 s"
        ) { Self.round($0, homes) }
    }

    /// One round: each home queue's block syncs onto its silo `iterations` times; whether every block finished.
    static func round(_ hierarchy: SyncHierarchy, _ homes: [DispatchQueue]) -> Bool {
        let group = DispatchGroup()
        for (index, home) in homes.enumerated() {
            home.async(group: group) { hierarchy.driveSilo(index, iterations: iterations, asyncEvery: asyncEvery) }
        }
        return group.wait(timeout: .now() + 60) == .success
    }
}
