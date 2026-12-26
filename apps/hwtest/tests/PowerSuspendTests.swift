import Darwin
import Foundation
import HWTestCore
import HWTestKit
import HWTestShared
import UIKit

/// Verifies SwitchSuspend SC7 readiness, Tegra AO RTC health, `/product/has-applelpm == 0`,
/// IOPMrootDomain sleep preventers, and SwitchPower policy readiness.
struct PowerSC7ReadyTest: HWTest {
    let id = "system.sc7_ready"
    let name = "SC7 deep sleep readiness, RTC and sleep preventers"
    let subsystem = Subsystem.system

    static let policySysctl = "kern.switch_power_policy"

    func run(_ context: TestContext) async throws -> Outcome {
        try await KernelSysctl.withSuspendStatus { status in
            let batteryState = await MainActor.run { () -> UIDevice.BatteryState in
                UIDevice.current.isBatteryMonitoringEnabled = true
                return UIDevice.current.batteryState
            }
            let onBattery = batteryState == .unplugged
            let badIdle = PowerPreventerAudit.unexpectedIdlePreventers(in: status.idlePreventers, onBattery: onBattery)

            var policyReady = false
            var policyBootDone = false
            let policyRead = KernelSysctl.string(Self.policySysctl)
            if case .value(let policyLine) = policyRead {
                let pf = KernelLine.fields(policyLine)
                policyReady = pf["ready"] == "1"
                policyBootDone = pf["boot_done"] == "1"
            }

            var metrics = Metrics()
            metrics.set("sc7", status.sc7Ready ? 1 : 0)
            metrics.set("blocker", status.blocker)
            metrics.set("soc_rtc", status.socRtc ? 1 : 0)
            metrics.set("sleeps", Int(status.sleeps))
            metrics.set("sc7_aborts", Int(status.sc7Aborts))
            metrics.set("has_applelpm", status.hasAppleLpm)
            metrics.set("cpus_init", status.cpusInit ? 1 : 0)
            metrics.set("on_battery", onBattery ? 1 : 0)
            metrics.set(
                "idle_preventers",
                status.idlePreventers.isEmpty ? "none" : status.idlePreventers.joined(separator: ",")
            )
            metrics.set(
                "sys_preventers",
                status.sysPreventers.isEmpty ? "none" : status.sysPreventers.joined(separator: ",")
            )
            metrics.set("policy_ready", policyReady ? 1 : 0)

            var checks: [(String, Bool)] = [
                ("SwitchSuspend reports sc7=1 and blocker=none", status.sc7Ready && status.blocker == "none"),
                ("Tegra AO RTC usable (soc_rtc=1)", status.socRtc),
                ("no BPMP SC7 entry aborts (sc7_aborts=0)", status.sc7Aborts == 0),
                ("ADT /product/has-applelpm is 0", status.hasAppleLpm == 0),
                ("all CPUs registered for sleep (cpus_init=1)", status.cpusInit),
                ("no SystemSleepPreventers held at rest", status.sysPreventers.isEmpty),
                (
                    "no unexpected IdleSleepPreventers (\(badIdle.joined(separator: ",")))",
                    badIdle.isEmpty
                ),
            ]
            if case .value = policyRead {
                checks.append(("SwitchPower policy ready and boot complete", policyReady && policyBootDone))
            }
            return .judged(checks, metrics)
        }
    }
}

/// Inspects the MAX77620 battery-backed RTC durable mark from the previous boot (`SwitchPowerTrail`).
/// Passes after a clean slide-to-power-off / shutdown / restart (`0x6e`), fails on any panic warm reset,
/// shutdown deadline timeout, partial shutdown, or mid-SC7 hang, and skips if the prior boot never ran shutdown.
struct PowerLastBootCleanTest: HWTest {
    let id = "system.last_boot_clean"
    let name = "Previous boot shutdown/SC7 durable power trail mark"
    let subsystem = Subsystem.system

    func run(_ context: TestContext) async throws -> Outcome {
        try await KernelSysctl.withSuspendStatus { status in
            var metrics = Metrics()
            metrics.set("prev_mark", String(format: "0x%02x", status.prevMark))
            metrics.set("prev_flags", String(format: "0x%x", status.prevFlags))
            metrics.set("prev_count", Int(status.prevCount))
            metrics.set("prev_name", status.prevName)

            switch PowerLastBootVerdict.evaluate(
                mark: status.prevMark, flags: status.prevFlags, name: status.prevName
            ) {
            case .cleanShutdown:
                return Outcome(.pass, metrics)
            case .skipped(let reason):
                return .skip(reason, metrics)
            case .failed(let reason):
                return .fail(reason, metrics)
            }
        }
    }
}
