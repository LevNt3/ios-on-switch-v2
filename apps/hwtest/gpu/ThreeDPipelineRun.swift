import Foundation
import HWTestCore
import HWTestGPU
import Metal
import simd

public struct ThreeDPipelineReading: Sendable {
    public let centerRGB: SIMD3<Float>
    public let cornerRGB: SIMD3<Float>
    public let offsetCubeRGB: SIMD3<Float>
    public let revZCenterRGB: SIMD3<Float>
    public let revZSideRGB: SIMD3<Float>
    public let revZCenterDepth: Float
    public let revZSideDepth: Float
    public let revZBgDepth: Float
    public let perspNearPeriod: Int
    public let perspFarPeriod: Int
    public let blendCenterRGB: SIMD3<Float>
    public let blendDepthDelta: Float
    public let clampedVisible: Bool
    public let scissorLeak: Int
    public let gpuMs: Double

    public func checks() -> [(String, Bool)] {
        let revCenterRed = revZCenterRGB.x > 0.75 && revZCenterRGB.z < 0.20
        let revSideBlue = revZSideRGB.z > 0.75 && revZSideRGB.x < 0.30
        let revDepthOrder = revZCenterDepth > revZSideDepth + 0.01
            && revZSideDepth > revZBgDepth + 0.01 && revZBgDepth < 0.01
        let blendOk = blendCenterRGB.x > 0.35 && blendCenterRGB.x < 0.72
            && blendCenterRGB.z > 0.40 && blendCenterRGB.y < 0.45
        let offsetCyan = offsetCubeRGB.x < 0.30 && offsetCubeRGB.y > 0.75 && offsetCubeRGB.z > 0.75
        return [
            ("front face red + backface culled", centerRGB.x > 0.80 && centerRGB.y < 0.35 && centerRGB.z < 0.35),
            ("background clear untouched", cornerRGB.x < 0.15 && cornerRGB.y < 0.15 && cornerRGB.z < 0.25),
            ("32-bit indexOffset + baseVertex cyan", offsetCyan),
            ("reverse-Z nearest wins", revCenterRed && revSideBlue),
            ("reverse-Z depth ordering", revDepthOrder),
            ("perspective-correct UV foreshortening", perspNearPeriod >= 2 && perspFarPeriod > perspNearPeriod + 2),
            ("translucent alpha blend + depth test", blendOk),
            ("translucent depth write disabled", blendDepthDelta < 1e-4),
            ("depth clamp keeps near-clipped quad", clampedVisible),
            ("scissor rect stops leak (\(scissorLeak))", scissorLeak == 0),
        ]
    }
}

public struct ThreeDInstancedMsaaReading: Sendable {
    public let indirectInstances: UInt32
    public let quad0RGB: SIMD3<Float>
    public let quad1RGB: SIMD3<Float>
    public let quad2RGB: SIMD3<Float>
    public let quad3RGB: SIMD3<Float>
    public let nonBgFraction: Float
    public let msaaEdgePixels: Int
    public let msaaInteriorClean: Bool
    public let gpuMs: Double

    public func checks() -> [(String, Bool)] {
        let d01 = simd_length(quad0RGB - quad1RGB)
        let d02 = simd_length(quad0RGB - quad2RGB)
        let d13 = simd_length(quad1RGB - quad3RGB)
        return [
            ("compute wrote 256 indirect instances (\(indirectInstances))", indirectInstances == 256),
            ("instanced grid visible (\(String(format: "%.2f", nonBgFraction)))", nonBgFraction > 0.20),
            ("per-instance colors vary across grid", d01 > 0.08 && d02 > 0.08 && d13 > 0.08),
            ("4x MSAA resolve smooths silhouette (\(msaaEdgePixels) px)", msaaEdgePixels >= 20),
            ("4x MSAA interior uncorrupted", msaaInteriorClean),
        ]
    }
}

private struct PipelineContext {
    let opaquePipe, blendPipe: MTLRenderPipelineState
    let depthLess, depthLessRO, depthGreater: MTLDepthStencilState
    let cube, culledQuad, farQuad, furthestQuad, floorPlane: ThreeDMesh
    let frontGlass, backGlass, nearClipQuad: ThreeDMesh
    let offVBuf, offIBuf: MTLBuffer
    let offICount: Int
    let colorA, depthA, colorB, depthB, colorC, depthC, colorD, depthD: MTLTexture
    let vp, revVP, floorVP, offModel: simd_float4x4
}

