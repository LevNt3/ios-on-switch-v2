import Foundation
import HWTestCore
import HWTestGPU
import HWTestScenes
import Metal
import XCTest

/// gpu.texture.fresh on this Mac's GPU: the first contents the driver writes are the ones Apple's GPUs read.
final class FreshTextureTests: XCTestCase {
    func testNewPrivateTexturesReadWhatAppleGPUsRead() async throws {
        let gpu = try HostFacts.makeGPU(shaders: ["HWTest.metal", "Scenes.metal", "FramebufferFetch.metal"])
        let scene = try XCTUnwrap(Scenes.all.first { $0.id == "gpu.texture.fresh" })
        let result = try await scene.run(gpu)
        XCTAssertTrue(result.passed, result.reasons(limit: 8).joined(separator: "; "))
    }
}
