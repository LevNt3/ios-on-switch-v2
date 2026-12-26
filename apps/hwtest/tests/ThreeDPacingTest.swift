import Foundation
import HWTestCore
import HWTestGPU
import HWTestGPUModels
import HWTestKit
import HWTestShared
import Metal
import QuartzCore
import simd
import UIKit

struct ThreeDPacingTest: HWTest {
    let id = "gpu.3d.pacing"
    let name = "3D live pacing: 60 Hz full-screen shadow map + 64 instanced PBR meshes + skybox + HDR ACES"
    let subsystem = Subsystem.metal
    var timeout: TimeInterval { 30 }

    static let warmupFrames = 10, measuredFrames = 120, gridSide = 8

    func run(_ context: TestContext) async throws -> Outcome {
        let gpu = try GPU.make()
        let resources = try await ThreeDPacingResources(gpu: gpu)
        let probe = try await resources.verifyProbeFrame()
        let (report, paths) = try await MetalBreakdownRun.execute(
            context, gpu: gpu, warmupFrames: Self.warmupFrames, measuredFrames: Self.measuredFrames,
            ringSlots: ThreeDPacingResources.ringSlots
        ) { commands, target, frame, slot in
            resources.encodeFrame(commands, target: target, frame: frame, slot: slot)
        }
        return Self.judge(report, probe: probe, resources: resources, paths: paths)
    }

    static func judge(
        _ report: MetalBreakdownSnapshot,
        probe: (luma: Float, spread: Float),
        resources: ThreeDPacingResources,
        paths: CommandPaths
    ) -> Outcome {
        let presentTimes = report.presentedTimes.filter { $0 > 0 }.sorted()
        let presentIntervals = Stats.intervalsMs(from: presentTimes)
        let presentP99 = Stats.percentile(presentIntervals, 0.99)
        let presentMax = presentIntervals.max() ?? 0
        let fps1Pct = Stats.onePercentLowFPS(intervalsMs: presentIntervals)

        var m = Metrics()
        m.set("frames", report.frames)
        m.set("nil_drawables", report.nilDrawables)
        m.set("failed", report.failed)
        m.set("ring_timeouts", report.ringTimeouts)
        m.set("triangles_per_frame", resources.trianglesPerFrame)
        m.set("probe_luma", Double(probe.luma), digits: 3)
        m.set("probe_color_spread", Double(probe.spread), digits: 3)
        MetalBreakdownRun.recordTimings(
            &m, report: report, presentCount: presentTimes.count, presentIntervals: presentIntervals,
            fps1Pct: fps1Pct, includeHitches: true
        )

        let probeOk = probe.luma > 0.08 && probe.spread > 0.05
        return .judged(
            MetalBreakdownRun.pacingChecks(
                report, presentCount: presentTimes.count, presentP99: presentP99,
                presentMax: presentMax, fps1Pct: fps1Pct,
                extra: [
                    ("zero ring timeouts (\(report.ringTimeouts))", report.ringTimeouts == 0),
                    ("probe frame non-blank (luma \(String(format: "%.2f", probe.luma)))", probeOk),
                ]
            ), m, proof: resources.gpu.proof
        ).onRawPath(paths, device: resources.gpu.device)
    }
}

final class ThreeDPacingResources {
    static let ringSlots = 3

    let gpu: GPU
    let computePipe: MTLComputePipelineState
    let shadowPipe, shadowInstPipe, litPipe, litInstPipe, skyPipe, tonemapPipe: MTLRenderPipelineState
    let dsWrite, dsSky: MTLDepthStencilState
    let linSampler, cmpSampler: MTLSamplerState
    let cube, skyCube, floorPlane, sphere: ThreeDMesh
    let albedo, normal, skybox, shadowMap: MTLTexture
    let instanceRing: [MTLBuffer]
    let indirectRing: [MTLBuffer]
    let trianglesPerFrame: Int

    private var hdrColor: MTLTexture?
    private var hdrDepth: MTLTexture?

