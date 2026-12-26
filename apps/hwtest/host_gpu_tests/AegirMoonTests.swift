import Foundation
import HWTestCore
import HWTestGPU
import Metal
import XCTest

/// gpu.gm20b.aegir_moon on this Mac's GPU: Aegir's frame holds the bytes the device test judges against
final class AegirMoonTests: XCTestCase {
    func testTheMoonFrameHoldsMetalsBytes() async throws {
        let gpu = try HostFacts.makeGPU(shaders: ["AegirMoon.metal"])
        let reading = try await AegirMoon.run(gpu)
        let samples = AegirMoon.samples(reading).map { "\($0)=\($1)" }.joined(separator: " ")
        print("aegir_moon on \(gpu.device.name): \(samples)")
        for (check, off) in AegirMoon.misses(reading) {
            XCTAssertEqual(off, 0, "\(check): \(samples)")
        }
    }
}
