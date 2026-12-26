import Foundation
import HWTestCore
import HWTestGPU
import Metal
import simd

public struct ThreeDShadowsLightingReading: Sendable {
    public let hdrNanInfCount, outlinePixels: Int
    public let hdrMaxValue, shadowFloorLuma, litFloorLuma, tonemapMaxLuma: Float
    public let skyLeftRGB, skyRightRGB: SIMD3<Float>
    public let sphereCenterIsOutline: Bool
    public let gpuMs: Double

    public func checks() -> [(String, Bool)] {
        let shadowRatio = shadowFloorLuma > 0 ? litFloorLuma / shadowFloorLuma : 0
        let skyDelta = simd_length(skyLeftRGB - skyRightRGB)
        let shadowOk = shadowRatio > 1.35 && shadowFloorLuma > 0.02
        return [
            ("HDR target zero NaN/Inf (\(hdrNanInfCount))", hdrNanInfCount == 0),
            ("HDR peak exceeds 1.0 (\(String(format: "%.2f", hdrMaxValue)))", hdrMaxValue > 1.05),
            ("PCF shadow darkens floor (\(String(format: "%.2f", shadowRatio))x)", shadowOk),
            ("cubemap skybox faces distinct (\(String(format: "%.2f", skyDelta)))", skyDelta > 0.12),
            ("stencil outline halo (\(outlinePixels) px)", outlinePixels >= 40 && !sphereCenterIsOutline),
            ("ACES tonemap compresses HDR to LDR", tonemapMaxLuma > 0.55 && tonemapMaxLuma <= 1.01),
        ]
    }
}

public struct ThreeDDeferredMrtReading: Sendable {
    public let normalNanCount: Int
    public let floorNormalLen, cubeNormalLen, floorPosY, cubePosY, skyDepth, floorDepth, cubeDepth: Float
    public let skyRGB, redQuadRGB, greenQuadRGB, blueQuadRGB, amberQuadRGB: SIMD3<Float>
    public let gpuMs: Double

    public func checks() -> [(String, Bool)] {
        let normalsUnit = abs(floorNormalLen - 1.0) < 0.08 && abs(cubeNormalLen - 1.0) < 0.08
        let posOk = abs(floorPosY) < 0.08 && cubePosY > 0.85 && cubePosY < 1.15
        let depthOk = skyDepth > 0.999 && cubeDepth < floorDepth && floorDepth < 0.999
        let skyOk = skyRGB.z > skyRGB.x && skyRGB.z > 0.15 && skyRGB.x < 0.15
        let redOk = redQuadRGB.x > redQuadRGB.y + 0.15 && redQuadRGB.x > redQuadRGB.z + 0.15
        let greenOk = greenQuadRGB.y > greenQuadRGB.x + 0.15 && greenQuadRGB.y > greenQuadRGB.z + 0.15
        let blueOk = blueQuadRGB.z > blueQuadRGB.x + 0.15 && blueQuadRGB.z > blueQuadRGB.y + 0.15
        let amberOk = amberQuadRGB.x > amberQuadRGB.z + 0.20 && amberQuadRGB.y > amberQuadRGB.z + 0.10
        return [
            ("G-buffer normal MRT zero NaN (\(normalNanCount))", normalNanCount == 0),
            ("G-buffer world normals unit length", normalsUnit),
            ("G-buffer worldPos Y accurate", posOk),
            ("stored depth32Float readable and ordered", depthOk),
            ("deferred pass detects sky via depth", skyOk),
            ("point light quadrants R/G/B/Amber distinct", redOk && greenOk && blueOk && amberOk),
        ]
    }
}

private struct ShadowLitContext {
    let shadowPipe, skyPipe, litPipe, outlinePipe, tonemapPipe: MTLRenderPipelineState
    let dsShadow, dsSky, dsLit, dsWriteStencil, dsOutline: MTLDepthStencilState
    let linSampler, cmpSampler: MTLSamplerState
    let cube, skyCube, floorPlane, sphere: ThreeDMesh
    let albedo, normal, shadowMap, skybox, hdrColor, hdrDepth, ldrColor: MTLTexture
    let scene: ThreeDSceneUniforms
    let vp, skyVP, lightVP, casterModel, sphereModel: simd_float4x4
}

