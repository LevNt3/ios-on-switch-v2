import AVFoundation
import Darwin
import HWTestCore
import HWTestKit
import HWTestVideo
import UIKit

/// The display's second window (window B, the hardware plane): Core Animation detaches a playing video's layer onto
/// it when the display takes it, so the video costs no GPU composite per frame. Plays the H.264 1080p clip in an
/// AVPlayerLayer and reads the kernel's plane counters around it (kern.switch_planes_*, debug kernels): window B has
/// to have flipped and latched, no layer Core Animation detached may have gone unshown, and no decoder buffer may have
/// been mapped again after its slot was dropped for room (the pool stays mapped, one mapping a buffer).
public struct PlanesTest: HWTest {
    public let id = "display.planes"
    public let name = "Video on the display's hardware plane (window B)"
    public let subsystem = Subsystem.compositor

    public static let counters = ["flips", "latched", "maps", "dropped", "remaps"]

    public init() {}

    public func run(_ context: TestContext) async throws -> Outcome {
        let (before, unread) = Self.totals()
        guard !before.isEmpty else {
            return KernelSysctl.skipOutcome("kern.switch_planes_*", unread, flag: "--//bazel:stats_frame")
        }
        guard let clip = Clip.all.first(where: { $0.codec == .h264 && $0.height == 1080 }) else {
            return .skip("no H.264 1080p clip")
        }
        let (finished, _) = try await PlayerView.playToEnd(context, clip: clip)
        let after = Self.totals().values
        let delta = { (name: String) in (after[name] ?? 0) - (before[name] ?? 0) }

        var metrics = Metrics()
        for name in Self.counters { metrics.set("d_" + name, delta(name)) }
        return .judged(
            [
                ("played to the end", finished),
                ("window B flipped (d_flips > 0)", delta("flips") > 0),
                ("window B took its sets (d_latched > 0)", delta("latched") > 0),
                ("no detached layer went unshown (d_dropped 0)", delta("dropped") == 0),
                ("the decoder pool reuses mappings across latches", delta("maps") < delta("latched")),
                (
                    "window B mapped no buffer twice (d_remaps 0)",
                    before["remaps"] != nil && after["remaps"] != nil && delta("remaps") == 0
                ),
            ], metrics
        )
    }

    public static func totals(_ names: [String] = counters) -> (values: [String: Int], unread: Int32) {
        KernelSysctl.totals(names) { "kern.switch_planes_" + $0 }
    }
}

/// CoreVideo describes none of Apple's compressed pixel formats (AGX, HTPC, universal): tiled layouts that only Apple's
/// GPU, decoders and display write or read. Without a description no producer allocates a surface in one, so none
/// reaches the compositor or the display.
struct PlainSurfacesTest: HWTest {
    let id = "display.plain_surfaces"
    let name = "No compressed pixel formats in CoreVideo"
    let subsystem = Subsystem.compositor

    static let formats = ["&BGA", "&8v0", "&8f0"]

    func run(_ context: TestContext) async throws -> Outcome {
        let checks = Self.formats.map { name -> (String, Bool) in
            let format = name.utf8.reduce(OSType(0)) { $0 << 8 | OSType($1) }
            let described = CVPixelFormatDescriptionCreateWithPixelFormatType(nil, format) != nil
            var buffer: CVPixelBuffer?
            let attributes = [kCVPixelBufferIOSurfacePropertiesKey: [:]] as CFDictionary
            let made = CVPixelBufferCreate(nil, 1280, 720, format, attributes, &buffer) == kCVReturnSuccess
            return ("CoreVideo neither describes nor allocates '\(name)'", !described && !made)
        }
        return .judged(checks, Metrics())
    }
}
