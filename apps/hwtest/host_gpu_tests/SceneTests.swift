import Foundation
import HWTestCore
import HWTestGPU
import HWTestScenes
import Metal
import XCTest

/// Every GPU scene on this Mac's GPU, the shaders compiled from their sources: a scene whose CPU reference is wrong
/// fails here before it ever reaches the Switch.
final class SceneTests: XCTestCase {
    private func makeGPU(strictMath: Bool = false) throws -> GPU {
        try HostFacts.makeGPU(
            shaders: ["HWTest.metal", "Scenes.metal", "FramebufferFetch.metal"],
            strictMath: strictMath
        )
    }

    @discardableResult
    private func assertScene(
        _ id: String, strictMath: Bool = false, checks expectedChecks: Int? = nil, _ message: String = ""
    ) async throws -> (GPU, SceneResult) {
        let gpu = try makeGPU(strictMath: strictMath)
        let scene = try XCTUnwrap(Scenes.all.first { $0.id == id })
        let result = try await scene.run(gpu)
        XCTAssertTrue(result.passed, result.reasons(limit: 8).joined(separator: "; "))
        if let expectedChecks {
            if message.isEmpty { XCTAssertEqual(result.checks.count, expectedChecks) }
            else { XCTAssertEqual(result.checks.count, expectedChecks, message) }
        }
        return (gpu, result)
    }

    /// Scenes whose reference off the driver is Metal's safe math. gpu.sm53_probe's rounds each half op to half
    /// before it widens; the apps' -ffast-math lets Apple's compiler keep the f32 result instead (MSL 1.6.3, 8).
    private static let safeMathScenes: Set = ["gpu.sm53_probe"]

    func testEverySceneMatchesItsReferenceOnThisMac() async throws {
        let gpu = try makeGPU(), safeMath = try makeGPU(strictMath: true)
        let host = HostFacts.fields(gpu.device)
        print("Scenes \(host)")
        for scene in Scenes.all {
            let result = try await scene.run(Self.safeMathScenes.contains(scene.id) ? safeMath : gpu)
            XCTAssertTrue(
                result.passed, "\(scene.id) on \(host): \(result.reasons(limit: 4).joined(separator: "; "))"
            )
        }
    }

    func testKernelShadowOnThisMac() async throws { try await assertScene("gpu.gm20b.kernel_shadow") }
    func testXRKernelStoreOnThisMac() async throws { try await assertScene("gpu.gm20b.xr_kernel_store") }
    func testXRKernelReadOnThisMac() async throws { try await assertScene("gpu.gm20b.xr_kernel_read") }

    func testFramebufferFetchOnThisMac() async throws {
        try await assertScene(
            "gpu.gm20b.framebuffer_fetch", checks: 4 * 7 * 2 * 2, "4 formats, 7 modes, interlocked and default, 2 reads"
        )
    }

    func testFramebufferFetchDepthOnThisMac() async throws {
        let (gpu, result) = try await assertScene("gpu.gm20b.framebuffer_fetch_depth")
        XCTAssertEqual(result.checks.count, [1, 2, 4, 8].filter(gpu.device.supportsTextureSampleCount).count * 6)
    }

    func testFetchBlendOrderOnThisMac() async throws {
        try await assertScene("gpu.gm20b.fetch_blend_order", checks: 29)
    }

    func testMSAAResolveIntoLevelsSlicesAndPlanesOnThisMac() async throws {
        try await assertScene(
            "gpu.msaa.resolve",
            checks: 2 * 2 * 23,
            "two formats, resolved and drawn, 23 subresources each"
        )
    }

    func testInterlockSpinOnThisMac() async throws {
        try await assertScene(
            "gpu.gm20b.interlock_spin", checks: 3 * 3 * 5, "plain, interlock and default arms, 3 layer counts, 5 runs"
        )
    }

    func testArchiveMissOnThisMac() async throws { try await assertScene("gpu.gm20b.archive_miss") }

    func testStoredMSAAOnThisMac() async throws {
        let (gpu, result) = try await assertScene("gpu.gm20b.stored_msaa")
        let perCount = gpu.device.areProgrammableSamplePositionsSupported ? 20 : 19
        XCTAssertEqual(result.checks.count, [2, 4].filter(gpu.device.supportsTextureSampleCount).count * perCount)
    }

    func testPassFusionOnThisMac() async throws { try await assertScene("gpu.gm20b.pass_fusion", checks: 12) }
    func testSM53ProbeControlOnThisMac() async throws { try await assertScene("gpu.sm53_probe", strictMath: true) }
    func testHalfArithmeticOnThisMac() async throws { try await assertScene("gpu.compute.half_alu", strictMath: true) }
    func testSimdGroupOnThisMac() async throws { try await assertScene("gpu.compute.simd_group") }
    func testRasterOrderOnThisMac() async throws { try await assertScene("gpu.gm20b.raster_order") }

    func testSM53CandidateSemantics() {
        XCTAssertEqual(SM53Reference.flushedHalf(Float16(bitPattern: 1)).bitPattern, 0)
        XCTAssertEqual(SM53Reference.flushedHalf(Float16(bitPattern: 0x8001)).bitPattern, 0x8000_0000)
        XCTAssertEqual(SM53Reference.flushedHalf(Float16(bitPattern: 0x0400)), 0x1p-14)
        let aboveMidpoint = Float(bitPattern: 0x3880_1001)
        XCTAssertEqual(Float16(aboveMidpoint).bitPattern, 0x0401)
        XCTAssertEqual(SM53Reference.truncatedSource(aboveMidpoint).bitPattern, 0x0400)
        XCTAssertEqual(SM53Reference.truncatedSource(.greatestFiniteMagnitude).bitPattern, 0x7BFF)
        XCTAssertEqual(SM53Reference.truncatedSource(-.greatestFiniteMagnitude).bitPattern, 0xFBFF)
        XCTAssertEqual(SM53Reference.truncatedSource(.infinity).bitPattern, 0x7C00)
        XCTAssertTrue(SM53Reference.truncatedSource(.nan).isNaN)
        let halfSubnormal = SM53Reference.halfResult(Float16(bitPattern: 0x1D), Float16(bitPattern: 0x803B), 1)
        XCTAssertEqual(halfSubnormal[0].bitPattern, 0x8000_0000)
    }

    func testPlacementHeapOnThisMac() async throws { try await assertScene("gpu.heap.placement", checks: 4) }
}
