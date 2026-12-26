import CoreMedia
import Foundation
import HWTestCore
import HWTestKit
import HWTestVideo
import VideoToolbox

/// Which input layouts NVENC 5.0 reads, decided on the unit: the AVE plug-in's SwitchEncoderLayoutProbe (debug builds)
/// codes one 720p pattern picture again as an IDR from each layout (the CPU writing it in that layout, and VIC writing
/// BL2, the route the encoder ships, and BL16), and each IDR is decoded back here against the pattern. NVENC 5.0's
/// hardware reads code 0 as 2-GOB block linear (`bl2`), while the kernel converts `pitch` submits to a BL2 scratch
/// surface via VIC DMA before NVENC runs, so both `pitch` and `bl2` decode back.
struct NVENCInputLayoutTest: HWTest {
    let id = "encode.nvenc_input_layouts"
    let name = "NVENC input layouts: one IDR from each, decoded back"
    let subsystem = Subsystem.encode
    var timeout: TimeInterval { 60 }

    static let layouts = ["tiled16", "pitch", "bl2", "bl4", "bl8", "bl16", "vic_bl2", "vic_bl16"]

    func run(_ context: TestContext) async throws -> Outcome {
        let (width, height, fps) = (1280, 720, 30)
        let pattern = Pattern(width: width, height: height, clip: 0x7004)
        let settings = CompressorSettings(
            codec: .h264, width: width, height: height, fps: fps, bitrate: 8_000_000, realTime: false,
            requireHardware: true
        )
        var probe: [String: Any]?
        let encoded = try Compressor.encode(settings, pattern: pattern, frames: 1) { session in
            probe = Compressor.read(session, "SwitchEncoderLayoutProbe" as CFString) as? [String: Any]
        }
        var metrics = Metrics()
        guard let probe else {
            return .fail("no SwitchEncoderLayoutProbe: the encoder is not a debug build of the AVE plug-in", metrics)
        }
        var reads: [String: Bool] = [:]
        for layout in Self.layouts {
            guard let data = probe[layout] as? Data else {
                metrics.set(layout, "failed \((probe[layout] as? NSNumber)?.intValue ?? 0)")
                continue
            }
            let decoded = try Decompressor.decode(
                [try Demux.sample(
                    data, format: encoded.format, pts: .zero,
                    duration: CMTime(value: 1, timescale: CMTimeScale(fps)), dts: .zero
                )],
                format: encoded.format, pattern: pattern, bitDepth: 8, fps: fps
            )
            reads[layout] = decoded.matched == 1
            metrics.set(layout, decoded.matched == 1 ? "reads" : "wrong")
            metrics.set("\(layout)_luma_err", decoded.worstLumaError, digits: 1)
        }
        let pitchReads = reads["pitch"] == true
        let bl2Reads = reads["bl2"] == true
        let codeZero = pitchReads && bl2Reads ? "both" : pitchReads ? "pitch" : bl2Reads ? "bl2" : "neither"
        metrics.set("code0_reads", codeZero)
        return .judged(
            [
                ("16x16 tiles, the layout E3 proved, decode back", reads["tiled16"] == true),
                (
                    "2-GOB blocks (code 0) and kernel VIC-converted pitch rows both decode back",
                    reads["pitch"] == true && reads["bl2"] == true
                ),
                (
                    "4, 8 and 16 GOBs a block (codes 1-3) decode back",
                    ["bl4", "bl8", "bl16"].allSatisfy { reads[$0] == true }
                ),
                ("VIC's BL2, the encoder's input route, decodes back", reads["vic_bl2"] == true),
                ("VIC's BL16 decodes back", reads["vic_bl16"] == true),
            ], metrics, proof: "code0=\(codeZero)"
        )
    }
}
