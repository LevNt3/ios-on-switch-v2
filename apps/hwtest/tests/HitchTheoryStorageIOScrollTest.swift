import Darwin
import Foundation
import HWTestCore
import HWTestKit
import QuartzCore

struct HitchTheoryStorageIOScrollTest: HWTest {
    let id = "hitch.theory.storage_io_scroll"
    let name = "Hitch theory D: SQLite-like 4K/16K reads, WAL writes and fsync during live scroll"
    let subsystem = Subsystem.compositor
    var timeout: TimeInterval { 40 }

    static let baselineSeconds = 1.5
    static let ioSeconds = 3.5

    func run(_ context: TestContext) async throws -> Outcome {
        let workspace = try StorageIOChurnRunner.Workspace.prepare()
        defer { workspace.cleanup() }
        let (base, active, stats) = try await HitchTheory.runScrollSession(
            context, layout: .list, baselineSeconds: Self.baselineSeconds
        ) { _ in
            try await StorageIOChurnRunner.run(workspace: workspace, duration: Self.ioSeconds)
        }
        return Self.judge(base: base, active: active, stats: stats)
    }

    static func judge(
        base: HitchTheoryWindow,
        active: HitchTheoryWindow,
        stats: StorageIOChurnStats
    ) -> Outcome {
        var metrics = Metrics()
        HitchTheory.recordPrimaryWindow(&metrics, window: active)
        HitchTheory.recordBaseline(&metrics, window: base)
        metrics.set("io_ops", stats.allOpsMs.count)
        HitchTheory.recordDistribution(&metrics, prefix: "io_", values: stats.allOpsMs)
        metrics.set("read4k_p99_ms", Stats.percentile(stats.read4kMs, 0.99), digits: 2)
        metrics.set("read16k_p99_ms", Stats.percentile(stats.read16kMs, 0.99), digits: 2)
        metrics.set("write_p99_ms", Stats.percentile(stats.writeMs, 0.99), digits: 2)
        metrics.set("fsync_ops", stats.fsyncMs.count)
        HitchTheory.recordDistribution(&metrics, prefix: "fsync_", values: stats.fsyncMs)
        metrics.set("meta_p99_ms", Stats.percentile(stats.metaMs, 0.99), digits: 2)
        metrics.set(
            "hitch_overlap_io",
            HitchTheory.overlapCount(
                presentedTimes: active.presentedTimes,
                thresholdMs: HitchTheory.hitchThresholdMs,
                events: stats.slowIOSpans
            )
        )
        metrics.set(
            "hitch_overlap_fsync",
            HitchTheory.overlapCount(
                presentedTimes: active.presentedTimes,
                thresholdMs: HitchTheory.hitchThresholdMs,
                events: stats.fsyncSpans
            )
        )

        let ioRan = !stats.read4kMs.isEmpty && !stats.read16kMs.isEmpty
            && !stats.writeMs.isEmpty && !stats.fsyncMs.isEmpty
        return .judged(
            HitchTheory.scrollPacingChecks(
                base: base, active: active, activeLabel: "under-IO",
                workloadCheck: ("random 4K/16K reads, writes and fsync ran (\(stats.allOpsMs.count) ops)", ioRan)
            ),
            metrics
        )
    }
}

struct StorageIOChurnStats {
    let allOpsMs: [Double]
    let read4kMs: [Double]
    let read16kMs: [Double]
    let writeMs: [Double]
    let fsyncMs: [Double]
    let metaMs: [Double]
    let fsyncSpans: [(start: Double, end: Double)]
    let slowIOSpans: [(start: Double, end: Double)]
}

private final class StorageIOCollector: @unchecked Sendable {
    private let lock = NSLock()
    private var read4kMs: [Double] = []
    private var read16kMs: [Double] = []
    private var writeMs: [Double] = []
    private var fsyncMs: [Double] = []
    private var metaMs: [Double] = []
    private var fsyncSpans: [(start: Double, end: Double)] = []
    private var slowIOSpans: [(start: Double, end: Double)] = []

    func recordReads(r4k: [Double], r16k: [Double], slow: [(start: Double, end: Double)]) {
        lock.withLock {
            read4kMs += r4k
            read16kMs += r16k
            slowIOSpans += slow
        }
    }

