import Foundation
import HWTestCore
import HWTestGPU
import Metal
import XCTest

/// gpu.gm20b.bytes_address on this Mac's GPU: two setVertexBytes bindings have two addresses (magenta), one buffer bound
/// to both one (black)
final class BytesAddressTests: XCTestCase {
    func testTwoBytesBindingsHaveTwoAddresses() async throws {
        let gpu = try HostFacts.makeGPU(shaders: ["BytesAddress.metal"])
        let bytes = try await BytesAddress.run(gpu)
        let same = try await BytesAddress.run(gpu, same: true)
        XCTAssertEqual(bytes.pixel, [255, 0, 255, 255])
        XCTAssertEqual(same.pixel, [0, 0, 0, 0], "one buffer, one address")
    }
}
