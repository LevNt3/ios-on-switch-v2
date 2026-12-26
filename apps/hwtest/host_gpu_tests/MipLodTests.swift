import Foundation
import HWTestCore
import HWTestGPU
import HWTestGPUModels
import Metal
import XCTest

/// gpu.gm20b.mip_lod's references on this Mac's GPU, whose sampling is Metal's: every level arm within the tolerance of
/// the formula, every icon draw within MipLod.iconTolerance of the CPU's reference.
final class MipLodTests: XCTestCase {
    private func makeGPU() throws -> GPU {
        try HostFacts.makeGPU(shaders: ["HWTest.metal", "Scenes.metal", "MipLod.metal"])
    }

    func testLevelArmsFollowMetalsFormula() async throws {
        let levels = try await MipLod.levels(makeGPU())
        print("mip_lod \(levels.fields.joined(separator: ","))")
        XCTAssertEqual(levels.wrong, [])
    }

    func testIconDrawsMatchTheReference() async throws {
        let icon = try await MipLod.icon(makeGPU())
        for cell in icon.cells {
            print("mip_lod icon_\(cell.side) beyond=\(cell.beyond) max_diff=\(cell.maxDiff)")
            XCTAssertEqual(cell.beyond, 0, "icon \(cell.side)")
        }
    }
}