public enum ThreeDPipelineRun {
    private static let size = 256

    private static func makePipeline(_ gpu: GPU, blend: Bool) throws -> MTLRenderPipelineState {
        try gpu.render(
            vertex: "td_mesh_vertex", fragment: "td_pipeline_fragment", format: .rgba8Unorm, depth: .depth32Float
        ) { desc in
            desc.vertexDescriptor = ThreeDMath.vertexDescriptor()
            if blend { GPU.enableAlphaBlend(desc) }
        }
    }

    private static func quadMesh(
        _ gpu: GPU, half: Float, z: Float, color: (UInt8, UInt8, UInt8, UInt8), clockwise: Bool = false
    ) throws -> ThreeDMesh {
        let n = SIMD3<Float>(0, 0, 1), t = SIMD3<Float>(1, 0, 0), h = half
        let verts = [
            ThreeDVertex(p: SIMD3(-h, -h, z), n: n, t: t, uv: SIMD2(0, 1), c: color),
            ThreeDVertex(p: SIMD3(h, -h, z), n: n, t: t, uv: SIMD2(1, 1), c: color),
            ThreeDVertex(p: SIMD3(h, h, z), n: n, t: t, uv: SIMD2(1, 0), c: color),
            ThreeDVertex(p: SIMD3(-h, h, z), n: n, t: t, uv: SIMD2(0, 0), c: color),
        ]
        let idx: [UInt16] = clockwise ? [0, 2, 1, 0, 3, 2] : [0, 1, 2, 0, 2, 3]
        return try ThreeDMath.makeMesh(gpu, vertices: verts, indices: idx)
    }

    private static func offsetCubeBuffers(_ gpu: GPU) throws -> (MTLBuffer, MTLBuffer, Int) {
        let h: Float = 0.45, n = SIMD3<Float>(0, 0, 1), t = SIMD3<Float>(1, 0, 0)
        let pad = [ThreeDVertex](repeating: ThreeDVertex(p: .zero, n: n, t: t, uv: .zero), count: 4)
        let quad = [
            ThreeDVertex(p: SIMD3(-h, -h, h), n: n, t: t, uv: SIMD2(0, 1), c: (40, 220, 230, 255)),
            ThreeDVertex(p: SIMD3(h, -h, h), n: n, t: t, uv: SIMD2(1, 1), c: (40, 220, 230, 255)),
            ThreeDVertex(p: SIMD3(h, h, h), n: n, t: t, uv: SIMD2(1, 0), c: (40, 220, 230, 255)),
            ThreeDVertex(p: SIMD3(-h, h, h), n: n, t: t, uv: SIMD2(0, 0), c: (40, 220, 230, 255)),
        ]
        let idx32: [UInt32] = [999, 999, 999, 0, 1, 2, 0, 2, 3]
        return (try gpu.buffer(pad + quad), try gpu.buffer(idx32), 6)
    }

    private static func checkerboardTransitions(_ pixels: [UInt8], row: Int, x0: Int, x1: Int) -> Int {
        var transitions = 0
        var prev = ThreeDMath.sampleRGB(pixels, width: size, x: x0, y: row).x > 0.5
        for x in (x0 + 1) ..< x1 {
            let cur = ThreeDMath.sampleRGB(pixels, width: size, x: x, y: row).x > 0.5
            if cur != prev {
                transitions += 1
                prev = cur
            }
        }
        return transitions
    }

