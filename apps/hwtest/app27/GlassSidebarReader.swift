import Foundation
import HWTestCore
import HWTestGPU
import os
import UIKit

/// ui.glass_sidebar's (and ui.glass_settings') read-back of one moving phase, on a thread of its own as ui.glass_live's
/// LiveReader: each presented frame read in place, the band judged in both places the turned buffer may put it (and, with a live
/// kernel, the frame before as it was scanned at the end of its time on screen), the read-back armed again. The caller
/// arms the read-back before the phase's first commit, so the first frame after an idle phase is the first one read.
final class SidebarReader {
    private static let logger = Logger(subsystem: "com.brunostjohn.switch.hwtest", category: "glass_sidebar")

    let session: ScanoutSession
    let test: String
    let phase: String
    let band: SidebarBand
    let directory: URL
    let uiPixels: (width: Int, height: Int)
    private(set) var frames: [SidebarFrame] = []
    private(set) var saved: [String] = []
    private(set) var failure: String?
    private var kept: (sequence: UInt64, image: Data)?
    private var savedWrong = false
    private var saveNext = false

    @MainActor
    init(session: ScanoutSession, test: String, phase: String, band: SidebarBand, directory: URL) {
        self.session = session
        self.test = test
        self.phase = phase
        self.band = band
        self.directory = directory
        uiPixels = ScanoutSession.landscapeUIPixels()
    }

    var black: [UInt64] {
        var seen = Set<UInt64>()
        return frames.flatMap { $0.sightings("black") }.filter { seen.insert($0).inserted }
    }

    var partial: Int { Set(frames.flatMap { $0.sightings("partial") }).subtracting(black).count }

    func run(until deadline: Date) async {
        failure = await session.runLoop(until: deadline) { frame, ms in
            self.judge(frame, ms: ms)
        }
    }

    private func judge(_ frame: ScanoutSession.Frame, ms: Double) {
        let turned = frame.isTurned(uiPixels: uiPixels)
        let image = frame.firstImage(turned: turned)
        let a = image.rect(uiX: band.x, uiY: band.y)
        let b = image.rect(uiX: band.mirroredX, uiY: band.y)
        var end: (LiveImage.Glass, LiveImage.Glass)?
        if frame.previous != nil {
            let second = frame.secondImage(turned: turned)
            end = (second.glass(a), second.glass(b))
        }
        let record = SidebarFrame(
            sequence: frame.sequence, ticks: frame.ticks, ms: ms, turned: turned, a: .init(image.glass(a)),
            b: .init(image.glass(b)), previous: frame.previous,
            endA: end.map { .init($0.0) }, endB: end.map { .init($0.1) }
        )
        frames.append(record)
        if record.verdict == "black" { log(frame.sequence, ticks: frame.ticks, at: "present", record.a, record.b) }
        if let endA = record.endA, let endB = record.endB, record.endVerdict == "black" {
            log(record.endSequence ?? 0, ticks: frame.ticks, at: "end", endA, endB)
        }
        save(frame, record, image)
    }

    private func log(_ sequence: UInt64, ticks: UInt64, at: String, _ a: SidebarFrame.Band, _ b: SidebarFrame.Band) {
        let low = ticks & ((1 << 40) - 1)
        Self.logger.notice(
            """
            \(self.test, privacy: .public) black phase=\(self.phase, privacy: .public) seq=\(sequence, privacy: .public) \
            ticks=\(ticks, privacy: .public) ticks40=\(low, privacy: .public) at=\(at, privacy: .public) \
            a=\(a.black, privacy: .public) b=\(b.black, privacy: .public)
            """
        )
    }

    private func save(_ frame: ScanoutSession.Frame, _ record: SidebarFrame, _ image: LiveImage) {
        if saveNext {
            write(image.copy(), frame, "\(frame.sequence)-after")
            saveNext = false
        }
        guard !savedWrong else { return }
        if record.wrong {
            if let kept { write(kept.image, frame, "\(kept.sequence)-before") }
            write(image.copy(), frame, "\(frame.sequence)-present")
            if let previous = frame.previous, record.endVerdict == "black" || record.endVerdict == "partial" {
                write(frame.secondData, frame, "\(previous)-endscan")
            }
            savedWrong = true
            saveNext = true
            kept = nil
            return
        }
        kept = (frame.sequence, image.copy())
    }

    private func write(_ bgra: Data, _ frame: ScanoutSession.Frame, _ stem: String) {
        frame.savePNG(bgra, named: "\(phase)-\(stem).png", in: directory, saved: &saved)
    }
}

struct SidebarFrame: Codable {
    struct Band: Codable {
        let verdict: String
        let black: Double
        let mean: Double

        init(_ glass: LiveImage.Glass) {
            verdict = glass.verdict
            black = (glass.black * 1000).rounded() / 1000
            mean = (glass.mean * 1000).rounded() / 1000
        }
    }

    let sequence: UInt64
    let ticks: UInt64
    let ms: Double
    let turned: Bool
    let a: Band
    let b: Band
    let previous: UInt32?
    let endA: Band?
    let endB: Band?

    var verdict: String { Self.worst(a, b) }
    var endVerdict: String? { endA.flatMap { endA in endB.map { Self.worst(endA, $0) } } }
    var wrong: Bool { Self.wrong.contains(verdict) || endVerdict.map(Self.wrong.contains) == true }

    static let wrong: Set = ["black", "partial"]

    var endSequence: UInt64? {
        guard let previous else { return nil }
        let (low, high) = (UInt64(previous), sequence & 0xffff_ffff_0000_0000)
        return low > sequence & 0xffff_ffff ? (high &- 0x1_0000_0000) | low : high | low
    }

    func sightings(_ verdict: String) -> [UInt64] {
        (self.verdict == verdict ? [sequence] : []) + (endVerdict == verdict ? endSequence.map { [$0] } ?? [] : [])
    }

    static func worst(_ a: Band, _ b: Band) -> String {
        let order = ["good", "dark", "partial", "black"]
        return order[max(order.firstIndex(of: a.verdict) ?? 0, order.firstIndex(of: b.verdict) ?? 0)]
    }
}
