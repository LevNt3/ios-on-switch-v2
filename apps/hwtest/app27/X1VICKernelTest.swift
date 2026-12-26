import Foundation
import HWTestCore
import HWTestGPU
import HWTestShared

/// TegraVIC's DEVELOPMENT probes (drivers/TegraVIC/SwitchVICKernelTest.h): IOSurfaceAcceleratorClient selector 6 with
/// {magic, 0}, the probe's reply back. A release kernel refuses the selector. A VIC job that hangs panics the kernel, so
/// these run last.
enum X1VICKernelTest {
    /// The reply's words, or why there are none.
    static func call(_ magic: UInt32, replyBytes: Int) -> Result<[UInt32], TestFailure> {
        VICKernelTest.call(GPUConnection.words([magic, 0]), replyBytes: replyBytes).map { bytes in
            bytes.withUnsafeBytes { Array($0.bindMemory(to: UInt32.self)) }
        }
    }

    /// A fourcc's four characters, lower-cased for a metric key.
    static func name(_ fourcc: UInt32) -> String {
        String((0 ..< 4).map { Character(UnicodeScalar(UInt8(truncatingIfNeeded: fourcc >> (24 - 8 * $0)))) })
            .lowercased()
    }

    static func runCases(
        magic: UInt32,
        cases: Int,
        caseWords: Int,
        start: Int = 0,
        requireCount: Bool = true,
        controlNote: String,
        body: ([UInt32], Int, ArraySlice<UInt32>, inout Metrics, inout [String: Int]) -> Void,
        after: ([UInt32], inout Metrics) -> Void = { _, _ in }
    ) -> ProbeFinding {
        var metrics = Metrics()
        let reply: [UInt32]
        switch call(magic, replyBytes: 16 + 4 * caseWords * cases) {
        case .failure(let failure): return ProbeFinding(.inconclusive, metrics, note: failure.description)
        case .success(let words): reply = words
        }
        var wrong: [String: Int] = [:]
        let count = requireCount ? min(Int(reply[1]), cases) : cases
        for i in start ..< count {
            let base = 4 + caseWords * i
            body(reply, i, reply[base ..< (base + caseWords)], &metrics, &wrong)
        }
        after(reply, &metrics)
        metrics.set("controls_clean", reply[2] != 0)
        let finding = ProbeFinding.counted(wrong, paths: [], metrics: metrics)
        guard reply[2] != 0, !requireCount || Int(reply[1]) == cases else {
            return ProbeFinding(.inconclusive, finding.metrics, note: controlNote)
        }
        return finding
    }
}