    private static func makePipelineContext(_ gpu: GPU) throws -> PipelineContext {
        let s = size
        let (offVBuf, offIBuf, offICount) = try offsetCubeBuffers(gpu)
        let view = ThreeDMath.lookAt(eye: SIMD3(0, 0, 3.2), target: .zero, up: SIMD3(0, 1, 0))
        let proj = ThreeDMath.perspective(fovy: .pi / 3, aspect: 1, near: 0.1, far: 50)
        return PipelineContext(
            opaquePipe: try makePipeline(gpu, blend: false),
            blendPipe: try makePipeline(gpu, blend: true),
            depthLess: ThreeDMath.makeDepthState(gpu.device, compare: .less, write: true),
            depthLessRO: ThreeDMath.makeDepthState(gpu.device, compare: .less, write: false),
            depthGreater: ThreeDMath.makeDepthState(gpu.device, compare: .greater, write: true),
            cube: try ThreeDMath.cubeMesh(gpu, half: 0.7),
            culledQuad: try quadMesh(gpu, half: 2.0, z: 1.2, color: (30, 240, 40, 255), clockwise: true),
            farQuad: try quadMesh(gpu, half: 2.2, z: -1.0, color: (40, 90, 240, 255)),
            furthestQuad: try quadMesh(gpu, half: 2.5, z: -2.0, color: (230, 40, 220, 255)),
            floorPlane: try ThreeDMath.planeMesh(gpu, half: 4.5, uvScale: 3.0),
            frontGlass: try quadMesh(gpu, half: 0.65, z: 0.95, color: (40, 80, 250, 128)),
            backGlass: try quadMesh(gpu, half: 1.5, z: -1.5, color: (40, 250, 40, 180)),
            nearClipQuad: try quadMesh(gpu, half: 2.0, z: 3.16, color: (245, 220, 40, 255)),
            offVBuf: offVBuf,
            offIBuf: offIBuf,
            offICount: offICount,
            colorA: try gpu.texture(.rgba8Unorm, s, s),
            depthA: try gpu.texture(.depth32Float, s, s, usage: [.renderTarget]),
            colorB: try gpu.texture(.rgba8Unorm, s, s),
            depthB: try gpu.texture(.depth32Float, s, s, usage: [.renderTarget]),
            colorC: try gpu.texture(.rgba8Unorm, s, s),
            depthC: try gpu.texture(.depth32Float, s, s, usage: [.renderTarget]),
            colorD: try gpu.texture(.rgba8Unorm, s, s),
            depthD: try gpu.texture(.depth32Float, s, s, usage: [.renderTarget]),
            vp: proj * view,
            revVP: ThreeDMath.perspectiveReverseZ(fovy: .pi / 3, aspect: 1, near: 0.1, far: 100) * view,
            floorVP: proj * ThreeDMath.lookAt(eye: SIMD3(0, 1.3, 2.6), target: SIMD3(0, 0, -2.0), up: SIMD3(0, 1, 0)),
            offModel: ThreeDMath.translation(-1.25, 0, -0.3)
        )
    }

    public static func pipeline(_ gpu: GPU) async throws -> ThreeDPipelineReading {
        let s = size
        let ctx = try makePipelineContext(gpu)
        let timing = try await gpu.run { cb in
            Self.encodePassA(cb, ctx: ctx)
            Self.encodePassB(cb, ctx: ctx)
            Self.encodePassC(cb, ctx: ctx)
            Self.encodePassD(cb, ctx: ctx)
        }
        let pixA = try await gpu.read(ctx.colorA, bytesPerPixel: 4)
        let pixB = try await gpu.read(ctx.colorB, bytesPerPixel: 4)
        let depB = try await gpu.read(ctx.depthB, bytesPerPixel: 4)
        let pixC = try await gpu.read(ctx.colorC, bytesPerPixel: 4)
        let pixD = try await gpu.read(ctx.colorD, bytesPerPixel: 4)
        let depA = try await gpu.read(ctx.depthA, bytesPerPixel: 4)
        let depD = try await gpu.read(ctx.depthD, bytesPerPixel: 4)

        let offPt = ThreeDMath.projectPixel(world: SIMD3(-1.25, 0, 0.15), viewProj: ctx.vp, width: s, height: s)
        let clampRect = ThreeDRect(x0: 204, y0: 12, x1: 244, y1: 52)
        let clampMean = ThreeDMath.meanRGB(pixD, width: s, rect: clampRect)
        var leak = 0
        for x in 170 ..< 190 {
            let p = ThreeDMath.sampleRGB(pixD, width: s, x: x, y: 24)
            if p.x > 0.5 && p.y > 0.5 && p.z < 0.3 { leak += 1 }
        }
        let centerIdx = (s / 2) * s + (s / 2)
        return ThreeDPipelineReading(
            centerRGB: ThreeDMath.sampleRGB(pixA, width: s, x: s / 2, y: s / 2),
            cornerRGB: ThreeDMath.sampleRGB(pixA, width: s, x: 8, y: 8),
            offsetCubeRGB: ThreeDMath.sampleRGB(pixA, width: s, x: offPt.x, y: offPt.y),
            revZCenterRGB: ThreeDMath.sampleRGB(pixB, width: s, x: s / 2, y: s / 2),
            revZSideRGB: ThreeDMath.sampleRGB(pixB, width: s, x: 48, y: s / 2),
            revZCenterDepth: depB.loaded(as: Float.self, at: centerIdx),
            revZSideDepth: depB.loaded(as: Float.self, at: (s / 2) * s + 48),
            revZBgDepth: depB.loaded(as: Float.self, at: 8 * s + 8),
            perspNearPeriod: checkerboardTransitions(pixC, row: 224, x0: 32, x1: 224),
            perspFarPeriod: checkerboardTransitions(pixC, row: 140, x0: 32, x1: 224),
            blendCenterRGB: ThreeDMath.sampleRGB(pixD, width: s, x: s / 2, y: s / 2),
            blendDepthDelta: abs(depD.loaded(as: Float.self, at: centerIdx) - depA.loaded(
                as: Float.self,
                at: centerIdx
            )),
            clampedVisible: clampMean.x > 0.85 && clampMean.y > 0.75 && clampMean.z < 0.30,
            scissorLeak: leak,
            gpuMs: timing.gpuMilliseconds
        )
    }

