import Foundation
import HWTestCore
import HWTestGPU

/// L993: kTegraVICTraits.blockLinearOut, VIC writing OutBlkKind GENERIC_16Bx2, which no caller has run
/// (drivers/TegraVIC/SwitchVICLayoutProbe.h). A BGRA card into 1, 2 and 16 GOBs a block and NV12 into NVDEC's 2, read
/// back in the kernel through the Tegra block-linear law, against pitch-linear copies of both. <case>_laws names every
/// layout the destination reads back under exactly: the case's own (bl<k> or pitch) is the claim. The last case reads:
/// a BGRA source laid out in 16-GOB blocks by the law, copied to pitch (kTegraVICTraits.blockLinearRgbIn), named
/// _from_bl4.
enum X1VICLayoutProbe {
    static func laws(_ mask: UInt32) -> String {
        let names = (0 ..< 6).filter { mask >> $0 & 1 != 0 }.map { "bl\($0)" } + (mask >> 8 & 1 != 0 ? ["pitch"] : [])
        return names.isEmpty ? "none" : names.joined(separator: "+")
    }

    static let probe = X1Probe(
        id: "gpu.x1.vic_block_linear", name: "VIC writes BGRA and NV12 block linear as the GOB law reads them",
        probe: "L993", risky: true
    ) { _ in
        X1VICKernelTest.runCases(
            magic: 0x5642_4C4B, cases: 7, caseWords: 12, controlNote: "a pitch-linear control did not copy exactly",
            body: { _, i, slice, metrics, wrong in
                let r = Array(slice)
                let name =
                    X1VICKernelTest.name(r[0]) + (r[1] == 0xff ? "_pitch" : "_bl\(r[1])")
                    + (r[11] == 0xff ? "" : "_from_bl\(r[11])")
                metrics.set(name + "_status", Int(Int32(bitPattern: r[2])))
                metrics.set(name + "_laws", laws(r[8]))
                metrics.set(name + "_pad", Int(r[9]))
                metrics.set(name + "_outside", Int(r[10]))
                if r[3] > 0 { metrics.set(name + "_first", "\(r[4]):\(r[5]),\(r[6]):\(String(r[7], radix: 16))") }
                if i >= 2 { wrong[name + "_wrong"] = Int(r[3]) + Int(r[10]) + (r[2] != 0 ? 1 : 0) }
            }
        )
    }
}