    func recordWrites(
        writes: [Double],
        fsyncs: [Double],
        meta: [Double],
        fsyncSpans: [(start: Double, end: Double)],
        slow: [(start: Double, end: Double)]
    ) {
        lock.withLock {
            writeMs += writes
            fsyncMs += fsyncs
            metaMs += meta
            self.fsyncSpans += fsyncSpans
            slowIOSpans += slow
        }
    }

    func finish() -> StorageIOChurnStats {
        lock.withLock {
            let all = read4kMs + read16kMs + writeMs + fsyncMs + metaMs
            return StorageIOChurnStats(
                allOpsMs: all,
                read4kMs: read4kMs,
                read16kMs: read16kMs,
                writeMs: writeMs,
                fsyncMs: fsyncMs,
                metaMs: metaMs,
                fsyncSpans: fsyncSpans,
                slowIOSpans: slowIOSpans
            )
        }
    }
}

private enum StorageIOChurnRunner {
    static let dbFileSize = 8 << 20
    static let walFileSize = 2 << 20
    static let smallReadSize = 4 << 10
    static let largeReadSize = 16 << 10
    static let slowOpThresholdMs = 8.0

    struct Workspace {
        let directory: URL
        let dbURL: URL
        let walURL: URL

        static func prepare() throws -> Workspace {
            let dir = FileManager.default.temporaryDirectory
                .appendingPathComponent("hitch_theory_io_\(UUID().uuidString)")
            try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
            let dbURL = dir.appendingPathComponent("sqlite_like.db")
            let walURL = dir.appendingPathComponent("sqlite_like.wal")
            try StorageIOChurnRunner.prepareFile(dbURL, size: dbFileSize, seed: 29)
            try StorageIOChurnRunner.prepareFile(walURL, size: walFileSize, seed: 53)
            return Workspace(directory: dir, dbURL: dbURL, walURL: walURL)
        }

        func cleanup() {
            try? FileManager.default.removeItem(at: directory)
        }
    }

    static func run(workspace: Workspace, duration: Double) async throws -> StorageIOChurnStats {
        let readFD = try openNoCache(workspace.dbURL, flags: O_RDONLY)
        let writeFD: Int32
        do {
            writeFD = try openNoCache(workspace.walURL, flags: O_RDWR)
        } catch {
            close(readFD)
            throw error
        }

        return await withCheckedContinuation { continuation in
            let deadline = CACurrentMediaTime() + duration
            let collector = StorageIOCollector()
            let group = DispatchGroup()

            HitchTheory.launchWorker(group, qos: .utility) {
                runRandomReadLoop(fd: readFD, size: dbFileSize, deadline: deadline, collector: collector)
            }
            HitchTheory.launchWorker(group, qos: .utility) {
                runWriteJournalLoop(
                    fd: writeFD,
                    size: walFileSize,
                    directory: workspace.directory,
                    deadline: deadline,
                    collector: collector
                )
            }

            group.notify(queue: DispatchQueue.global(qos: .userInitiated)) {
                close(readFD)
                close(writeFD)
                continuation.resume(returning: collector.finish())
            }
        }
    }

    private static func prepareFile(_ url: URL, size: Int, seed: Int) throws {
        let fd = try openNoCache(url, flags: O_RDWR | O_CREAT | O_TRUNC)
        defer { close(fd) }
        let block = patternBlock(1 << 20, seed: seed)
        for offset in stride(from: 0, to: size, by: 1 << 20) {
            let chunk = min(1 << 20, size - offset)
            let wrote = block.withUnsafeBytes { pwrite(fd, $0.baseAddress, chunk, off_t(offset)) }
            guard wrote == chunk else { throw TestFailure("short prepare write at \(offset)") }
        }
        _ = fsync(fd)
    }

    private static func openNoCache(_ url: URL, flags: Int32) throws -> Int32 {
        let fd = Darwin.open(url.path, flags, 0o644)
        guard fd >= 0 else {
            throw TestFailure("open \(url.lastPathComponent): \(String(cString: strerror(errno)))")
        }
        _ = fcntl(fd, F_NOCACHE, 1)
        _ = fcntl(fd, F_RDAHEAD, 0)
        return fd
    }

