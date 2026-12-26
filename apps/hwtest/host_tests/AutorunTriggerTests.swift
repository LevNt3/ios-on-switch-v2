import Foundation
import HWTestCore
import XCTest

final class AutorunTriggerTests: XCTestCase {
    var root: URL!

    override func setUpWithError() throws {
        root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        try FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
    }

    override func tearDownWithError() throws {
        try? FileManager.default.removeItem(at: root)
    }

    func testConsumeMatchesOnceAndRemovesFile() throws {
        let trigger = root.appendingPathComponent(AutorunTrigger.fileName)
        try "B1-20261205-120000\n".write(to: trigger, atomically: true, encoding: .utf8)

        XCTAssertTrue(AutorunTrigger.consume(in: root, runID: "B1-20261205-120000"))
        XCTAssertFalse(FileManager.default.fileExists(atPath: trigger.path))
        XCTAssertFalse(AutorunTrigger.consume(in: root, runID: "B1-20261205-120000"))
    }

    func testConsumeRejectsMismatchAndStillRemovesFile() throws {
        let trigger = root.appendingPathComponent(AutorunTrigger.fileName)
        try "B1-20261205-120000".write(to: trigger, atomically: true, encoding: .utf8)

        XCTAssertFalse(AutorunTrigger.consume(in: root, runID: "B1-20261205-999999"))
        XCTAssertFalse(FileManager.default.fileExists(atPath: trigger.path))
    }

    func testMissingAndEmptyTriggerReturnFalse() throws {
        XCTAssertFalse(AutorunTrigger.consume(in: root, runID: "B1-20261205-120000"))
        let trigger = root.appendingPathComponent(AutorunTrigger.fileName)
        try "   \n".write(to: trigger, atomically: true, encoding: .utf8)
        XCTAssertFalse(AutorunTrigger.consume(in: root, runID: ""))
        XCTAssertFalse(FileManager.default.fileExists(atPath: trigger.path))
    }

    func testRunStoreIgnoresHiddenTriggerAndContinuedPopulatesEmptyIdentity() throws {
        let store = RunStore(directory: root)
        var staged = Report(bootUUID: "B1", ios: 27, started: Date(timeIntervalSince1970: 100), identity: [:])
        staged.plan(["gpu.clear.formats"])
        try staged.encoded().write(to: root.appendingPathComponent(staged.fileName))
        let trigger = root.appendingPathComponent(AutorunTrigger.fileName)
        try staged.run.id.write(to: trigger, atomically: true, encoding: .utf8)

        let loaded = store.recent(boot: "B1")
        XCTAssertEqual(loaded.count, 1)
        XCTAssertEqual(loaded[0].run.id, staged.run.id)

        let continued = loaded[0].continued(
            boot: "B1", at: Date(timeIntervalSince1970: 110),
            identity: ["boot_uuid": "B1", "build": "24B119"], available: ["gpu.clear.formats"]
        ) { id, outcome in
            TestRecord(
                id: id, subsystem: "gpu", name: id, interactive: false, outcome: outcome, milliseconds: 0,
                finished: Date(timeIntervalSince1970: 110)
            )
        }
        XCTAssertEqual(continued.cause, .none)
        XCTAssertEqual(continued.order, ["gpu.clear.formats"])
        XCTAssertEqual(continued.report.identity["build"], "24B119")
    }
}
