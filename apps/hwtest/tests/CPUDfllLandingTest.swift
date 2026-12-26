import HWTestCore
import HWTestKit
import HWTestShared

/// The DFLL's rows asked from above and from below (drivers/SwitchPower/SwitchThermalDfllLanding.h, debug kernels):
/// the kernel asks each case's first rate, lets it settle, asks the row and measures the CPU's clock where it runs
/// 2, 10, 50 and 200 ms later, with the loop's registers beside each reading and the SoC's temperature at the start.
/// The run lands DfllLanding.landings times, one after another, and DfllLanding judges every landing's 200 ms readings;
/// the earlier ones are the settling, kept in the report.
struct CPUDfllLandingTest: HWTest {
    let id = "cpu.dfll_landing"
    let name = "DFLL rows land on the rate asked, from above and from below, in each of five landings"
    let subsystem = Subsystem.cpu

    static let sysctl = "debug.switch_perf_dfll_landing"

    func run(_ context: TestContext) async throws -> Outcome {
        var landings: [[String: String]] = []
        for _ in 0 ..< DfllLanding.landings {
            let read = KernelSysctl.trigger(Self.sysctl)
            guard case .value(let line) = read else { return KernelSysctl.skipOutcome(Self.sysctl, read.error) }
            landings.append(KernelLine.fields(line))
        }
        let (checks, metrics) = DfllLanding.judge(landings: landings)
        return .judged(checks, metrics)
    }
}