    private static func patternBlock(_ size: Int, seed: Int) -> [UInt8] {
        (0 ..< size).map { UInt8(truncatingIfNeeded: ($0 &+ seed) &* 2_654_435_761 >> 13) }
    }

    private static func runRandomReadLoop(
        fd: Int32, size: Int, deadline: Double, collector: StorageIOCollector
    ) {
        var raw: UnsafeMutableRawPointer?
        guard posix_memalign(&raw, max(4096, Int(getpagesize())), largeReadSize) == 0, let buf = raw else { return }
        defer { free(buf) }
        var rng = SystemRandomNumberGenerator()
        var r4k: [Double] = [], r16k: [Double] = []
        var slow: [(start: Double, end: Double)] = []
        var iter = 0

        while CACurrentMediaTime() < deadline {
            let isLarge = iter % 3 == 0
            iter += 1
            let length = isLarge ? largeReadSize : smallReadSize
            let slots = max(1, (size - length) / smallReadSize)
            let offset = off_t(Int.random(in: 0 ..< slots, using: &rng) * smallReadSize)
            let t0 = CACurrentMediaTime()
            let got = pread(fd, buf, length, offset)
            let t1 = CACurrentMediaTime()
            guard got > 0 else { continue }
            let ms = (t1 - t0) * 1000
            if isLarge { r16k.append(ms) } else { r4k.append(ms) }
            if ms > slowOpThresholdMs { slow.append((start: t0, end: t1)) }
        }
        collector.recordReads(r4k: r4k, r16k: r16k, slow: slow)
    }

    private static func runWriteJournalLoop(
        fd: Int32,
        size: Int,
        directory: URL,
        deadline: Double,
        collector: StorageIOCollector
    ) {
        let block = patternBlock(largeReadSize, seed: 91)
        var writes: [Double] = [], fsyncs: [Double] = [], meta: [Double] = []
        var fsyncSpans: [(start: Double, end: Double)] = []
        var slow: [(start: Double, end: Double)] = []
        var offset = 0, count = 0

        while CACurrentMediaTime() < deadline {
            let length = count % 2 == 0 ? smallReadSize : largeReadSize
            let t0 = CACurrentMediaTime()
            let wrote = block.withUnsafeBytes { pwrite(fd, $0.baseAddress, length, off_t(offset)) }
            let t1 = CACurrentMediaTime()
            if wrote == length {
                let ms = (t1 - t0) * 1000
                writes.append(ms)
                if ms > slowOpThresholdMs { slow.append((start: t0, end: t1)) }
                offset = (offset + length) % max(largeReadSize, size - largeReadSize)
                count += 1
            }
            if count > 0, count % 4 == 0 {
                let s0 = CACurrentMediaTime()
                if fcntl(fd, F_FULLFSYNC) != 0 { _ = fsync(fd) }
                let s1 = CACurrentMediaTime()
                let ms = (s1 - s0) * 1000
                fsyncs.append(ms)
                fsyncSpans.append((start: s0, end: s1))
                if ms > slowOpThresholdMs { slow.append((start: s0, end: s1)) }
            }
            if count > 0, count % 12 == 0 {
                let (m0, m1) = runAtomicMetaOp(directory: directory, block: block, serial: count)
                let ms = (m1 - m0) * 1000
                meta.append(ms)
                if ms > slowOpThresholdMs { slow.append((start: m0, end: m1)) }
            }
        }
        collector.recordWrites(writes: writes, fsyncs: fsyncs, meta: meta, fsyncSpans: fsyncSpans, slow: slow)
    }

    private static func runAtomicMetaOp(
        directory: URL, block: [UInt8], serial: Int
    ) -> (start: Double, end: Double) {
        let tmp = directory.appendingPathComponent("meta_\(serial).tmp")
        let dst = directory.appendingPathComponent("meta_active.dat")
        let t0 = CACurrentMediaTime()
        let fd = Darwin.open(tmp.path, O_RDWR | O_CREAT | O_TRUNC, 0o644)
        if fd >= 0 {
            _ = fcntl(fd, F_NOCACHE, 1)
            _ = block.withUnsafeBytes { write(fd, $0.baseAddress, smallReadSize) }
            _ = fsync(fd)
            close(fd)
            _ = rename(tmp.path, dst.path)
        }
        let t1 = CACurrentMediaTime()
        return (t0, t1)
    }
}
