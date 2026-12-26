import HWTestCore
import HWTestKit
import HWTestShared

/// Whether host1x routes a class 0x70 stream to DC A, and whether a WAIT_SYNCPT ahead of it holds the DC writes
/// (drivers/NativeMobileDisplay/SwitchDcHost1xClassProbe.h, debug kernels): the kernel submits it on the display's own
/// host1x channel, increments the gate syncpoint itself, and reports what landed. A finding, not a judgement of the
/// driver: class70=routes with held=1 means a producer's syncpoint could latch a flip with no CPU
/// (display.x1.host1x_flip runs that); ignored means host1x ran past the words and DC A took none; faults means the
/// channel stopped at them (CBSTAT's class and offset say where). Runs after every other shared test: it may stop the
/// display's host1x channel for 50 ms.
public struct DcHost1xClassTest: HWTest {
    public let id = "gpu.x1.dc_host1x_class"
    public let name = "host1x class 0x70 stream to DC A behind a WAIT_SYNCPT"
    public let subsystem = Subsystem.display

    public static let sysctl = "debug.switch_display_dc_host1x_class"
    public static let verdicts: Set<String> = ["routes", "ignored", "faults", "partial"]

    public init() {}

    public func run(_ context: TestContext) async throws -> Outcome {
        KernelSysctl.triggered(Self.sysctl) { line in
            let fields = Self.fields(line)
            var metrics = KernelLine.metrics(
                fields, keys: ["class70", "held", "dc_syncpt", "scratch", "scratch_cpu", "gate", "reason"]
            )
            for (key, label) in [
                ("DMAGET", "dmaget"),
                ("class", "cb_class"),
                ("offset", "cb_offset"),
                ("CBREAD", "cbread"),
            ] {
                if let value = fields[key] { metrics.set(label, value) }
            }
            return .judged(
                [
                    (
                        "the probe ran and gave a verdict (class70 = routes, ignored, faults or partial)",
                        Self.verdicts.contains(fields["class70"] ?? "")
                    ),
                ], metrics
            )
        }
    }

    /// "key=value" tokens, and "NAME value" pairs of the channel's description.
    public static func fields(_ line: String) -> [String: String] {
        let tokens = line.split(separator: " ").map(String.init)
        var fields: [String: String] = [:]
        for (index, token) in tokens.enumerated() {
            if let equals = token.firstIndex(of: "=") {
                fields[String(token[..<equals])] = String(token[token.index(after: equals)...])
            } else if index + 1 < tokens.count, !tokens[index + 1].contains("=") {
                fields[token] = tokens[index + 1]
            }
        }
        return fields
    }
}
