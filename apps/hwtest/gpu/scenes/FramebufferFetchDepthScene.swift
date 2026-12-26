import Foundation
import HWTestCore
import HWTestGPU
import Metal

struct FramebufferFetchDepthScene: GPUScene {
    let id = "gpu.gm20b.framebuffer_fetch_depth"
    let name = "Framebuffer fetch depth/stencil writes, multisampling and fixed-function transitions"

    private static let size = 32

    func run(_ gpu: GPU) async throws -> SceneResult {
        var result = SceneResult()
        var packed: [Bool] = []
        for samples in [1, 2, 4, 8] where gpu.device.supportsTextureSampleCount(samples) {
            for stencil in [false, true] {
                for memoryless in [false, true] {
                    do {
                        try await draw(
                            gpu, samples: samples, stencil: stencil, memoryless: memoryless, &packed, &result
                        )
                    } catch {
                        result.expect(false, "\(Self.key(samples, stencil, memoryless)): \(GPU.describe(error))")
                    }
                }
            }
        }
        if !packed.isEmpty {
            result.metrics.set("packed", "\(packed.filter { $0 }.count)/\(packed.count)")
        }
        return result
    }

    private static func key(_ samples: Int, _ stencil: Bool, _ memoryless: Bool) -> String {
        "\(stencil ? "depth_stencil" : "depth")_\(samples)x\(memoryless ? "_memoryless" : "")"
    }