private struct DeferredContext {
    let gPipe, lightPipe: MTLRenderPipelineState
    let ds: MTLDepthStencilState
    let gAlbedo, gNormal, gPos, gDepth, finalColor: MTLTexture
    let floorPlane, cube: ThreeDMesh
    let scene: ThreeDSceneUniforms
    let vp, cubeModel: simd_float4x4
}

public enum ThreeDLightingRun {
    private static let size = 256

    public static func makeSamplers(_ device: MTLDevice) -> (MTLSamplerState, MTLSamplerState) {
        let lin = MTLSamplerDescriptor()
        lin.minFilter = .linear
        lin.magFilter = .linear
        lin.mipFilter = .linear
        lin.maxAnisotropy = 8
        lin.sAddressMode = .repeat
        lin.tAddressMode = .repeat
        lin.rAddressMode = .clampToEdge

        let cmp = MTLSamplerDescriptor()
        cmp.minFilter = .linear
        cmp.magFilter = .linear
        cmp.compareFunction = .less
        cmp.sAddressMode = .clampToEdge
        cmp.tAddressMode = .clampToEdge
        return (device.makeSamplerState(descriptor: lin)!, device.makeSamplerState(descriptor: cmp)!)
    }

    public static func makeShadowPipeline(
        _ gpu: GPU, vertex: String = "td_shadow_vertex"
    ) throws -> MTLRenderPipelineState {
        let desc = MTLRenderPipelineDescriptor()
        desc.vertexFunction = gpu.library.makeFunction(name: vertex)
        desc.fragmentFunction = nil
        desc.depthAttachmentPixelFormat = .depth32Float
        desc.vertexDescriptor = ThreeDMath.vertexDescriptor()
        return try gpu.device.makeRenderPipelineState(descriptor: desc)
    }

    private static func makeShadowLitContext(_ gpu: GPU) async throws -> ShadowLitContext {
        let s = size, shadowSize = 512
        let dsFmt: MTLPixelFormat = .depth32Float_stencil8
        let skyPipe = try gpu.render(
            vertex: "td_skybox_vertex", fragment: "td_skybox_fragment",
            format: .rgba16Float, depth: dsFmt, stencil: dsFmt
        ) { $0.vertexDescriptor = ThreeDMath.vertexDescriptor() }
        let litPipe = try gpu.render(
            vertex: "td_lit_vertex", fragment: "td_lit_fragment",
            format: .rgba16Float, depth: dsFmt, stencil: dsFmt
        ) { $0.vertexDescriptor = ThreeDMath.vertexDescriptor() }
        let outlinePipe = try gpu.render(
            vertex: "td_outline_vertex", fragment: "td_outline_fragment",
            format: .rgba16Float, depth: dsFmt, stencil: dsFmt
        ) { $0.vertexDescriptor = ThreeDMath.vertexDescriptor() }
        let tonemapPipe = try gpu.render(
            vertex: "td_fullscreen_vertex", fragment: "td_tonemap_fragment", format: .bgra8Unorm
        )
        let (linSampler, cmpSampler) = makeSamplers(gpu.device)
        let eye = SIMD3<Float>(0, 3.2, 5.4)
        let view = ThreeDMath.lookAt(eye: eye, target: SIMD3(0.3, 0.5, 0), up: SIMD3(0, 1, 0))
        let proj = ThreeDMath.perspective(fovy: .pi / 3.5, aspect: 1, near: 0.1, far: 60)
        var skyView = view * ThreeDMath.rotationY(-0.785)
        skyView.columns.3 = SIMD4(0, 0, 0, 1)

        let lightPos = SIMD3<Float>(3.0, 5.2, 3.0)
        let lightVP = ThreeDMath.orthographic(halfExtent: 4.5, near: 0.5, far: 16)
            * ThreeDMath.lookAt(eye: lightPos, target: .zero, up: SIMD3(0, 1, 0))
        var scene = ThreeDSceneUniforms(
            viewProj: proj * view, lightViewProj: lightVP, cameraPos: eye,
            lightDir: lightPos, lightColor: SIMD3(2.4, 2.3, 2.1)
        )
        scene.pointPos.0 = SIMD4(-2.2, 1.8, 1.5, 1)
        scene.pointColor.0 = SIMD4(0.6, 0.25, 0.15, 1)
        scene.pointPos.1 = SIMD4(2.2, 1.8, 1.5, 1)
        scene.pointColor.1 = SIMD4(0.2, 0.45, 0.9, 1)

        return ShadowLitContext(
            shadowPipe: try makeShadowPipeline(gpu),
            skyPipe: skyPipe,
            litPipe: litPipe,
            outlinePipe: outlinePipe,
            tonemapPipe: tonemapPipe,
            dsShadow: ThreeDMath.makeDepthState(gpu.device, compare: .less, write: true),
            dsSky: ThreeDMath.makeDepthState(gpu.device, compare: .lessEqual, write: false),
            dsLit: ThreeDMath.makeDepthState(gpu.device, compare: .less, write: true),
            dsWriteStencil: ThreeDMath.makeDepthState(
                gpu.device, compare: .less, write: true, stencilCompare: .always, stencilPass: .replace
            ),
            dsOutline: ThreeDMath.makeDepthState(
                gpu.device, compare: .lessEqual, write: false, stencilCompare: .notEqual, stencilPass: .keep
            ),
            linSampler: linSampler,
            cmpSampler: cmpSampler,
            cube: try ThreeDMath.cubeMesh(gpu, half: 0.55),
            skyCube: try ThreeDMath.cubeMesh(gpu, half: 1.0),
            floorPlane: try ThreeDMath.planeMesh(gpu, half: 5.5, uvScale: 6.0),
            sphere: try ThreeDMath.sphereMesh(gpu, radius: 0.65, stacks: 14, slices: 20),
            albedo: try await ThreeDMath.makeMipCheckerTexture(gpu),
            normal: try await ThreeDMath.makeNormalTexture(gpu),
            shadowMap: try gpu.texture(.depth32Float, shadowSize, shadowSize, usage: [.renderTarget, .shaderRead]),
            skybox: try await ThreeDMath.makeSkyboxCube(gpu),
            hdrColor: try gpu.texture(.rgba16Float, s, s),
            hdrDepth: try gpu.texture(dsFmt, s, s, usage: [.renderTarget]),
            ldrColor: try gpu.texture(.bgra8Unorm, s, s),
            scene: scene,
            vp: proj * view,
            skyVP: proj * skyView,
            lightVP: lightVP,
            casterModel: ThreeDMath.translation(-0.4, 0.85, 0.2) * ThreeDMath.rotationY(0.35),
            sphereModel: ThreeDMath.translation(1.5, 0.7, 0.4)
        )
    }

