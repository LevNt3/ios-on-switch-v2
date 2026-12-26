import Foundation
import HWTestCore
import HWTestGPU
import HWTestGPUModels
import Metal
import XCTest

final class ThreeDTests: XCTestCase {
    private func makeGPU() throws -> GPU {
        try HostFacts.makeGPU(shaders: ["ThreeD.metal"])
    }

    func testPipeline() async throws {
        let r = try await ThreeDPipelineRun.pipeline(makeGPU())
        for (name, ok) in r.checks() { XCTAssertTrue(ok, "gpu.3d.pipeline failed '\(name)': \(r)") }
    }

    func testShadowsLighting() async throws {
        let r = try await ThreeDLightingRun.shadowsLighting(makeGPU())
        for (name, ok) in r.checks() { XCTAssertTrue(ok, "gpu.3d.shadows_lighting failed '\(name)': \(r)") }
    }

    func testInstancedMsaa() async throws {
        let r = try await ThreeDPipelineRun.instancedMsaa(makeGPU())
        for (name, ok) in r.checks() { XCTAssertTrue(ok, "gpu.3d.instanced_msaa failed '\(name)': \(r)") }
    }

    func testDeferredMrt() async throws {
        let r = try await ThreeDLightingRun.deferredMrt(makeGPU())
        for (name, ok) in r.checks() { XCTAssertTrue(ok, "gpu.3d.deferred_mrt failed '\(name)': \(r)") }
    }
}
