import Foundation
import HWTestCore
import HWTestGPU
import HWTestGPUModels
import HWTestKit
import Metal
import simd

struct ThreeDPipelineTest: HWTest {
    let id = "gpu.3d.pipeline"
    let name = "3D pipeline: perspective, reverse-Z, culling, indexed offsets, blend, depth clamp"
    let subsystem = Subsystem.metal

    func run(_: TestContext) async throws -> Outcome {
        let gpu = try GPU.make()
        let r = try await ThreeDPipelineRun.pipeline(gpu)
        var m = Metrics()
        m.set("gpu_ms", r.gpuMs, digits: 2)
        m.set("revz_center_depth", Double(r.revZCenterDepth), digits: 4)
        m.set("revz_side_depth", Double(r.revZSideDepth), digits: 4)
        m.set("revz_bg_depth", Double(r.revZBgDepth), digits: 4)
        m.set("persp_near_edges", r.perspNearPeriod)
        m.set("persp_far_edges", r.perspFarPeriod)
        m.set("blend_depth_delta", Double(r.blendDepthDelta), digits: 6)
        m.set("scissor_leak", r.scissorLeak)
        return .judged(r.checks(), m, proof: gpu.proof).onRawPath(gpu)
    }
}

struct ThreeDShadowsLightingTest: HWTest {
    let id = "gpu.3d.shadows_lighting"
    let name = "3D shadows & lighting: PCF shadow map, normal map, cubemap skybox, stencil outline, HDR ACES"
    let subsystem = Subsystem.metal

    func run(_: TestContext) async throws -> Outcome {
        let gpu = try GPU.make()
        let r = try await ThreeDLightingRun.shadowsLighting(gpu)
        let ratio = r.shadowFloorLuma > 0 ? r.litFloorLuma / r.shadowFloorLuma : 0
        var m = Metrics()
        m.set("gpu_ms", r.gpuMs, digits: 2)
        m.set("hdr_nan_inf", r.hdrNanInfCount)
        m.set("hdr_max", Double(r.hdrMaxValue), digits: 2)
        m.set("shadow_floor_luma", Double(r.shadowFloorLuma), digits: 3)
        m.set("lit_floor_luma", Double(r.litFloorLuma), digits: 3)
        m.set("shadow_contrast", Double(ratio), digits: 2)
        m.set("sky_face_delta", Double(simd_length(r.skyLeftRGB - r.skyRightRGB)), digits: 3)
        m.set("outline_pixels", r.outlinePixels)
        m.set("tonemap_max_luma", Double(r.tonemapMaxLuma), digits: 3)
        return .judged(r.checks(), m, proof: gpu.proof).onRawPath(gpu)
    }
}

struct ThreeDInstancedMsaaTest: HWTest {
    let id = "gpu.3d.instanced_msaa"
    let name = "3D instanced MSAA: compute-to-indirect 256 instances into 4x memoryless MSAA + depth"
    let subsystem = Subsystem.metal

    func run(_: TestContext) async throws -> Outcome {
        let gpu = try GPU.make()
        let r = try await ThreeDPipelineRun.instancedMsaa(gpu)
        var m = Metrics()
        m.set("gpu_ms", r.gpuMs, digits: 2)
        m.set("indirect_instances", Int(r.indirectInstances))
        m.set("coverage_fraction", Double(r.nonBgFraction), digits: 3)
        m.set("msaa_edge_pixels", r.msaaEdgePixels)
        m.set("msaa_interior_clean", r.msaaInteriorClean)
        return .judged(r.checks(), m, proof: gpu.proof).onRawPath(gpu)
    }
}

struct ThreeDDeferredMrtTest: HWTest {
    let id = "gpu.3d.deferred_mrt"
    let name = "3D deferred MRT: 3-target G-buffer + stored depth32Float + 4-light shading pass"
    let subsystem = Subsystem.metal

    func run(_: TestContext) async throws -> Outcome {
        let gpu = try GPU.make()
        let r = try await ThreeDLightingRun.deferredMrt(gpu)
        var m = Metrics()
        m.set("gpu_ms", r.gpuMs, digits: 2)
        m.set("normal_nans", r.normalNanCount)
        m.set("floor_normal_len", Double(r.floorNormalLen), digits: 3)
        m.set("cube_normal_len", Double(r.cubeNormalLen), digits: 3)
        m.set("floor_pos_y", Double(r.floorPosY), digits: 3)
        m.set("cube_pos_y", Double(r.cubePosY), digits: 3)
        m.set("cube_depth", Double(r.cubeDepth), digits: 4)
        m.set("floor_depth", Double(r.floorDepth), digits: 4)
        m.set("sky_depth", Double(r.skyDepth), digits: 4)
        return .judged(r.checks(), m, proof: gpu.proof).onRawPath(gpu)
    }
}