    public static func shadowsLighting(_ gpu: GPU) async throws -> ThreeDShadowsLightingReading {
        let ctx = try await makeShadowLitContext(gpu)
        let timing = try await gpu.run { cb in
            Self.encodeShadowPass(cb, ctx: ctx)
            Self.encodeLitPass(cb, ctx: ctx)
            Self.encodeTonemapPass(cb, ctx: ctx)
        }
        let hdrBytes = try await gpu.read(ctx.hdrColor, bytesPerPixel: 8)
        let ldrBytes = try await gpu.read(ctx.ldrColor, bytesPerPixel: 4)
        return analyzeShadowsLighting(ctx: ctx, hdrBytes: hdrBytes, ldrBytes: ldrBytes, gpuMs: timing.gpuMilliseconds)
    }

    private static func analyzeShadowsLighting(
        ctx: ShadowLitContext, hdrBytes: [UInt8], ldrBytes: [UInt8], gpuMs: Double
    ) -> ThreeDShadowsLightingReading {
        let s = size
        var nanInf = 0, hdrMax: Float = 0
        hdrBytes.withUnsafeBytes { raw in
            let halfs = raw.bindMemory(to: UInt16.self)
            for i in 0 ..< (s * s * 4) {
                let v = ThreeDMath.decodeFloat16(halfs[i])
                if !v.isFinite { nanInf += 1 } else if i % 4 != 3 { hdrMax = max(hdrMax, v) }
            }
        }
        let luma = { (c: SIMD3<Float>) in c.x * 0.2126 + c.y * 0.7152 + c.z * 0.0722 }
        let shadowPt = ThreeDMath.projectPixel(world: SIMD3(-0.88, 0, -0.28), viewProj: ctx.vp, width: s, height: s)
        let litPt = ThreeDMath.projectPixel(world: SIMD3(-2.4, 0, 1.6), viewProj: ctx.vp, width: s, height: s)
        let shadowRect = ThreeDRect(
            x0: max(0, shadowPt.x - 4), y0: max(0, shadowPt.y - 4),
            x1: min(s, shadowPt.x + 5), y1: min(s, shadowPt.y + 5)
        )
        let litRect = ThreeDRect(
            x0: max(0, litPt.x - 5), y0: max(0, litPt.y - 5),
            x1: min(s, litPt.x + 6), y1: min(s, litPt.y + 6)
        )
        let shadowMean = ThreeDMath.meanRGB(ldrBytes, width: s, rect: shadowRect, bgra: true)
        let litMean = ThreeDMath.meanRGB(ldrBytes, width: s, rect: litRect, bgra: true)

        let spherePt = ThreeDMath.projectPixel(world: SIMD3(1.5, 0.7, 0.4), viewProj: ctx.vp, width: s, height: s)
        let isOutline = { (c: SIMD3<Float>) in c.x > 0.78 && c.y > 0.65 && c.z < 0.35 }
        let sx0 = max(0, spherePt.x - 52), sx1 = min(s, spherePt.x + 52)
        var outlineCount = 0
        for y in max(0, spherePt.y - 52) ..< min(s, spherePt.y + 52) {
            for x in sx0 ..< sx1 where isOutline(ThreeDMath.sampleRGB(ldrBytes, width: s, x: x, y: y, bgra: true)) {
                outlineCount += 1
            }
        }
        var maxTonemap: Float = 0
        for y in 0 ..< s {
            for x in 0 ..< s {
                maxTonemap = max(maxTonemap, luma(ThreeDMath.sampleRGB(ldrBytes, width: s, x: x, y: y, bgra: true)))
            }
        }
        let centerColor = ThreeDMath.sampleRGB(ldrBytes, width: s, x: spherePt.x, y: spherePt.y, bgra: true)
        let leftRect = ThreeDRect(x0: 8, y0: 8, x1: 28, y1: 24)
        let rightRect = ThreeDRect(x0: s - 28, y0: 8, x1: s - 8, y1: 24)
        return ThreeDShadowsLightingReading(
            hdrNanInfCount: nanInf,
            outlinePixels: outlineCount,
            hdrMaxValue: hdrMax,
            shadowFloorLuma: luma(shadowMean),
            litFloorLuma: luma(litMean),
            tonemapMaxLuma: maxTonemap,
            skyLeftRGB: ThreeDMath.meanRGB(ldrBytes, width: s, rect: leftRect, bgra: true),
            skyRightRGB: ThreeDMath.meanRGB(ldrBytes, width: s, rect: rightRect, bgra: true),
            sphereCenterIsOutline: isOutline(centerColor),
            gpuMs: gpuMs
        )
    }