    private static func encodePassA(_ cb: MTLCommandBuffer, ctx: PipelineContext) {
        let bg = MTLClearColor(red: 0.05, green: 0.08, blue: 0.14, alpha: 1)
        let enc = cb.makeRenderCommandEncoder(descriptor: GPU.pass(
            ctx.colorA,
            clear: bg,
            depth: ctx.depthA,
            clearDepth: 1.0
        ))!
        enc.setRenderPipelineState(ctx.opaquePipe)
        enc.setDepthStencilState(ctx.depthLess)
        enc.setFrontFacing(.counterClockwise)
        enc.setCullMode(.back)
        var u = ThreeDModelUniforms(model: matrix_identity_float4x4, viewProj: ctx.vp)
        enc.setVertexBytes(&u, length: MemoryLayout<ThreeDModelUniforms>.stride, index: 1)
        enc.setFragmentBytes(&u, length: MemoryLayout<ThreeDModelUniforms>.stride, index: 1)
        ThreeDMath.drawIndexed(enc, mesh: ctx.cube)
        ThreeDMath.drawIndexed(enc, mesh: ctx.culledQuad)
        u.model = ctx.offModel
        enc.setVertexBytes(&u, length: MemoryLayout<ThreeDModelUniforms>.stride, index: 1)
        enc.setVertexBuffer(ctx.offVBuf, offset: 0, index: 0)
        enc.drawIndexedPrimitives(
            type: .triangle, indexCount: ctx.offICount, indexType: .uint32,
            indexBuffer: ctx.offIBuf, indexBufferOffset: 12, instanceCount: 1, baseVertex: 4, baseInstance: 0
        )
        enc.endEncoding()
    }

    private static func encodePassB(_ cb: MTLCommandBuffer, ctx: PipelineContext) {
        let bg = MTLClearColor(red: 0.04, green: 0.04, blue: 0.06, alpha: 1)
        let enc = cb.makeRenderCommandEncoder(descriptor: GPU.pass(
            ctx.colorB,
            clear: bg,
            depth: ctx.depthB,
            clearDepth: 0.0
        ))!
        enc.setRenderPipelineState(ctx.opaquePipe)
        enc.setDepthStencilState(ctx.depthGreater)
        enc.setFrontFacing(.counterClockwise)
        enc.setCullMode(.back)
        var u = ThreeDModelUniforms(model: matrix_identity_float4x4, viewProj: ctx.revVP)
        enc.setVertexBytes(&u, length: MemoryLayout<ThreeDModelUniforms>.stride, index: 1)
        enc.setFragmentBytes(&u, length: MemoryLayout<ThreeDModelUniforms>.stride, index: 1)
        ThreeDMath.drawIndexed(enc, mesh: ctx.farQuad)
        u.tint = SIMD4(1, 0.95, 0.2, 1)
        enc.setVertexBytes(&u, length: MemoryLayout<ThreeDModelUniforms>.stride, index: 1)
        ThreeDMath.drawIndexed(enc, mesh: ctx.cube)
        u.tint = SIMD4(1, 1, 1, 1)
        enc.setVertexBytes(&u, length: MemoryLayout<ThreeDModelUniforms>.stride, index: 1)
        ThreeDMath.drawIndexed(enc, mesh: ctx.furthestQuad)
        enc.endEncoding()
    }