    init(gpu: GPU) async throws {
        self.gpu = gpu
        computePipe = try gpu.compute("td_instance_compute")
        shadowPipe = try ThreeDLightingRun.makeShadowPipeline(gpu, vertex: "td_shadow_vertex")
        shadowInstPipe = try ThreeDLightingRun.makeShadowPipeline(gpu, vertex: "td_shadow_instanced_vertex")
        litPipe = try gpu.render(
            vertex: "td_lit_vertex", fragment: "td_lit_fragment", format: .rgba16Float, depth: .depth32Float
        ) { $0.vertexDescriptor = ThreeDMath.vertexDescriptor() }
        litInstPipe = try gpu.render(
            vertex: "td_lit_instanced_vertex", fragment: "td_lit_fragment", format: .rgba16Float, depth: .depth32Float
        ) { $0.vertexDescriptor = ThreeDMath.vertexDescriptor() }
        skyPipe = try gpu.render(
            vertex: "td_skybox_vertex", fragment: "td_skybox_fragment", format: .rgba16Float, depth: .depth32Float
        ) { $0.vertexDescriptor = ThreeDMath.vertexDescriptor() }
        tonemapPipe = try gpu.render(
            vertex: "td_fullscreen_vertex", fragment: "td_tonemap_fragment", format: .bgra8Unorm
        )
        dsWrite = ThreeDMath.makeDepthState(gpu.device, compare: .less, write: true)
        dsSky = ThreeDMath.makeDepthState(gpu.device, compare: .lessEqual, write: false)
        (linSampler, cmpSampler) = ThreeDLightingRun.makeSamplers(gpu.device)

        cube = try ThreeDMath.cubeMesh(gpu, half: 0.45)
        skyCube = try ThreeDMath.cubeMesh(gpu, half: 1.0)
        floorPlane = try ThreeDMath.planeMesh(gpu, half: 7.0, uvScale: 8.0)
        sphere = try ThreeDMath.sphereMesh(gpu, radius: 0.75, stacks: 14, slices: 20)
        albedo = try await ThreeDMath.makeMipCheckerTexture(gpu)
        normal = try await ThreeDMath.makeNormalTexture(gpu)
        skybox = try await ThreeDMath.makeSkyboxCube(gpu)
        shadowMap = try gpu.texture(.depth32Float, 512, 512, usage: [.renderTarget, .shaderRead])

        let totalInst = ThreeDPacingTest.gridSide * ThreeDPacingTest.gridSide
        let instBytes = totalInst * MemoryLayout<ThreeDInstanceData>.stride
        let indBytes = MemoryLayout<MTLDrawIndexedPrimitivesIndirectArguments>.stride
        instanceRing = try (0 ..< Self.ringSlots).map { _ in try gpu.buffer(instBytes) }
        indirectRing = try (0 ..< Self.ringSlots).map { _ in try gpu.buffer(indBytes) }

        let shadowTris = (totalInst * cube.indexCount + sphere.indexCount) / 3
        let mainTris = (floorPlane.indexCount + totalInst * cube.indexCount + sphere.indexCount + skyCube.indexCount) /
            3
        trianglesPerFrame = shadowTris + mainTris + 1
    }

    func targets(width: Int, height: Int) -> (MTLTexture, MTLTexture)? {
        if let c = hdrColor, let d = hdrDepth, c.width == width, c.height == height { return (c, d) }
        hdrColor = try? gpu.texture(.rgba16Float, width, height, usage: [.renderTarget, .shaderRead], storage: .private)
        hdrDepth = try? gpu.texture(.depth32Float, width, height, usage: [.renderTarget], storage: .private)
        guard let c = hdrColor, let d = hdrDepth else { return nil }
        return (c, d)
    }

    func verifyProbeFrame() async throws -> (luma: Float, spread: Float) {
        let s = 256
        let probeColor = try gpu.texture(.bgra8Unorm, s, s)
        guard targets(width: s, height: s) != nil else { throw TestFailure("probe targets nil") }
        try await gpu.run { cb in
            _ = self.encodeFrame(cb, target: probeColor, frame: 15, slot: 0)
        }
        let bytes = try await gpu.read(probeColor, bytesPerPixel: 4)
        var sumLuma: Float = 0
        var minLuma: Float = 1, maxLuma: Float = 0
        for y in stride(from: 0, to: s, by: 4) {
            for x in stride(from: 0, to: s, by: 4) {
                let c = ThreeDMath.sampleRGB(bytes, width: s, x: x, y: y, bgra: true)
                let l = c.x * 0.2126 + c.y * 0.7152 + c.z * 0.0722
                sumLuma += l
                minLuma = min(minLuma, l)
                maxLuma = max(maxLuma, l)
            }
        }
        let samples = Float((s / 4) * (s / 4))
        return (sumLuma / samples, maxLuma - minLuma)
    }

    struct FrameState {
        var scene: ThreeDSceneUniforms
        let skyVP: simd_float4x4
        let sphereModel: simd_float4x4
        let slot: Int
    }

