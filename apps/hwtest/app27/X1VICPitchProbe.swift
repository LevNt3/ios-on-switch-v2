import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit

/// LIMITS V9: VIC source rows on multiples of 256 bytes (kTegraVICTraits.sourcePitchAlign), from a deleted boot
/// self-test where 144- and 192-byte rows lost half the copy. Every public path bounces other source pitches through a
/// GPU copy first, so the probe is TegraVIC's DEVELOPMENT kernel-test selector
/// (drivers/TegraVIC/SwitchVICPitchProbe.h): nine 1:1 BGRA copies with no bounce at 320, 576 and 2880 bytes a row
/// against 256-multiple controls, each compared in the kernel.
enum X1VICPitchProbe {
    static let probe = X1Probe(
        id: "gpu.x1.vic_pitch", name: "VIC rows of 320, 576 and 2880 bytes copied with no bounce", probe: "V9",
        risky: true
    ) { _ in
        X1VICKernelTest.runCases(
            magic: 0x5650_4954, cases: 9, caseWords: 9, requireCount: false,
            controlNote: "a 256-multiple control did not copy exactly",
            body: { _, i, slice, metrics, wrong in
                let r = Array(slice)
                let name = "p\(r[0])_\(r[1])"
                metrics.set(name + "_status", Int(Int32(bitPattern: r[3])))
                metrics.set(name + "_outside", Int(r[8]))
                if r[4] > 0 { metrics.set(name + "_first", "\(r[5]),\(r[6]):\(String(r[7], radix: 16))") }
                if i < 6 { wrong[name + "_wrong"] = Int(r[4]) + Int(r[8]) + (r[3] != 0 ? 1 : 0) }
            }
        )
    }
}