    private static func encodePassC(_ cb: MTLCommandBuffer, ctx: PipelineContext) {
        let bg = MTLClearColor(red: 0.05, green: 0.08, blue: 0.14, alpha: 1)
        let enc = cb.makeRenderCommandEncoder(descriptor: GPU.pass(
            ctx.colorC,
            clear: bg,
            depth: ctx.depthC,
            clearDepth: 1.0
        ))!
        enc.setRenderPipelineState(ctx.opaquePipe)
        enc.setDepthStencilState(ctx.depthLess)
        enc.setFrontFacing(.counterClockwise)
        enc.setCullMode(.back)
        var u = ThreeDModelUniforms(model: matrix_identity_float4x4, viewProj: ctx.floorVP, mode: 1)
        enc.setVertexBytes(&u, length: MemoryLayout<ThreeDModelUniforms>.stride, index: 1)
        enc.setFragmentBytes(&u, length: MemoryLayout<ThreeDModelUniforms>.stride, index: 1)
        ThreeDMath.drawIndexed(enc, mesh: ctx.floorPlane)
        enc.endEncoding()
    }

    private static func encodePassD(_ cb: MTLCommandBuffer, ctx: PipelineContext) {
        let bg = MTLClearColor(red: 0.05, green: 0.08, blue: 0.14, alpha: 1)
        let enc = cb.makeRenderCommandEncoder(descriptor: GPU.pass(
            ctx.colorD,
            clear: bg,
            depth: ctx.depthD,
            clearDepth: 1.0
        ))!
        enc.setFrontFacing(.counterClockwise)
        enc.setCullMode(.back)
        enc.setRenderPipelineState(ctx.opaquePipe)
        enc.setDepthStencilState(ctx.depthLess)
        var u = ThreeDModelUniforms(model: matrix_identity_float4x4, viewProj: ctx.vp)
        enc.setVertexBytes(&u, length: MemoryLayout<ThreeDModelUniforms>.stride, index: 1)
        enc.setFragmentBytes(&u, length: MemoryLayout<ThreeDModelUniforms>.stride, index: 1)
        ThreeDMath.drawIndexed(enc, mesh: ctx.cube)
        enc.setRenderPipelineState(ctx.blendPipe)
        enc.setDepthStencilState(ctx.depthLessRO)
        ThreeDMath.drawIndexed(enc, mesh: ctx.backGlass)
        ThreeDMath.drawIndexed(enc, mesh: ctx.frontGlass)
        enc.setRenderPipelineState(ctx.opaquePipe)
        enc.setDepthStencilState(ctx.depthLess)
        enc.setDepthClipMode(.clamp)
        enc.setViewport(MTLViewport(originX: 192, originY: 0, width: 64, height: 64, znear: 0, zfar: 1))
        enc.setScissorRect(MTLScissorRect(x: 192, y: 0, width: 64, height: 64))
        ThreeDMath.drawIndexed(enc, mesh: ctx.nearClipQuad)
        enc.endEncoding()
    }

    private static func msaaPassDesc(
        msaa: MTLTexture, resolve: MTLTexture, depth: MTLTexture, clear: MTLClearColor
    ) -> MTLRenderPassDescriptor {
        let p = GPU.pass(
            msaa,
            store: .multisampleResolve,
            clear: clear,
            resolve: resolve,
            depth: depth,
            depthStore: .dontCare,
            clearDepth: 1.0
        )
        return p
    }

