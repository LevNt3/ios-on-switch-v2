import Foundation
import HWTestCommon
import HWTestCore
import HWTestGPU
import HWTestKit
import Metal

/// Depth/stencil states: the front face's write mask and the back face's own operation (one half of the target drawn
/// clockwise, the other counter-clockwise), a masked equal test whose reference changes between two draws of the same
/// state (only the first may pass), and a depth compare.
struct NativeDepthStencilTest: NativeObjectTest {
    let id = "metal.native.depth_stencil"
    let name = "Depth/stencil states are the device's own: both faces, masks, compares, per-draw references"

    static func face(
        _ compare: MTLCompareFunction, pass: MTLStencilOperation, read: UInt32 = 0xff, write: UInt32 = 0xff
    ) -> MTLStencilDescriptor {
        let face = MTLStencilDescriptor()
        face.stencilCompareFunction = compare
        face.depthStencilPassOperation = pass
        face.readMask = read
        face.writeMask = write
        return face
    }

    func exercise(_ gpu: GPU, _ metrics: inout Metrics) async throws -> NativeWork {
        let size = 64
        let color = try gpu.texture(.rgba8Unorm, size, size)
        let depth = try gpu.texture(.depth32Float_stencil8, size, size, usage: [.renderTarget])
        let pipeline = try gpu.render(
            fragment: "solid_fragment", format: .rgba8Unorm, depth: .depth32Float_stencil8,
            stencil: .depth32Float_stencil8
        )
        let faces = try gpu.depthStencil(.less, write: true) {
            $0.frontFaceStencil = Self.face(.always, pass: .replace, write: 0x3c)
            $0.backFaceStencil = Self.face(.always, pass: .incrementClamp)
        }
        let masked = Self.face(.equal, pass: .keep, read: 0x0c)
        let equal = try gpu.depthStencil(.always, write: false) {
            $0.frontFaceStencil = masked
            $0.backFaceStencil = masked
        }
        let greater = try gpu.depthStencil(.greater, write: false)
        var work = NativeWork(objects: [faces, equal, greater])
        let timing = try await gpu.run { commands in
            let pass = GPU.pass(color, clear: GPU.black, depth: depth, clearDepth: 1, stencil: depth, clearStencil: 0)
            let encoder = commands.makeRenderCommandEncoder(descriptor: pass)!
            encoder.setRenderPipelineState(pipeline)
            encoder.setDepthStencilState(faces)
            encoder.setStencilReferenceValues(front: 0xff, back: 0)
            encoder.setFrontFacing(.clockwise)
            GPU.draw(encoder, corners: GPU.quad(x0: -1, y0: -1, x1: 0, y1: 1, z: 0.5), color: SIMD4(1, 0, 0, 1))
            encoder.setFrontFacing(.counterClockwise)
            GPU.draw(encoder, corners: GPU.quad(x0: 0, y0: -1, x1: 1, y1: 1, z: 0.5), color: SIMD4(1, 0, 0, 1))
            encoder.setDepthStencilState(equal)
            encoder.setStencilReferenceValue(0x0c)
            GPU.draw(encoder, corners: GPU.quad(x0: -1, y0: -1, x1: 1, y1: 1, z: 0.1), color: SIMD4(0, 1, 0, 1))
            encoder.setStencilReferenceValue(0x04)
            GPU.draw(encoder, corners: GPU.quad(x0: -1, y0: -1, x1: 1, y1: 1, z: 0.1), color: SIMD4(0, 0, 1, 1))
            encoder.setDepthStencilState(greater)
            GPU.draw(encoder, corners: GPU.quad(x0: -1, y0: 0, x1: 1, y1: 1, z: 0.9), color: SIMD4(1, 1, 0, 1))
            encoder.endEncoding()
        }
        work.paths.append(timing.path)
        let pixels = try await gpu.read(color, bytesPerPixel: 4)
        let stencils = try await gpu.read(depth, bytesPerPixel: 1, options: .stencilFromDepthStencil)
        // which half the clockwise quad's face is depends on the quad's own winding: one half holds the front face's
        // masked replace (0xff & 0x3c), the other the back face's increment
        let left = stencils[(size / 2) * size], right = stencils[(size / 2) * size + size - 1]
        metrics.set("stencil_halves", "\(left),\(right)")
        if Set([left, right]) != [0x3c, 1] { work.failures.append("stencil halves \(left)/\(right), not 0x3c and 1") }
        var wrongColor = 0, wrongStencil = 0
        for y in 0 ..< size {
            for x in 0 ..< size {
                let half = x < size / 2 ? left : right
                if stencils[y * size + x] != half { wrongStencil += 1 }
                let want: [UInt8] =
                    y < size / 2 ? [255, 255, 0, 255] : half == 0x3c ? [0, 255, 0, 255] : [255, 0, 0, 255]
                if Array(pixels.pixel(x, y, width: size)) != want { wrongColor += 1 }
            }
        }
        metrics.set("wrong_color", wrongColor)
        metrics.set("wrong_stencil", wrongStencil)
        if wrongColor != 0 { work.failures.append("\(wrongColor) pixels miss their test's colour") }
        if wrongStencil != 0 { work.failures.append("\(wrongStencil) stencil values differ from their half") }
        return work
    }
}