    private static func encodeShadowPass(_ cb: MTLCommandBuffer, ctx: ShadowLitContext) {
        let enc = cb.makeRenderCommandEncoder(descriptor: GPU.pass(depth: ctx.shadowMap, clearDepth: 1.0))!
        enc.setRenderPipelineState(ctx.shadowPipe)
        enc.setDepthStencilState(ctx.dsShadow)
        enc.setFrontFacing(.counterClockwise)
        enc.setCullMode(.front)
        enc.setDepthBias(2.0, slopeScale: 2.0, clamp: 0.02)

        var u = ThreeDModelUniforms(model: ctx.casterModel, viewProj: ctx.lightVP, lightViewProj: ctx.lightVP)
        enc.setVertexBytes(&u, length: MemoryLayout<ThreeDModelUniforms>.stride, index: 1)
        ThreeDMath.drawIndexed(enc, mesh: ctx.cube)
        u.model = ctx.sphereModel
        enc.setVertexBytes(&u, length: MemoryLayout<ThreeDModelUniforms>.stride, index: 1)
        ThreeDMath.drawIndexed(enc, mesh: ctx.sphere)
        enc.endEncoding()
    }

    private static func encodeLitPass(_ cb: MTLCommandBuffer, ctx: ShadowLitContext) {
        let p = GPU.pass(
            ctx.hdrColor,
            clear: GPU.black,
            depth: ctx.hdrDepth,
            depthStore: .dontCare,
            clearDepth: 1.0,
            stencil: ctx.hdrDepth,
            stencilStore: .dontCare,
            clearStencil: 0
        )

        let enc = cb.makeRenderCommandEncoder(descriptor: p)!
        enc.setFrontFacing(.counterClockwise)
        enc.setCullMode(.back)
        var sceneCopy = ctx.scene
        enc.setRenderPipelineState(ctx.litPipe)
        enc.setDepthStencilState(ctx.dsLit)
        enc.setFragmentBytes(&sceneCopy, length: MemoryLayout<ThreeDSceneUniforms>.stride, index: 0)
        enc.setFragmentTexture(ctx.albedo, index: 0)
        enc.setFragmentTexture(ctx.normal, index: 1)
        enc.setFragmentTexture(ctx.shadowMap, index: 2)
        enc.setFragmentTexture(ctx.skybox, index: 3)
        enc.setFragmentSamplerState(ctx.linSampler, index: 0)
        enc.setFragmentSamplerState(ctx.cmpSampler, index: 1)

        var u = ThreeDModelUniforms(
            model: matrix_identity_float4x4, viewProj: ctx.vp, lightViewProj: ctx.lightVP,
            roughness: 0.75, metallic: 0.05
        )
        drawLitMesh(enc, mesh: ctx.floorPlane, uniforms: &u)
        u = ThreeDModelUniforms(
            model: ctx.casterModel, viewProj: ctx.vp, lightViewProj: ctx.lightVP, roughness: 0.25, metallic: 0.2
        )
        drawLitMesh(enc, mesh: ctx.cube, uniforms: &u)

        enc.setDepthStencilState(ctx.dsWriteStencil)
        enc.setStencilReferenceValue(1)
        u = ThreeDModelUniforms(
            model: ctx.sphereModel, viewProj: ctx.vp, lightViewProj: ctx.lightVP, roughness: 0.1, metallic: 0.45
        )
        drawLitMesh(enc, mesh: ctx.sphere, uniforms: &u)

        enc.setRenderPipelineState(ctx.outlinePipe)
        enc.setDepthStencilState(ctx.dsOutline)
        enc.setStencilReferenceValue(1)
        u.tint = SIMD4(2.2, 1.5, 0.08, 1.0)
        drawLitMesh(enc, mesh: ctx.sphere, uniforms: &u)

        enc.setRenderPipelineState(ctx.skyPipe)
        enc.setDepthStencilState(ctx.dsSky)
        enc.setCullMode(.front)
        var skyU = ThreeDModelUniforms(model: matrix_identity_float4x4, viewProj: ctx.skyVP)
        enc.setVertexBytes(&skyU, length: MemoryLayout<ThreeDModelUniforms>.stride, index: 1)
        enc.setFragmentTexture(ctx.skybox, index: 0)
        enc.setFragmentSamplerState(ctx.linSampler, index: 0)
        ThreeDMath.drawIndexed(enc, mesh: ctx.skyCube)
        enc.endEncoding()
    }