    private static func encodeMsaaCompute(
        _ cb: MTLCommandBuffer, pipe: MTLComputePipelineState,
        instances: MTLBuffer, indirect: MTLBuffer, params: ThreeDComputeParams
    ) {
        var copy = params
        let total = Int(params.gridSide * params.gridSide)
        let comp = cb.makeComputeCommandEncoder()!
        comp.setComputePipelineState(pipe)
        comp.setBuffer(instances, offset: 0, index: 0)
        comp.setBuffer(indirect, offset: 0, index: 1)
        comp.setBytes(&copy, length: MemoryLayout<ThreeDComputeParams>.stride, index: 2)
        let tg = MTLSize(width: min(64, pipe.maxTotalThreadsPerThreadgroup), height: 1, depth: 1)
        let groups = MTLSize(width: (total + tg.width - 1) / tg.width, height: 1, depth: 1)
        comp.dispatchThreadgroups(groups, threadsPerThreadgroup: tg)
        comp.endEncoding()
    }

    public static func instancedMsaa(_ gpu: GPU) async throws -> ThreeDInstancedMsaaReading {
        let s = size, gridSide = 16, total = gridSide * gridSide
        let gridCube = try ThreeDMath.cubeMesh(gpu, half: 0.9)
        let edgeCube = try ThreeDMath.cubeMesh(gpu, half: 0.5)
        let computePipe = try gpu.compute("td_instance_compute")
        let msaaPipe = try gpu.render(
            vertex: "td_msaa_vertex", fragment: "td_msaa_fragment", format: .rgba8Unorm,
            samples: 4, depth: .depth32Float
        ) { $0.vertexDescriptor = ThreeDMath.vertexDescriptor() }
        let singlePipe = try gpu.render(
            vertex: "td_mesh_vertex", fragment: "td_pipeline_fragment", format: .rgba8Unorm,
            samples: 4, depth: .depth32Float
        ) { $0.vertexDescriptor = ThreeDMath.vertexDescriptor() }
        let ds = ThreeDMath.makeDepthState(gpu.device, compare: .less, write: true)

        let instances = try gpu.buffer(total * MemoryLayout<ThreeDInstanceData>.stride)
        let indirect = try gpu.buffer(MemoryLayout<MTLDrawIndexedPrimitivesIndirectArguments>.stride)
        let msaaColor = try gpu.texture(.rgba8Unorm, s, s, usage: [.renderTarget], samples: 4, storage: .memoryless)
        let msaaDepth = try gpu.texture(.depth32Float, s, s, usage: [.renderTarget], samples: 4, storage: .memoryless)
        let resolvedGrid = try gpu.texture(.rgba8Unorm, s, s)
        let resolvedEdge = try gpu.texture(.rgba8Unorm, s, s)

        let eye = SIMD3<Float>(0, 6.4, 8.6)
        let vp = ThreeDMath.perspective(fovy: .pi / 3.4, aspect: 1, near: 0.1, far: 80)
            * ThreeDMath.lookAt(eye: eye, target: .zero, up: SIMD3(0, 1, 0))
        var scene = ThreeDSceneUniforms(
            viewProj: vp, lightViewProj: matrix_identity_float4x4,
            cameraPos: eye, lightDir: SIMD3(0.4, 0.9, 0.5), lightColor: SIMD3(1, 1, 1)
        )
        let cParams = ThreeDComputeParams(
            gridSide: UInt32(gridSide), indexCount: UInt32(gridCube.indexCount), phase: 0.4, spacing: 0.80
        )
        let edgeVP = ThreeDMath.perspective(fovy: .pi / 3, aspect: 1, near: 0.1, far: 50)
            * ThreeDMath.lookAt(eye: SIMD3(0, 0, 2.8), target: .zero, up: SIMD3(0, 1, 0))
        var edgeModel = ThreeDModelUniforms(
            model: ThreeDMath.rotationY(0.55) * ThreeDMath.rotationX(0.35), viewProj: edgeVP
        )

        let timing = try await gpu.run { cb in
            encodeMsaaCompute(cb, pipe: computePipe, instances: instances, indirect: indirect, params: cParams)
            let bg1 = MTLClearColor(red: 0.04, green: 0.05, blue: 0.08, alpha: 1)
            let e1 = cb.makeRenderCommandEncoder(
                descriptor: msaaPassDesc(msaa: msaaColor, resolve: resolvedGrid, depth: msaaDepth, clear: bg1)
            )!
            e1.setRenderPipelineState(msaaPipe)
            e1.setDepthStencilState(ds)
            e1.setFrontFacing(.counterClockwise)
            e1.setCullMode(.back)
            e1.setVertexBuffer(gridCube.vertexBuffer, offset: 0, index: 0)
            e1.setVertexBytes(&scene, length: MemoryLayout<ThreeDSceneUniforms>.stride, index: 1)
            e1.setVertexBuffer(instances, offset: 0, index: 2)
            e1.setFragmentBytes(&scene, length: MemoryLayout<ThreeDSceneUniforms>.stride, index: 0)
            e1.drawIndexedPrimitives(
                type: .triangle, indexType: .uint16, indexBuffer: gridCube.indexBuffer16, indexBufferOffset: 0,
                indirectBuffer: indirect, indirectBufferOffset: 0
            )
            e1.endEncoding()

            let bg2 = MTLClearColor(red: 0, green: 0, blue: 0, alpha: 1)
            let e2 = cb.makeRenderCommandEncoder(
                descriptor: msaaPassDesc(msaa: msaaColor, resolve: resolvedEdge, depth: msaaDepth, clear: bg2)
            )!
            e2.setRenderPipelineState(singlePipe)
            e2.setDepthStencilState(ds)
            e2.setFrontFacing(.counterClockwise)
            e2.setCullMode(.back)
            e2.setVertexBytes(&edgeModel, length: MemoryLayout<ThreeDModelUniforms>.stride, index: 1)
            e2.setFragmentBytes(&edgeModel, length: MemoryLayout<ThreeDModelUniforms>.stride, index: 1)
            ThreeDMath.drawIndexed(e2, mesh: edgeCube)
            e2.endEncoding()
        }

        let indArgs = indirect.contents().load(as: MTLDrawIndexedPrimitivesIndirectArguments.self)
        let gridPix = try await gpu.read(resolvedGrid, bytesPerPixel: 4)
        let edgePix = try await gpu.read(resolvedEdge, bytesPerPixel: 4)
        return analyzeMsaa(
            indArgs.instanceCount, gridPix: gridPix, edgePix: edgePix, gpuMs: timing.gpuMilliseconds
        )
    }

