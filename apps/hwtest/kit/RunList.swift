import Foundation
import HWTestCore

/// Each row is observed on its own, so a test's result redraws its row, not the list. Changed on the main thread only.
final class RowState: ObservableObject, Identifiable {
    static let summaryMetricLimit = 8

    let test: any HWTest
    let subtitle: String
    @Published var record: TestRecord? {
        didSet {
            metricsSummary = Self.formatMetricsSummary(record?.outcome.metrics)
        }
    }
    @Published var running = false
    @Published var started: Date?
    private(set) var metricsSummary = ""

    var id: String { test.id }

    init(test: any HWTest) {
        self.test = test
        self.subtitle = test.id + (test.interactive ? " · interactive" : "")
    }

    static func formatMetricsSummary(_ metrics: Metrics?) -> String {
        guard let metrics, !metrics.keys.isEmpty else { return "" }
        let ordered = metrics.ordered
        let head = ordered.prefix(summaryMetricLimit).map { "\($0.0)=\($0.1.logText)" }.joined(separator: "  ")
        let extra = ordered.count - summaryMetricLimit
        return extra > 0 ? "\(head)  +\(extra) more" : head
    }
}

/// Throttled UI snapshot updated by `advance` at test boundaries (never mid-test): while a run goes, rapid
/// completions coalesce behind a single publication so SwiftUI does not re-diff on every test boundary (suite.harness).
@MainActor
final class RunList: ObservableObject {
    static let shown = 6
    static let publishInterval: CFTimeInterval = 0.5

    struct Progress: Equatable {
        var finished = 0
        var planned = 0
        var pass = 0
        var fail = 0
        var skip = 0
        var failed: [String] = []
    }

    struct RowSnapshot: Equatable {
        let id: String
        let name: String
        let subsystem: String
        let interactive: Bool
        let running: Bool
        let startedText: String
        let verdict: Verdict?
        let metricsText: String
        let detail: String

        static func from(_ row: RowState) -> RowSnapshot {
            let outcome = row.record?.outcome
            let startedText = row.started?.formatted(date: .omitted, time: .standard) ?? ""
            return RowSnapshot(
                id: row.id, name: row.test.name, subsystem: row.test.subsystem.rawValue,
                interactive: row.test.interactive, running: row.running, startedText: startedText,
                verdict: outcome?.verdict, metricsText: row.metricsSummary, detail: outcome?.detail ?? ""
            )
        }
    }

    struct SubsystemRows: Identifiable {
        let subsystem: Subsystem
        let rows: [RowState]

        var id: Subsystem { subsystem }
    }

    let rows: [RowState]
    let bySubsystem: [SubsystemRows]
    private let byID: [String: RowState]
    private(set) var current: RowSnapshot?
    /// The last `shown` finished, newest first.
    private(set) var done: [RowSnapshot] = []
    /// The next `shown` to run.
    private(set) var upNext: [RowSnapshot] = []
    private(set) var progress = Progress()
    private(set) var remainingCount = 0

    private var verdicts: [String: Verdict] = [:]
    private var pendingProgress = Progress()
    private var pendingCurrent: RowState?
    private var pendingDone: [RowState] = []
    private var remaining: [RowState] = []
    private var lastPublish: CFTimeInterval = 0

    init(tests: [any HWTest]) {
        let rows = tests.map(RowState.init)
        self.rows = rows
        byID = Dictionary(rows.map { ($0.id, $0) }, uniquingKeysWith: { first, _ in first })
        bySubsystem = Subsystem.allCases.map { subsystem in
            SubsystemRows(subsystem: subsystem, rows: rows.filter { $0.test.subsystem == subsystem })
        }
        .filter { !$0.rows.isEmpty }
    }

    func seed(_ report: Report) {
        verdicts = Dictionary(report.results.map { ($0.id, $0.verdict) }, uniquingKeysWith: { $1 })
        let summary = report.summary
        pendingProgress = Progress(
            finished: report.results.count, planned: summary.planned, pass: summary.pass, fail: summary.fail,
            skip: summary.skip, failed: report.results.filter { $0.verdict == .fail }.map(\.id)
        )
        let planned = Set(report.run.order)
        pendingDone = Array(
            rows.filter { $0.record != nil && planned.contains($0.id) }
                .sorted { ($0.record?.finished ?? .distantPast) > ($1.record?.finished ?? .distantPast) }
                .prefix(Self.shown)
        )
        remaining = report.remaining.compactMap { byID[$0] }
        pendingCurrent = nil
        lastPublish = 0
        publish(now: CFAbsoluteTimeGetCurrent())
    }

    func advance(_ finished: TestRecord?, next: String?) {
        if let finished, let row = byID[finished.id] {
            row.record = finished
            row.running = false
            count(finished.id, finished.outcome.verdict)
            pendingDone = [row] + pendingDone.filter { $0 !== row }.prefix(Self.shown - 1)
        }
        let nextRow = next.flatMap { byID[$0] }
        if let nextRow {
            nextRow.running = true
            nextRow.started = Date()
            if let at = remaining.firstIndex(where: { $0 === nextRow }) { remaining.remove(at: at) }
        }
        pendingCurrent = nextRow
        let now = CFAbsoluteTimeGetCurrent()
        if finished == nil || nextRow == nil || lastPublish == 0 || now - lastPublish >= Self.publishInterval {
            publish(now: now)
        }
    }

    private func publish(now: CFTimeInterval) {
        lastPublish = now
        objectWillChange.send()
        current = pendingCurrent.map(RowSnapshot.from)
        done = pendingDone.map(RowSnapshot.from)
        upNext = remaining.prefix(Self.shown).map(RowSnapshot.from)
        progress = pendingProgress
        remainingCount = remaining.count
    }

    private func count(_ id: String, _ verdict: Verdict) {
        if let earlier = verdicts.updateValue(verdict, forKey: id) {
            tally(earlier, -1)
            if earlier == .fail { pendingProgress.failed.removeAll { $0 == id } }
        } else {
            pendingProgress.finished += 1
        }
        tally(verdict, 1)
        if verdict == .fail { pendingProgress.failed.append(id) }
    }

    private func tally(_ verdict: Verdict, _ change: Int) {
        switch verdict {
        case .pass: pendingProgress.pass += change
        case .fail: pendingProgress.fail += change
        case .skip: pendingProgress.skip += change
        }
    }
}
