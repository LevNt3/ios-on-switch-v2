import Foundation
import HWTestCore
import HWTestGPU

/// L998: a transposed '422v' output described as N422 sited as its memory lies
/// (drivers/TegraVIC/SwitchVICTransposeProbe.h). A 16x16 '422v' turned as built, sited Center and Left and by transform
/// 4, as built with Center's siting exchanged, and as N422R (the earlier description) both ways, beside the transposed
/// '420v' and untransposed '422v' copies. <case>_offset is where each output CbCr pair was sampled, in half columns
/// past the pair's first (0, 1, 2; 15 mixed); <case>_expected what the case's description predicts. reading= names the
/// description whose cases came out clean.
enum X1VICTransposeProbe {
    static let names = [
        "copy420_turned", "copy422", "shipped", "shipped_left", "siting_exchanged", "n422r", "n422r_kept",
        "shipped_turn4",
    ]
    static let shipped = [2, 3, 7]

    static let probe = X1Probe(
        id: "gpu.x1.vic_transpose422", name: "VIC transposed 4:2:2 out: N422 and its siting against N422R",
        probe: "L998", risky: true
    ) { _ in
        X1VICKernelTest.runCases(
            magic: 0x5654_3432, cases: 8, caseWords: 10, controlNote: "a control copy was not exact",
            body: { _, i, slice, metrics, wrong in
                let r = Array(slice)
                let name = names[i]
                let count = Int(r[2]) + Int(r[3]) + Int(r[6]) + (r[1] != 0 ? 1 : 0)
                metrics.set(name + "_status", Int(Int32(bitPattern: r[1])))
                metrics.set(name + "_luma", Int(r[2]))
                metrics.set(name + "_offset", Int(r[4]))
                metrics.set(name + "_expected", Int(r[5]))
                if r[3] > 0 { metrics.set(name + "_first", "\(r[7]),\(r[8]):\(String(r[9], radix: 16))") }
                if shipped.contains(i) { wrong[name + "_wrong"] = count } else { metrics.set(name + "_wrong", count) }
            },
            after: { reply, metrics in
                let clean = reply[3]
                let n422 = clean & 0x9C == 0x9C, n422r = clean & 0x60 == 0x60
                metrics.set("reading", n422r ? (n422 ? "both" : "n422r") : (n422 ? "n422" : "neither"))
            }
        )
    }
}
