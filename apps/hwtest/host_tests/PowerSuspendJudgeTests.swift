import Foundation
import HWTestCore
import XCTest

final class PowerSuspendJudgeTests: XCTestCase {
    static let sampleLine =
        "sc7=1 blocker=none sleeps=2 reason=pwrbtn wake_type=User dark=0 asleep_ms=14320 avg_ma=-12 gauge_ok=1 "
            + "pmc_armed=0x8000000004004000 soc_rtc=1 wowl_up=1 wowl_assoc=1 wowl_mb=1 wowl_eligible=1 wowl_armed=1 "
            + "wowl_resumes=2 wowl_fallbacks=0 wowl_pci=0x0 wowl_ucode=0x0 awdl=0 sc7_aborts=0 smmu_lost=0 "
            + "sleep_ms=48 wake_ms=135 steps=0xbfff03e1003fffff has_applelpm=0 cpus_init=1 "
            + "idle_preventers=IODisplayWrangler "
            + "sys_preventers=none prev_mark=0x6e prev_flags=0x0 prev_count=19 "
            + "prev_name=panel_dark,_MAX77620_soft_reset_next"

    func testParsesSuspendStatusAndRequiredSteps() {
        let status = PowerSuspendStatus.parse(Self.sampleLine)
        XCTAssertNotNil(status)
        guard let status else { return }
        XCTAssertTrue(status.sc7Ready)
        XCTAssertEqual(status.blocker, "none")
        XCTAssertEqual(status.sleeps, 2)
        XCTAssertEqual(status.reason, "pwrbtn")
        XCTAssertEqual(status.asleepMs, 14_320)
        XCTAssertEqual(status.avgMa, -12)
        XCTAssertTrue(status.gaugeOk)
        XCTAssertTrue(status.socRtc)
        XCTAssertEqual(status.sc7Aborts, 0)
        XCTAssertEqual(status.smmuLost, 0)
        XCTAssertEqual(status.sleepMs, 48)
        XCTAssertEqual(status.wakeMs, 135)
        XCTAssertEqual(status.hasAppleLpm, 0)
        XCTAssertTrue(status.cpusInit)
        XCTAssertEqual(status.idlePreventers, ["IODisplayWrangler"])
        XCTAssertEqual(status.sysPreventers, [])
        XCTAssertEqual(status.prevMark, 0x6e)
        XCTAssertEqual(status.prevFlags, 0)
        XCTAssertEqual(PowerSleepStepAudit.missingSteps(in: status.steps), [])
    }

    func testMissingSleepStepNamesExactComponent() {
        let withoutAudioWake = PowerSleepStepAudit.requiredMask & ~(UInt64(1) << 0x35)
        XCTAssertEqual(PowerSleepStepAudit.missingSteps(in: withoutAudioWake), ["wake_audio"])
    }

    func testXudcPreventerAllowedPluggedInRejectedOnBattery() {
        XCTAssertEqual(
            PowerPreventerAudit.unexpectedIdlePreventers(in: ["IODisplayWrangler", "SwitchXUDC"], onBattery: false),
            []
        )
        XCTAssertEqual(
            PowerPreventerAudit.unexpectedIdlePreventers(in: ["IODisplayWrangler", "SwitchXUDC"], onBattery: true),
            ["SwitchXUDC"]
        )
        XCTAssertEqual(
            PowerPreventerAudit.unexpectedIdlePreventers(in: ["SwitchAudio", "SwitchXUDC"], onBattery: false),
            ["SwitchAudio"]
        )
    }

    func testLastBootVerdictClassifiesEveryPhase() {
        XCTAssertEqual(
            PowerLastBootVerdict.evaluate(mark: 0x6e, flags: 0, name: "panel_dark"),
            .cleanShutdown
        )
        if case .failed(let why) = PowerLastBootVerdict.evaluate(
            mark: 0x6e, flags: PowerLastBootVerdict.flagPanicReset, name: "panel_dark"
        ) {
            XCTAssertTrue(why.contains("panic"))
        } else {
            XCTFail("expected panic flag to fail")
        }
        if case .failed(let why) = PowerLastBootVerdict.evaluate(
            mark: 0x64, flags: PowerLastBootVerdict.flagDeadline, name: "first_vfs_unmountall_done"
        ) {
            XCTAssertTrue(why.contains("deadline"))
        } else {
            XCTFail("expected deadline flag to fail")
        }
        if case .failed(let why) = PowerLastBootVerdict.evaluate(
            mark: 0x64, flags: 0, name: "first_vfs_unmountall_done"
        ) {
            XCTAssertTrue(why.contains("before PMIC off"))
        } else {
            XCTFail("expected partial shutdown to fail")
        }
        if case .failed(let why) = PowerLastBootVerdict.evaluate(
            mark: 0x32, flags: 0, name: "sleep_bpmp"
        ) {
            XCTAssertTrue(why.contains("SC7"))
        } else {
            XCTFail("expected mid-SC7 hang to fail")
        }
        if case .skipped = PowerLastBootVerdict.evaluate(mark: 0x1f, flags: 0, name: "boot_complete") {
        } else {
            XCTFail("expected boot_complete without shutdown to skip")
        }
        if case .skipped = PowerLastBootVerdict.evaluate(mark: 0x00, flags: 0, name: "none") {
        } else {
            XCTFail("expected cold boot to skip")
        }
    }
}
