import Foundation

/// Parsed snapshot of debug kernel sysctl `kern.switch_suspend_status`.
public struct PowerSuspendStatus: Equatable, Sendable {
    public let sc7Ready: Bool
    public let blocker: String
    public let sleeps: UInt64
    public let reason: String
    public let wakeType: String
    public let dark: Bool
    public let asleepMs: UInt64
    public let avgMa: Int
    public let gaugeOk: Bool
    public let pmcArmed: UInt64
    public let socRtc: Bool
    public let wowlUp: Bool
    public let wowlAssoc: Bool
    public let wowlArmed: Bool
    public let wowlResumes: UInt64
    public let wowlFallbacks: UInt64
    public let sc7Aborts: UInt64
    public let smmuLost: Int
    public let sleepMs: UInt64
    public let wakeMs: UInt64
    public let steps: UInt64
    public let hasAppleLpm: Int
    public let cpusInit: Bool
    public let idlePreventers: [String]
    public let sysPreventers: [String]
    public let prevMark: UInt32
    public let prevFlags: UInt32
    public let prevCount: UInt64
    public let prevName: String

    public static func parse(_ line: String) -> PowerSuspendStatus? {
        let fields = KernelLine.fields(line)
        guard let sc7Raw = fields["sc7"], let sleepsRaw = fields["sleeps"], let sleeps = UInt64(sleepsRaw) else {
            return nil
        }
        return PowerSuspendStatus(
            sc7Ready: sc7Raw == "1",
            blocker: fields["blocker"] ?? "unknown",
            sleeps: sleeps,
            reason: fields["reason"] ?? "none",
            wakeType: fields["wake_type"] ?? "none",
            dark: fields["dark"] == "1",
            asleepMs: UInt64(fields["asleep_ms"] ?? "") ?? 0,
            avgMa: Int(fields["avg_ma"] ?? "") ?? 0,
            gaugeOk: fields["gauge_ok"] == "1",
            pmcArmed: parseUInt64(fields["pmc_armed"]) ?? 0,
            socRtc: fields["soc_rtc"] == "1",
            wowlUp: fields["wowl_up"] == "1",
            wowlAssoc: fields["wowl_assoc"] == "1",
            wowlArmed: fields["wowl_armed"] == "1",
            wowlResumes: UInt64(fields["wowl_resumes"] ?? "") ?? 0,
            wowlFallbacks: UInt64(fields["wowl_fallbacks"] ?? "") ?? 0,
            sc7Aborts: UInt64(fields["sc7_aborts"] ?? "") ?? 0,
            smmuLost: Int(fields["smmu_lost"] ?? "") ?? 0,
            sleepMs: UInt64(fields["sleep_ms"] ?? "") ?? 0,
            wakeMs: UInt64(fields["wake_ms"] ?? "") ?? 0,
            steps: parseUInt64(fields["steps"]) ?? 0,
            hasAppleLpm: Int(fields["has_applelpm"] ?? "") ?? -1,
            cpusInit: fields["cpus_init"] == "1",
            idlePreventers: parseList(fields["idle_preventers"]),
            sysPreventers: parseList(fields["sys_preventers"]),
            prevMark: UInt32(parseUInt64(fields["prev_mark"]) ?? 0),
            prevFlags: UInt32(parseUInt64(fields["prev_flags"]) ?? 0),
            prevCount: UInt64(fields["prev_count"] ?? "") ?? 0,
            prevName: fields["prev_name"] ?? "none"
        )
    }

    public static func parseUInt64(_ token: String?) -> UInt64? {
        guard let token, !token.isEmpty else { return nil }
        if token.hasPrefix("0x") || token.hasPrefix("0X") {
            return UInt64(token.dropFirst(2), radix: 16)
        }
        return UInt64(token, radix: 10)
    }

    private static func parseList(_ token: String?) -> [String] {
        guard let token, !token.isEmpty, token != "none" else { return [] }
        return token.split(separator: ",").map(String.init).filter { !$0.isEmpty }
    }
}

public enum PowerLastBootVerdict: Equatable, Sendable {
    case cleanShutdown
    case skipped(String)
    case failed(String)

    public static let flagDeadline: UInt32 = 1 << 0
    public static let flagPanicReset: UInt32 = 1 << 1