/// Fences: a blit's copy into a private buffer updates a fence that a render encoder of the same command buffer waits
/// for before its fragments read the buffer, and a second command buffer's pass waits for a fence the first one's blit
/// updated. The colours are the copied ones.
struct NativeFenceTest: NativeObjectTest {
    let id = "metal.native.fence"
    let name = "Fences are the device's own and order a blit's writes before a later pass's reads"

    static func copy(_ commands: MTLCommandBuffer, _ source: MTLBuffer, _ target: MTLBuffer, _ fence: MTLFence) {
        let blit = commands.makeBlitCommandEncoder()!
        blit.copy(from: source, sourceOffset: 0, to: target, destinationOffset: 0, size: 16)
        blit.updateFence(fence)
        blit.endEncoding()
    }

    static func draw(
        _ commands: MTLCommandBuffer, _ pipeline: MTLRenderPipelineState, into texture: MTLTexture,
        colour: MTLBuffer, after fence: MTLFence
    ) {
        let pass = MTLRenderPassDescriptor()
        pass.colorAttachments[0].texture = texture
        pass.colorAttachments[0].loadAction = .clear
        pass.colorAttachments[0].clearColor = MTLClearColor(red: 0, green: 0, blue: 0, alpha: 1)
        let encoder = commands.makeRenderCommandEncoder(descriptor: pass)!
        encoder.waitForFence(fence, before: .fragment)
        encoder.setRenderPipelineState(pipeline)
        encoder.setFragmentBuffer(colour, offset: 0, index: 0)
        GPU.drawQuad(encoder)
        encoder.endEncoding()
    }

    func exercise(_ gpu: GPU, _ metrics: inout Metrics) async throws -> NativeWork {
        let size = 32
        guard let inside = gpu.device.makeFence(), let across = gpu.device.makeFence(),
              let colour = gpu.device.makeBuffer(length: 16, options: .storageModePrivate)
        else { throw TestFailure("no fence or private buffer") }
        var work = NativeWork(objects: [inside, across])
        let magenta = try gpu.buffer([SIMD4<Float>(1, 0, 1, 1)]), green = try gpu.buffer([SIMD4<Float>(0, 1, 0, 1)])
        let pipeline = try gpu.render(fragment: "solid_fragment", format: .rgba8Unorm)
        let first = try gpu.texture(.rgba8Unorm, size, size), second = try gpu.texture(.rgba8Unorm, size, size)
        let one = try await gpu.run { commands in
            Self.copy(commands, magenta, colour, inside)
            Self.draw(commands, pipeline, into: first, colour: colour, after: inside)
        }
        let copied = try gpu.commit { Self.copy($0, green, colour, across) }
        let drawn = try gpu.commit { Self.draw($0, pipeline, into: second, colour: colour, after: across) }
        try gpu.finish([copied, drawn])
        work.paths += [one.path, GM20BFacade.path(of: copied), GM20BFacade.path(of: drawn)]
        var wrong = 0
        for (texture, want) in [(first, [UInt8](arrayLiteral: 255, 0, 255, 255)), (second, [0, 255, 0, 255])] {
            let pixels = try await gpu.read(texture, bytesPerPixel: 4)
            for y in 0 ..< size {
                for x in 0 ..< size where Array(pixels.pixel(x, y, width: size)) != want { wrong += 1 }
            }
        }
        metrics.set("wrong_pixels", wrong)
        if wrong != 0 { work.failures.append("\(wrong) pixels miss the colour the fence ordered") }
        return work
    }
}

enum NativeObjectTests {
    static let all: [any HWTest] = [
        NativeDepthStencilTest(), NativeSharedEventTest(), NativeFenceTest(), NativeArgumentEncoderTest(),
        NativeBinaryArchiveTest(), NativeHiddenDepthTest(), NativeEventWaitTest(),
    ]
}