    func encodeFrame(_ cb: MTLCommandBuffer, target: MTLTexture, frame: Int, slot: Int) -> Bool {
        guard let (hdr, depth) = targets(width: target.width, height: target.height) else { return false }
        let phase = Float(frame) * 0.05
        let aspect = Float(target.width) / Float(max(1, target.height))
        let eye = SIMD3<Float>(sin(phase * 0.45) * 8.5, 4.6, cos(phase * 0.45) * 8.5)
        let view = ThreeDMath.lookAt(eye: eye, target: SIMD3(0, 0.4, 0), up: SIMD3(0, 1, 0))
        let proj = ThreeDMath.perspective(fovy: .pi / 3.4, aspect: aspect, near: 0.1, far: 80)
        let vp = proj * view
        var skyView = view * ThreeDMath.rotationY(phase * 0.15)
        skyView.columns.3 = SIMD4(0, 0, 0, 1)
        let lightPos = SIMD3<Float>(5.0, 8.5, 5.0)
        let lightVP = ThreeDMath.orthographic(halfExtent: 7.5, near: 0.5, far: 24)
            * ThreeDMath.lookAt(eye: lightPos, target: .zero, up: SIMD3(0, 1, 0))

        var scene = ThreeDSceneUniforms(
            viewProj: vp, lightViewProj: lightVP, cameraPos: eye, lightDir: lightPos, lightColor: SIMD3(2.2, 2.1, 1.9)
        )
        scene.pointPos.0 = SIMD4(cos(phase) * 3.2, 2.0, sin(phase) * 3.2, 1)
        scene.pointColor.0 = SIMD4(1.4, 0.45, 0.2, 1)
        scene.pointPos.1 = SIMD4(-cos(phase) * 3.2, 2.0, -sin(phase) * 3.2, 1)
        scene.pointColor.1 = SIMD4(0.25, 0.65, 1.6, 1)
        let sphereModel = ThreeDMath.translation(0, 1.45 + 0.25 * sin(phase * 1.5), 0) * ThreeDMath.rotationY(phase)
        var state = FrameState(scene: scene, skyVP: proj * skyView, sphereModel: sphereModel, slot: slot)

        encodeCompute(cb, phase: phase, slot: slot)
        encodeShadow(cb, state: &state)
        encodeMain(cb, hdr: hdr, depth: depth, state: &state)
        encodeTonemap(cb, hdr: hdr, target: target)
        return true
    }

    private func encodeCompute(_ cb: MTLCommandBuffer, phase: Float, slot: Int) {
        let total = ThreeDPacingTest.gridSide * ThreeDPacingTest.gridSide
        var params = ThreeDComputeParams(
            gridSide: UInt32(ThreeDPacingTest.gridSide), indexCount: UInt32(cube.indexCount),
            phase: phase, spacing: 1.25
        )
        guard let comp = cb.makeComputeCommandEncoder() else { return }
        comp.setComputePipelineState(computePipe)
        comp.setBuffer(instanceRing[slot], offset: 0, index: 0)
        comp.setBuffer(indirectRing[slot], offset: 0, index: 1)
        comp.setBytes(&params, length: MemoryLayout<ThreeDComputeParams>.stride, index: 2)
        let tg = MTLSize(width: min(64, computePipe.maxTotalThreadsPerThreadgroup), height: 1, depth: 1)
        let groups = MTLSize(width: (total + tg.width - 1) / tg.width, height: 1, depth: 1)
        comp.dispatchThreadgroups(groups, threadsPerThreadgroup: tg)
        comp.endEncoding()
    }

    private func encodeShadow(_ cb: MTLCommandBuffer, state: inout FrameState) {
        let p = GPU.pass(depth: shadowMap, clearDepth: 1.0)
        guard let enc = cb.makeRenderCommandEncoder(descriptor: p) else { return }
        enc.setDepthStencilState(dsWrite)
        enc.setFrontFacing(.counterClockwise)
        enc.setCullMode(.front)
        enc.setDepthBias(2.0, slopeScale: 2.0, clamp: 0.02)

        enc.setRenderPipelineState(shadowInstPipe)
        enc.setVertexBuffer(cube.vertexBuffer, offset: 0, index: 0)
        enc.setVertexBytes(&state.scene, length: MemoryLayout<ThreeDSceneUniforms>.stride, index: 1)
        enc.setVertexBuffer(instanceRing[state.slot], offset: 0, index: 2)
        enc.drawIndexedPrimitives(
            type: .triangle, indexType: .uint16, indexBuffer: cube.indexBuffer16, indexBufferOffset: 0,
            indirectBuffer: indirectRing[state.slot], indirectBufferOffset: 0
        )

        enc.setRenderPipelineState(shadowPipe)
        var su = ThreeDModelUniforms(
            model: state.sphereModel, viewProj: state.scene.lightViewProj, lightViewProj: state.scene.lightViewProj
        )
        enc.setVertexBytes(&su, length: MemoryLayout<ThreeDModelUniforms>.stride, index: 1)
        ThreeDMath.drawIndexed(enc, mesh: sphere)
        enc.endEncoding()
    }