    public static func evaluate(mark: UInt32, flags: UInt32, name: String) -> PowerLastBootVerdict {
        let hex = String(format: "0x%02x", mark)
        if (flags & flagPanicReset) != 0 {
            return .failed("last boot ended in a panic warm reset at \(hex) (\(name))")
        }
        if (flags & flagDeadline) != 0 {
            return .failed("last shutdown hit the deadline at \(hex) (\(name))")
        }
        if mark == 0x6e {
            return .cleanShutdown
        }
        if mark == 0x6f {
            return .failed("MAX77620 soft reset did not power off (\(hex) \(name))")
        }
        if (0x60 ... 0x6d).contains(mark) {
            return .failed("last shutdown stopped before PMIC off at \(hex) (\(name))")
        }
        if (0x20 ... 0x5e).contains(mark) {
            return .failed("last boot hung during SC7 at \(hex) (\(name))")
        }
        if (0x11 ... 0x13).contains(mark) {
            return .failed("last boot did not reach boot complete (\(hex) \(name))")
        }
        return .skipped("last boot did not run a clean shutdown (\(hex) \(name))")
    }
}

public enum PowerPreventerAudit {
    /// Switch drivers that must never remain in IOPMrootDomain IdleSleepPreventers at rest.
    public static let forbiddenIdleDrivers: Set<String> = [
        "SwitchSuspend", "SwitchAudio", "SwitchWLAN", "SwitchBluetooth",
        "SwitchDisplayPort", "SwitchTouch", "SwitchMotion", "SwitchJoyCon",
    ]

    public static func unexpectedIdlePreventers(in preventers: [String], onBattery: Bool) -> [String] {
        preventers.filter { name in
            if forbiddenIdleDrivers.contains(name) { return true }
            if onBattery && name == "SwitchXUDC" { return true }
            return false
        }
    }
}

public enum PowerSleepStepAudit {
    /// Steps in SwitchSleepSteps.h (relative to SWITCH_STEP_SLEEP = 0x20) marked on every full SC7 cycle.
    public static let requiredSteps: [(bit: UInt64, name: String)] = [
        (0x00, "sleep"),
        (0x01, "sleep_als"),
        (0x02, "sleep_display"),
        (0x03, "sleep_gpu"),
        (0x04, "sleep_touch"),
        (0x05, "sleep_motion"),
        (0x06, "sleep_joycon"),
        (0x07, "sleep_usb"),
        (0x08, "sleep_bluetooth"),
        (0x09, "sleep_wifi"),
        (0x0a, "sleep_host1x"),
        (0x0b, "sleep_audio"),
        (0x0c, "sleep_thermal"),
        (0x0d, "sleep_se"),
        (0x0e, "sleep_nvram"),
        (0x0f, "sleep_rtc"),
        (0x10, "sleep_battery"),
        (0x11, "sleep_pmc_wake"),
        (0x12, "sleep_bpmp"),
        (0x13, "sleep_journal"),
        (0x14, "sleep_sd"),
        (0x15, "sleep_i2c"),
        (0x20, "resume"),
        (0x25, "wake_bpmp"),
        (0x26, "wake_rtc"),
        (0x27, "wake_smmu"),
        (0x28, "wake_se"),
        (0x29, "wake_sd"),
        (0x30, "wake_battery"),
        (0x31, "wake_thermal"),
        (0x32, "wake_sensors"),
        (0x33, "wake_host1x"),
        (0x34, "wake_gpu"),
        (0x35, "wake_audio"),
        (0x36, "wake_wifi"),
        (0x37, "wake_bluetooth"),
        (0x38, "wake_usb"),
        (0x39, "wake_joycon"),
        (0x3a, "wake_motion"),
        (0x3b, "wake_touch"),
        (0x3c, "wake_display"),
        (0x3d, "wake_als"),
        (0x3f, "awake"),
    ]

    public static let requiredMask: UInt64 = requiredSteps.reduce(0) { $0 | (1 << $1.bit) }

    public static func missingSteps(in mask: UInt64) -> [String] {
        requiredSteps.compactMap { step in
            (mask & (1 << step.bit)) == 0 ? step.name : nil
        }
    }
}
