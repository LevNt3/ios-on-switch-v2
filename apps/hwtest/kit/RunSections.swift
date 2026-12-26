import HWTestCore
import SwiftUI

/// The live view while a run goes: the running test pinned at the top, the last few finished newest first under it, and
/// the next few to come folded at the bottom. Plain stacks with positional slots keep redraws off UICollectionView list
/// diffing. Every result is in the list by subsystem once the run ends.
struct RunSections: View {
    @ObservedObject var list: RunList
    @State private var upNextShown = false

    var body: some View {
        VStack(alignment: .leading, spacing: 16) {
            card("In progress") {
                if let row = list.current { RunningRow(row: row) }
            }
            card("Done (\(list.progress.finished)), latest") {
                ForEach(0 ..< list.done.count, id: \.self) { index in
                    if index > 0 { Divider() }
                    CompactRowView(row: list.done[index])
                }
            }
            card(nil) {
                DisclosureGroup("Up next: \(list.remainingCount)", isExpanded: $upNextShown) {
                    VStack(alignment: .leading, spacing: 0) {
                        ForEach(0 ..< list.upNext.count, id: \.self) { index in
                            if index > 0 { Divider() }
                            CompactRowView(row: list.upNext[index])
                        }
                    }
                    .padding(.top, 6)
                }
            }
        }
    }

    @ViewBuilder private func card<Content: View>(_ title: String?, @ViewBuilder content: () -> Content) -> some View {
        VStack(alignment: .leading, spacing: 6) {
            if let title {
                Text(title.uppercased())
                    .font(.footnote).foregroundStyle(.secondary)
                    .padding(.horizontal, 16)
            }
            VStack(alignment: .leading, spacing: 0) {
                content()
            }
            .frame(maxWidth: .infinity, alignment: .leading)
            .padding(.horizontal, 16)
            .padding(.vertical, 8)
            .background(Color(uiColor: .secondarySystemGroupedBackground), in: RoundedRectangle(cornerRadius: 10))
        }
    }
}

/// No elapsed-time counter: a timer redrawing the list would take the main thread from the test that runs.
struct RunningRow: View {
    let row: RunList.RowSnapshot

    var body: some View {
        HStack(spacing: 12) {
            Text("RUN")
                .font(.caption2.bold().monospaced())
                .foregroundStyle(.secondary)
                .frame(width: 52)
            VStack(alignment: .leading, spacing: 3) {
                Text(row.name).font(.headline).lineLimit(1)
                Text("\(row.id) · \(row.subsystem) · since \(row.startedText)")
                    .font(.caption.monospacedDigit()).foregroundStyle(.secondary).lineLimit(1)
            }
        }
        .frame(height: 44, alignment: .leading)
        .padding(.vertical, 4)
    }
}

struct CompactRowView: View {
    let row: RunList.RowSnapshot

    var body: some View {
        HStack(alignment: .top, spacing: 12) {
            RowBadge(running: row.running, verdict: row.verdict).frame(width: 52)
            VStack(alignment: .leading, spacing: 3) {
                Text(row.name).font(.body).lineLimit(1)
                Text(row.id + (row.interactive ? " · interactive" : ""))
                    .font(.caption).foregroundStyle(.secondary).lineLimit(1)
                if !row.metricsText.isEmpty {
                    Text(row.metricsText).font(.caption.monospaced()).lineLimit(1)
                }
                if !row.detail.isEmpty {
                    Text(row.detail).font(.caption).lineLimit(1).foregroundStyle(
                        row.verdict == .fail ? .red : .secondary
                    )
                }
            }
        }
        .frame(height: TestRowView.compactHeight, alignment: .topLeading)
        .padding(.vertical, 2)
    }
}
