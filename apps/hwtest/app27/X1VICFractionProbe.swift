import Foundation
import HWTestCore
import HWTestGPU

/// L996: whether VIC honours a 16.16 source offset (IOSurfaceAcceleratorCapabilitiesFractionalXYOffsetsSupported),
/// AlphaFillMode BACKGROUND (AlphaOverride) and a 16.16 source width and height (FractionalDimensions), from
/// drivers/TegraVIC/SwitchVICFractionProbe.h: 1:1 2-tap copies a quarter, half and three quarters of a pixel across,
/// down and both, each scored in the kernel against the interpolation, the truncated and the rounded offset; a
/// varying-alpha copy with every alpha overridden; then sources 24.75 pixels across (w3_0), down (w0_3) and 24.5 both
/// ways (w2_2) scaled onto 24, against the interpolation at that scale and the width truncated or rounded.
/// <case>_answer names the answer the engine gave. fractional= judges the offsets, dimensions= the widths,
/// alpha_override= the request flag.
enum X1VICFractionProbe {
    static func caseName(_ r: [UInt32]) -> String {
        switch r[2] {
        case 1: return "alpha_source"
        case 2: return "alpha_background"
        case 3: return "w\(r[0] / 0x4000)_\(r[1] / 0x4000)"
        default: return "q\(r[0] / 0x4000)_\(r[1] / 0x4000)"
        }
    }

    static func answer(_ r: [UInt32]) -> String {
        let names = r[2] == 0 || r[2] == 3 ? ["lerp", "trunc", "round"] : ["claim", "source", "opaque"]
        return (0 ..< 3).first { r[4 + $0] == 0 }.map { names[$0] } ?? "none"
    }

    static let probe = X1Probe(
        id: "gpu.x1.vic_fractional", name: "VIC 16.16 source offsets interpolate, and alpha override fills alpha",
        probe: "L996", risky: true
    ) { _ in
        var fractional = true, alphaOverride = true, dimensions = true
        return X1VICKernelTest.runCases(
            magic: 0x5646_5241, cases: 13, caseWords: 13,
            controlNote: "the integer-offset or source-alpha copy was wrong",
            body: { _, _, slice, metrics, wrong in
                let r = Array(slice)
                let name = caseName(r)
                metrics.set(name + "_status", Int(Int32(bitPattern: r[3])))
                metrics.set(name + "_answer", answer(r))
                metrics.set(name + "_max", Int(r[7]))
                metrics.set(name + "_edges", Int(r[8]))
                metrics.set(name + "_outside", Int(r[12]))
                if r[4] > 0 { metrics.set(name + "_first", "\(r[9]),\(r[10]):\(String(r[11], radix: 16))") }
                let count = Int(r[4]) + Int(r[12]) + (r[3] != 0 ? 1 : 0)
                let control = (r[2] == 0 && r[0] == 0 && r[1] == 0) || r[2] == 1
                if !control { wrong[name + "_wrong"] = count }
                if r[2] == 0 && !control && count != 0 { fractional = false }
                if r[2] == 2 && count != 0 { alphaOverride = false }
                if r[2] == 3 && count != 0 { dimensions = false }
            },
            after: { _, metrics in
                metrics.set("fractional", fractional ? "pass" : "fail")
                metrics.set("alpha_override", alphaOverride ? "pass" : "fail")
                metrics.set("dimensions", dimensions ? "pass" : "fail")
            }
        )
    }
}
