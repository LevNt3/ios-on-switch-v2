import HWTestCore
import XCTest

/// gpu.path.commit_latency's scale_wait arm stops at its unreached wait after encoder 8, while scale_event crosses its
/// inlined leased signal (gm20bEventsCrossAhead) and encodes ahead like scale.
final class EncodeAheadBoundTests: XCTestCase {
    func wait(_ pipelined: Double) -> String? {
        EncodeAheadBound.failure("scale_wait", pipelined: pipelined, encoders: 15, passes: 15, eventAfter: 8)
    }

    func testTheWaitShapeEncodesTheEncodersBeforeItsWait() {
        XCTAssertNil(wait(8))
        XCTAssertNil(wait(7.5))
    }

    func testAnEncodeAheadGivenBackAtTheWaitFails() {
        XCTAssertEqual(wait(0), "scale_wait: 0.0 of the 8 encoders before the event encoded ahead")
        XCTAssertNotNil(wait(6.9))
    }

    func testAnEncodeAheadPastTheWaitFails() {
        XCTAssertEqual(wait(8.0625), "scale_wait: 8.0625 encoders encoded ahead past the event after encoder 8")
    }

    func testAShapeWithoutAnUnreachedWaitLeavesTheCommitAtMostItsLastHandOff() {
        XCTAssertNil(EncodeAheadBound.failure("scale", pipelined: 10, encoders: 15, passes: 15, eventAfter: nil))
        XCTAssertNil(EncodeAheadBound.failure("scale_event", pipelined: 12, encoders: 15, passes: 15, eventAfter: nil))
        XCTAssertNotNil(EncodeAheadBound.failure("scale", pipelined: 9.9, encoders: 15, passes: 15, eventAfter: nil))
        XCTAssertNil(EncodeAheadBound.failure("one_pass", pipelined: 0, encoders: 1, passes: 1, eventAfter: nil))
    }
}