    /// One case in a command buffer of its own: a case that throws leaves the other cases' compares. A memoryless zeta
    /// (the driver's compressed backings: comp.h backingKind) lives for the first pass alone, so its case reads
    /// that pass's picture and draws no verify pass.
    private func draw(
        _ gpu: GPU, samples: Int, stencil: Bool, memoryless: Bool, _ packed: inout [Bool], _ result: inout SceneResult
    ) async throws {
        let key = Self.key(samples, stencil, memoryless)
        let format: MTLPixelFormat = stencil ? .depth32Float_stencil8 : .depth32Float
        let depth = try gpu.texture(
            format, Self.size, Self.size, usage: [.renderTarget], samples: samples,
            storage: memoryless ? .memoryless : .private
        )
        let target = try gpu.texture(.rgba8Unorm, Self.size, Self.size, samples: samples)
        let resolved = try gpu.texture(.rgba8Unorm, Self.size, Self.size)
        let snapshot = try gpu.texture(.rgba8Unorm, Self.size, Self.size)
        let fetch = try gpu.render(
            vertex: "fetch_depth_vertex", fragment: "fetch_add_fragment", format: .rgba8Unorm,
            samples: samples, depth: format, stencil: stencil ? format : .invalid
        )
        let ordinary = try gpu.render(
            vertex: "fetch_depth_vertex", fragment: "solid_fragment", format: .rgba8Unorm,
            samples: samples, depth: format, stencil: stencil ? format : .invalid
        )
        let less = try Self.state(gpu, stencil: stencil, depth: .less, stencilCompare: .always)
        let equalStencil = try Self.state(gpu, stencil: stencil, depth: .less, stencilCompare: .equal)
        let final = try Self.state(gpu, stencil: stencil, depth: .equal, stencilCompare: .equal)
        let before = GM20BFacade.counters(of: gpu.device)
        let timing = try await gpu.run { commands in
            func pass(clear: Bool) -> MTLRenderPassDescriptor {
                let pass = GPU.pass(
                    target,
                    load: clear ? .clear : .load,
                    store: samples == 1 ? .store : .storeAndMultisampleResolve,
                    clear: GPU.black
                )
                if samples > 1 { pass.colorAttachments[0].resolveTexture = resolved }
                pass.depthAttachment.texture = depth
                pass.depthAttachment.loadAction = clear ? .clear : .load
                pass.depthAttachment.clearDepth = 1
                pass.depthAttachment.storeAction = memoryless ? .dontCare : .store
                if stencil {
                    pass.stencilAttachment.texture = depth
                    pass.stencilAttachment.loadAction = clear ? .clear : .load
                    pass.stencilAttachment.clearStencil = 0
                    pass.stencilAttachment.storeAction = memoryless ? .dontCare : .store
                }
                return pass
            }
            func draw(
                _ encoder: MTLRenderCommandEncoder, _ pipeline: MTLRenderPipelineState,
                _ state: MTLDepthStencilState, _ z: Float, _ color: SIMD4<Float>, _ reference: UInt32 = 0
            ) {
                encoder.setRenderPipelineState(pipeline)
                encoder.setDepthStencilState(state)
                encoder.setStencilReferenceValue(reference)
                var depth = z
                var color = color
                encoder.setVertexBytes(&depth, length: 4, index: 0)
                encoder.setFragmentBytes(&color, length: 16, index: 0)
                encoder.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 3)
            }
            let encoder = commands.makeRenderCommandEncoder(descriptor: pass(clear: true))!
            draw(encoder, fetch, less, 0.75, SIMD4(0.125, 0, 0, 1))
            draw(encoder, fetch, less, 0.625, SIMD4(0, 0.5, 0, -1))
            draw(encoder, fetch, less, 0.875, SIMD4(0, 0.5, 0, 1))
            draw(encoder, ordinary, equalStencil, 0.5, SIMD4(0.25, 0.25, 0.25, 1), 2)
            draw(encoder, fetch, equalStencil, 0.625, SIMD4(0, 0.5, 0, 1), 3)
            draw(encoder, fetch, equalStencil, 0.25, SIMD4(0.125, 0, 0, 1), 4)
            if stencil {
                draw(encoder, fetch, equalStencil, 0.125, SIMD4(0, 0.5, 0, 1), 7)
                draw(encoder, fetch, equalStencil, 0.375, SIMD4(0, 0.5, 0, 1), 6)
            }
            draw(encoder, fetch, equalStencil, 0.1875, SIMD4(0, 0, 0.125, 1), 7)
            encoder.endEncoding()
            let blit = commands.makeBlitCommandEncoder()!
            blit.copy(
                from: samples == 1 ? target : resolved, sourceSlice: 0, sourceLevel: 0,
                sourceOrigin: MTLOrigin(), sourceSize: MTLSize(width: Self.size, height: Self.size, depth: 1),
                to: snapshot, destinationSlice: 0, destinationLevel: 0, destinationOrigin: MTLOrigin()
            )
            blit.endEncoding()
            if !memoryless {
                let verify = commands.makeRenderCommandEncoder(descriptor: pass(clear: false))!
                draw(verify, ordinary, final, 0.1875, SIMD4(0.625, 0.5, 0.375, 1), 8)
                verify.endEncoding()
            }
        }
        result.metrics.set("path_\(key)", timing.path)
        if GM20BFacade.kind(of: gpu.device) == "gm20b" {
            result.expect(timing.path == "gm20b", "\(key) did not execute entirely raw: \(timing.path)")
            if let fetchPacked = GM20BFacade.packed(fetch), let ordinaryPacked = GM20BFacade.packed(ordinary) {
                packed.append(fetchPacked && ordinaryPacked)
                result.expect(packed.last!, "\(key): a state made at its creation, not the pack's")
            }
            let after = GM20BFacade.counters(of: gpu.device)
            let draws = (after["interlock_draws"] ?? 0) - (before["interlock_draws"] ?? 0)
            result.metrics.set("interlock_\(key)", draws)
            result.expect(draws >= 5, "\(key) has no confirmed native interlock draw coverage")
        }
        var reads: [(String, MTLTexture, [Float])] = [("fetch", snapshot, [0.375, 0.25, 0.375, 1])]
        if !memoryless {
            reads.append(("stored_depth_stencil", samples == 1 ? target : resolved, [0.625, 0.5, 0.375, 1]))
        }
        for (label, texture, expected) in reads {
            let bytes = try await gpu.read(texture, bytesPerPixel: 4)
            result.compare(
                "\(key)_\(label)", bytes: bytes,
                expected: Patterns.repeated(TexelFormat.rgba8Unorm.encode(expected), count: Self.size * Self.size),
                format: .rgba8Unorm, width: Self.size, height: Self.size, tolerance: 2.0 / 255
            )
        }
    }

    private static func state(
        _ gpu: GPU, stencil: Bool, depth: MTLCompareFunction, stencilCompare: MTLCompareFunction
    ) throws -> MTLDepthStencilState {
        let descriptor = MTLDepthStencilDescriptor()
        descriptor.depthCompareFunction = depth
        descriptor.isDepthWriteEnabled = true
        if stencil {
            let face = MTLStencilDescriptor()
            face.stencilCompareFunction = stencilCompare
            face.stencilFailureOperation = .incrementClamp
            face.depthFailureOperation = .incrementClamp
            face.depthStencilPassOperation = .incrementClamp
            descriptor.frontFaceStencil = face
            descriptor.backFaceStencil = face
        }
        guard let state = gpu.device.makeDepthStencilState(descriptor: descriptor) else {
            throw TestFailure("makeDepthStencilState returned nil")
        }
        return state
    }
}