    private static func analyzeMsaa(
        _ instanceCount: UInt32, gridPix: [UInt8], edgePix: [UInt8], gpuMs: Double
    ) -> ThreeDInstancedMsaaReading {
        let s = size
        var nonBg = 0, edgeIntermediate = 0
        for y in 0 ..< s {
            for x in 0 ..< s {
                let c = ThreeDMath.sampleRGB(gridPix, width: s, x: x, y: y)
                if abs(c.x - 0.04) > 0.06 || abs(c.y - 0.05) > 0.06 || abs(c.z - 0.08) > 0.06 { nonBg += 1 }
                let e = ThreeDMath.sampleRGB(edgePix, width: s, x: x, y: y)
                let lum = e.x * 0.3 + e.y * 0.6 + e.z * 0.1
                if lum > 0.06 && lum < 0.32 { edgeIntermediate += 1 }
            }
        }
        let centerEdge = ThreeDMath.sampleRGB(edgePix, width: s, x: s / 2, y: s / 2)
        return ThreeDInstancedMsaaReading(
            indirectInstances: instanceCount,
            quad0RGB: ThreeDMath.meanRGB(gridPix, width: s, rect: ThreeDRect(x0: 48, y0: 96, x1: 112, y1: 148)),
            quad1RGB: ThreeDMath.meanRGB(gridPix, width: s, rect: ThreeDRect(x0: 144, y0: 96, x1: 208, y1: 148)),
            quad2RGB: ThreeDMath.meanRGB(gridPix, width: s, rect: ThreeDRect(x0: 48, y0: 164, x1: 112, y1: 216)),
            quad3RGB: ThreeDMath.meanRGB(gridPix, width: s, rect: ThreeDRect(x0: 144, y0: 164, x1: 208, y1: 216)),
            nonBgFraction: Float(nonBg) / Float(s * s),
            msaaEdgePixels: edgeIntermediate,
            msaaInteriorClean: max(centerEdge.x, max(centerEdge.y, centerEdge.z)) > 0.7,
            gpuMs: gpuMs
        )
    }
}