    private func encodeMain(_ cb: MTLCommandBuffer, hdr: MTLTexture, depth: MTLTexture, state: inout FrameState) {
        let p = GPU.pass(hdr, clear: GPU.black, depth: depth, depthStore: .dontCare, clearDepth: 1.0)
        guard let enc = cb.makeRenderCommandEncoder(descriptor: p) else { return }
        enc.setFrontFacing(.counterClockwise)
        enc.setCullMode(.back)
        enc.setDepthStencilState(dsWrite)
        enc.setFragmentBytes(&state.scene, length: MemoryLayout<ThreeDSceneUniforms>.stride, index: 0)
        enc.setFragmentTexture(albedo, index: 0)
        enc.setFragmentTexture(normal, index: 1)
        enc.setFragmentTexture(shadowMap, index: 2)
        enc.setFragmentTexture(skybox, index: 3)
        enc.setFragmentSamplerState(linSampler, index: 0)
        enc.setFragmentSamplerState(cmpSampler, index: 1)

        enc.setRenderPipelineState(litPipe)
        var floorU = ThreeDModelUniforms(
            model: ThreeDMath.translation(0, -0.45, 0), viewProj: state.scene.viewProj,
            lightViewProj: state.scene.lightViewProj, roughness: 0.7, metallic: 0.08
        )
        enc.setVertexBytes(&floorU, length: MemoryLayout<ThreeDModelUniforms>.stride, index: 1)
        enc.setFragmentBytes(&floorU, length: MemoryLayout<ThreeDModelUniforms>.stride, index: 1)
        ThreeDMath.drawIndexed(enc, mesh: floorPlane)

        var sphereU = ThreeDModelUniforms(
            model: state.sphereModel, viewProj: state.scene.viewProj, lightViewProj: state.scene.lightViewProj,
            roughness: 0.12, metallic: 0.65
        )
        enc.setVertexBytes(&sphereU, length: MemoryLayout<ThreeDModelUniforms>.stride, index: 1)
        enc.setFragmentBytes(&sphereU, length: MemoryLayout<ThreeDModelUniforms>.stride, index: 1)
        ThreeDMath.drawIndexed(enc, mesh: sphere)

        enc.setRenderPipelineState(litInstPipe)
        var instMat = ThreeDModelUniforms(roughness: 0.3, metallic: 0.25)
        enc.setVertexBuffer(cube.vertexBuffer, offset: 0, index: 0)
        enc.setVertexBytes(&state.scene, length: MemoryLayout<ThreeDSceneUniforms>.stride, index: 1)
        enc.setVertexBuffer(instanceRing[state.slot], offset: 0, index: 2)
        enc.setFragmentBytes(&instMat, length: MemoryLayout<ThreeDModelUniforms>.stride, index: 1)
        enc.drawIndexedPrimitives(
            type: .triangle, indexType: .uint16, indexBuffer: cube.indexBuffer16, indexBufferOffset: 0,
            indirectBuffer: indirectRing[state.slot], indirectBufferOffset: 0
        )

        enc.setRenderPipelineState(skyPipe)
        enc.setDepthStencilState(dsSky)
        enc.setCullMode(.front)
        var skyU = ThreeDModelUniforms(model: matrix_identity_float4x4, viewProj: state.skyVP)
        enc.setVertexBytes(&skyU, length: MemoryLayout<ThreeDModelUniforms>.stride, index: 1)
        enc.setFragmentTexture(skybox, index: 0)
        enc.setFragmentSamplerState(linSampler, index: 0)
        ThreeDMath.drawIndexed(enc, mesh: skyCube)
        enc.endEncoding()
    }

    private func encodeTonemap(_ cb: MTLCommandBuffer, hdr: MTLTexture, target: MTLTexture) {
        let p = GPU.pass(target, load: .dontCare)
        guard let enc = cb.makeRenderCommandEncoder(descriptor: p) else { return }
        enc.setRenderPipelineState(tonemapPipe)
        enc.setFragmentTexture(hdr, index: 0)
        enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 3)
        enc.endEncoding()
    }
}