    private static func drawLitMesh(
        _ enc: MTLRenderCommandEncoder, mesh: ThreeDMesh, uniforms: inout ThreeDModelUniforms
    ) {
        enc.setVertexBytes(&uniforms, length: MemoryLayout<ThreeDModelUniforms>.stride, index: 1)
        enc.setFragmentBytes(&uniforms, length: MemoryLayout<ThreeDModelUniforms>.stride, index: 1)
        ThreeDMath.drawIndexed(enc, mesh: mesh)
    }

    private static func encodeTonemapPass(_ cb: MTLCommandBuffer, ctx: ShadowLitContext) {
        let enc = cb.makeRenderCommandEncoder(descriptor: GPU.pass(ctx.ldrColor, load: .dontCare))!
        enc.setRenderPipelineState(ctx.tonemapPipe)
        enc.setFragmentTexture(ctx.hdrColor, index: 0)
        enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 3)
        enc.endEncoding()
    }

    private static func makeDeferredContext(_ gpu: GPU) throws -> DeferredContext {
        let s = size
        let gPipe = try gpu.render(
            vertex: "td_gbuffer_vertex", fragment: "td_gbuffer_fragment", format: .rgba8Unorm, depth: .depth32Float
        ) { desc in
            desc.vertexDescriptor = ThreeDMath.vertexDescriptor()
            desc.colorAttachments[1].pixelFormat = .rgba16Float
            desc.colorAttachments[2].pixelFormat = .rgba16Float
        }
        let lightPipe = try gpu.render(
            vertex: "td_fullscreen_vertex", fragment: "td_deferred_light_fragment", format: .bgra8Unorm
        )
        let eye = SIMD3<Float>(0, 4.4, 5.8)
        let vp = ThreeDMath.perspective(fovy: .pi / 3.2, aspect: 1, near: 0.2, far: 40)
            * ThreeDMath.lookAt(eye: eye, target: SIMD3(0, 0.2, 0), up: SIMD3(0, 1, 0))
        var scene = ThreeDSceneUniforms(
            viewProj: vp, lightViewProj: matrix_identity_float4x4,
            cameraPos: eye, lightDir: SIMD3(0.2, 1.0, 0.3), lightColor: SIMD3(0.35, 0.35, 0.35)
        )
        scene.pointPos = (
            SIMD4(-2.2, 1.1, 2.0, 1), SIMD4(2.2, 1.1, 2.0, 1),
            SIMD4(-2.2, 1.1, -2.0, 1), SIMD4(2.2, 1.1, -2.0, 1)
        )
        scene.pointColor = (
            SIMD4(3.2, 0.15, 0.15, 1), SIMD4(0.15, 3.2, 0.15, 1),
            SIMD4(0.15, 0.35, 3.5, 1), SIMD4(3.0, 2.2, 0.1, 1)
        )
        return DeferredContext(
            gPipe: gPipe,
            lightPipe: lightPipe,
            ds: ThreeDMath.makeDepthState(gpu.device, compare: .less, write: true),
            gAlbedo: try gpu.texture(.rgba8Unorm, s, s),
            gNormal: try gpu.texture(.rgba16Float, s, s),
            gPos: try gpu.texture(.rgba16Float, s, s),
            gDepth: try gpu.texture(.depth32Float, s, s, usage: [.renderTarget, .shaderRead]),
            finalColor: try gpu.texture(.bgra8Unorm, s, s),
            floorPlane: try ThreeDMath.planeMesh(gpu, half: 4.5, uvScale: 1.0),
            cube: try ThreeDMath.cubeMesh(gpu, half: 0.5),
            scene: scene,
            vp: vp,
            cubeModel: ThreeDMath.translation(0, 0.5, 0) * ThreeDMath.rotationY(0.6)
        )
    }

    private static func encodeDeferredPasses(_ cb: MTLCommandBuffer, ctx: DeferredContext) {
        let gp = MTLRenderPassDescriptor()
        let clear = MTLClearColor(red: 0, green: 0, blue: 0, alpha: 0)
        for (i, tex) in [ctx.gAlbedo, ctx.gNormal, ctx.gPos].enumerated() {
            gp.colorAttachments[i].texture = tex
            gp.colorAttachments[i].loadAction = .clear
            gp.colorAttachments[i].clearColor = clear
            gp.colorAttachments[i].storeAction = .store
        }
        gp.depthAttachment.texture = ctx.gDepth
        gp.depthAttachment.loadAction = .clear
        gp.depthAttachment.clearDepth = 1.0
        gp.depthAttachment.storeAction = .store

        let gEnc = cb.makeRenderCommandEncoder(descriptor: gp)!
        gEnc.setRenderPipelineState(ctx.gPipe)
        gEnc.setDepthStencilState(ctx.ds)
        gEnc.setFrontFacing(.counterClockwise)
        gEnc.setCullMode(.back)
        var u = ThreeDModelUniforms(
            model: matrix_identity_float4x4, viewProj: ctx.vp, tint: SIMD4(0.9, 0.9, 0.9, 1),
            roughness: 0.6, metallic: 0.1
        )
        drawLitMesh(gEnc, mesh: ctx.floorPlane, uniforms: &u)
        u.model = ctx.cubeModel
        u.tint = SIMD4(1, 1, 1, 1)
        u.metallic = 0.5
        drawLitMesh(gEnc, mesh: ctx.cube, uniforms: &u)
        gEnc.endEncoding()

        let lEnc = cb.makeRenderCommandEncoder(descriptor: GPU.pass(ctx.finalColor, load: .dontCare))!
        var sceneCopy = ctx.scene
        lEnc.setRenderPipelineState(ctx.lightPipe)
        lEnc.setFragmentBytes(&sceneCopy, length: MemoryLayout<ThreeDSceneUniforms>.stride, index: 0)
        lEnc.setFragmentTexture(ctx.gAlbedo, index: 0)
        lEnc.setFragmentTexture(ctx.gNormal, index: 1)
        lEnc.setFragmentTexture(ctx.gPos, index: 2)
        lEnc.setFragmentTexture(ctx.gDepth, index: 3)
        lEnc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 3)
        lEnc.endEncoding()
    }

    public static func deferredMrt(_ gpu: GPU) async throws -> ThreeDDeferredMrtReading {
        let s = size
        let ctx = try makeDeferredContext(gpu)
        let timing = try await gpu.run { cb in Self.encodeDeferredPasses(cb, ctx: ctx) }
        let normBytes = try await gpu.read(ctx.gNormal, bytesPerPixel: 8)
        let posBytes = try await gpu.read(ctx.gPos, bytesPerPixel: 8)
        let depBytes = try await gpu.read(ctx.gDepth, bytesPerPixel: 4)
        let litBytes = try await gpu.read(ctx.finalColor, bytesPerPixel: 4)

        var normNans = 0
        normBytes.withUnsafeBytes { raw in
            let halfs = raw.bindMemory(to: UInt16.self)
            for i in 0 ..< (s * s * 4) where !ThreeDMath.decodeFloat16(halfs[i]).isFinite { normNans += 1 }
        }
        let readHalf3 = { (bytes: [UInt8], pt: (x: Int, y: Int)) -> SIMD3<Float> in
            bytes.withUnsafeBytes { raw in
                let halfs = raw.bindMemory(to: UInt16.self)
                let base = (pt.y * s + pt.x) * 4
                return SIMD3(
                    ThreeDMath.decodeFloat16(halfs[base]),
                    ThreeDMath.decodeFloat16(halfs[base + 1]),
                    ThreeDMath.decodeFloat16(halfs[base + 2])
                )
            }
        }
        let floorPt = ThreeDMath.projectPixel(world: SIMD3(-2.0, 0, -2.0), viewProj: ctx.vp, width: s, height: s)
        let cubeTopPt = ThreeDMath.projectPixel(world: SIMD3(0, 1.0, 0), viewProj: ctx.vp, width: s, height: s)
        let redPt = ThreeDMath.projectPixel(world: SIMD3(-2.2, 0, 2.0), viewProj: ctx.vp, width: s, height: s)
        let greenPt = ThreeDMath.projectPixel(world: SIMD3(2.2, 0, 2.0), viewProj: ctx.vp, width: s, height: s)
        let bluePt = ThreeDMath.projectPixel(world: SIMD3(-2.2, 0, -2.0), viewProj: ctx.vp, width: s, height: s)
        let amberPt = ThreeDMath.projectPixel(world: SIMD3(2.2, 0, -2.0), viewProj: ctx.vp, width: s, height: s)

        return ThreeDDeferredMrtReading(
            normalNanCount: normNans,
            floorNormalLen: simd_length(readHalf3(normBytes, floorPt)),
            cubeNormalLen: simd_length(readHalf3(normBytes, cubeTopPt)),
            floorPosY: readHalf3(posBytes, floorPt).y,
            cubePosY: readHalf3(posBytes, cubeTopPt).y,
            skyDepth: depBytes.loaded(as: Float.self, at: 8 * s + 8),
            floorDepth: depBytes.loaded(as: Float.self, at: floorPt.y * s + floorPt.x),
            cubeDepth: depBytes.loaded(as: Float.self, at: cubeTopPt.y * s + cubeTopPt.x),
            skyRGB: ThreeDMath.sampleRGB(litBytes, width: s, x: 8, y: 8, bgra: true),
            redQuadRGB: ThreeDMath.sampleRGB(litBytes, width: s, x: redPt.x, y: redPt.y, bgra: true),
            greenQuadRGB: ThreeDMath.sampleRGB(litBytes, width: s, x: greenPt.x, y: greenPt.y, bgra: true),
            blueQuadRGB: ThreeDMath.sampleRGB(litBytes, width: s, x: bluePt.x, y: bluePt.y, bgra: true),
            amberQuadRGB: ThreeDMath.sampleRGB(litBytes, width: s, x: amberPt.x, y: amberPt.y, bgra: true),
            gpuMs: timing.gpuMilliseconds
        )
    }
}
