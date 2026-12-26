import Foundation
import HWTestCore
import HWTestGPU
import Metal
import simd

public struct ThreeDVertex {
    public var px: Float, py: Float, pz: Float
    public var nx: Float, ny: Float, nz: Float
    public var tx: Float, ty: Float, tz: Float
    public var u: Float, v: Float
    public var r: UInt8, g: UInt8, b: UInt8, a: UInt8

    public init(
        p: SIMD3<Float>, n: SIMD3<Float>, t: SIMD3<Float>, uv: SIMD2<Float>,
        c: (UInt8, UInt8, UInt8, UInt8) = (255, 255, 255, 255)
    ) {
        px = p.x
        py = p.y
        pz = p.z
        nx = n.x
        ny = n.y
        nz = n.z
        tx = t.x
        ty = t.y
        tz = t.z
        u = uv.x
        v = uv.y
        r = c.0
        g = c.1
        b = c.2
        a = c.3
    }
}

public struct ThreeDModelUniforms {
    public var model: simd_float4x4
    public var viewProj: simd_float4x4
    public var lightViewProj: simd_float4x4
    public var tint: SIMD4<Float>
    public var mode: UInt32
    public var roughness: Float
    public var metallic: Float
    public var pad: Float

    public init(
        model: simd_float4x4 = matrix_identity_float4x4,
        viewProj: simd_float4x4 = matrix_identity_float4x4,
        lightViewProj: simd_float4x4 = matrix_identity_float4x4,
        tint: SIMD4<Float> = SIMD4(1, 1, 1, 1),
        mode: UInt32 = 0,
        roughness: Float = 0.4,
        metallic: Float = 0.0
    ) {
        self.model = model
        self.viewProj = viewProj
        self.lightViewProj = lightViewProj
        self.tint = tint
        self.mode = mode
        self.roughness = roughness
        self.metallic = metallic
        pad = 0
    }
}

public struct ThreeDSceneUniforms {
    public var viewProj: simd_float4x4
    public var lightViewProj: simd_float4x4
    public var cameraPos: SIMD4<Float>
    public var lightDir: SIMD4<Float>
    public var lightColor: SIMD4<Float>
    public var pointPos: (SIMD4<Float>, SIMD4<Float>, SIMD4<Float>, SIMD4<Float>)
    public var pointColor: (SIMD4<Float>, SIMD4<Float>, SIMD4<Float>, SIMD4<Float>)
    public var skyParams: SIMD4<Float>

    public init(
        viewProj: simd_float4x4,
        lightViewProj: simd_float4x4,
        cameraPos: SIMD3<Float>,
        lightDir: SIMD3<Float>,
        lightColor: SIMD3<Float>
    ) {
        self.viewProj = viewProj
        self.lightViewProj = lightViewProj
        self.cameraPos = SIMD4(cameraPos, 1)
        self.lightDir = SIMD4(simd_normalize(lightDir), 0)
        self.lightColor = SIMD4(lightColor, 1)
        pointPos = (SIMD4(0, 0, 0, 1), SIMD4(0, 0, 0, 1), SIMD4(0, 0, 0, 1), SIMD4(0, 0, 0, 1))
        pointColor = (SIMD4(0, 0, 0, 0), SIMD4(0, 0, 0, 0), SIMD4(0, 0, 0, 0), SIMD4(0, 0, 0, 0))
        skyParams = SIMD4(0, 0, 0, 0)
    }
}

public struct ThreeDInstanceData {
    public var model: simd_float4x4
    public var color: SIMD4<Float>

    public init(model: simd_float4x4 = matrix_identity_float4x4, color: SIMD4<Float> = SIMD4(1, 1, 1, 1)) {
        self.model = model
        self.color = color
    }
}

public struct ThreeDComputeParams {
    public var gridSide: UInt32
    public var indexCount: UInt32
    public var phase: Float
    public var spacing: Float

    public init(gridSide: UInt32, indexCount: UInt32, phase: Float, spacing: Float) {
        self.gridSide = gridSide
        self.indexCount = indexCount
        self.phase = phase
        self.spacing = spacing
    }
}

public struct ThreeDRect: Sendable {
    public let x0, y0, x1, y1: Int

    public init(x0: Int, y0: Int, x1: Int, y1: Int) {
        self.x0 = x0
        self.y0 = y0
        self.x1 = x1
        self.y1 = y1
    }
}

public struct ThreeDMesh {
    public let vertexBuffer: MTLBuffer
    public let indexBuffer16: MTLBuffer
    public let indexBuffer32: MTLBuffer
    public let indexCount: Int
}

public enum ThreeDMath {
    public static func vertexDescriptor() -> MTLVertexDescriptor {
        let desc = MTLVertexDescriptor()
        desc.attributes[0].format = .float3
        desc.attributes[0].offset = 0
        desc.attributes[0].bufferIndex = 0
        desc.attributes[1].format = .float3
        desc.attributes[1].offset = 12
        desc.attributes[1].bufferIndex = 0
        desc.attributes[2].format = .float3
        desc.attributes[2].offset = 24
        desc.attributes[2].bufferIndex = 0
        desc.attributes[3].format = .float2
        desc.attributes[3].offset = 36
        desc.attributes[3].bufferIndex = 0
        desc.attributes[4].format = .uchar4Normalized
        desc.attributes[4].offset = 44
        desc.attributes[4].bufferIndex = 0
        desc.layouts[0].stride = MemoryLayout<ThreeDVertex>.stride
        desc.layouts[0].stepFunction = .perVertex
        return desc
    }

    public static func translation(_ x: Float, _ y: Float, _ z: Float) -> simd_float4x4 {
        simd_float4x4(
            SIMD4(1, 0, 0, 0),
            SIMD4(0, 1, 0, 0),
            SIMD4(0, 0, 1, 0),
            SIMD4(x, y, z, 1)
        )
    }

    public static func scale(_ x: Float, _ y: Float, _ z: Float) -> simd_float4x4 {
        simd_float4x4(
            SIMD4(x, 0, 0, 0),
            SIMD4(0, y, 0, 0),
            SIMD4(0, 0, z, 0),
            SIMD4(0, 0, 0, 1)
        )
    }

    public static func rotationY(_ radians: Float) -> simd_float4x4 {
        let c = cos(radians), s = sin(radians)
        return simd_float4x4(
            SIMD4(c, 0, -s, 0),
            SIMD4(0, 1, 0, 0),
            SIMD4(s, 0, c, 0),
            SIMD4(0, 0, 0, 1)
        )
    }

    public static func rotationX(_ radians: Float) -> simd_float4x4 {
        let c = cos(radians), s = sin(radians)
        return simd_float4x4(
            SIMD4(1, 0, 0, 0),
            SIMD4(0, c, s, 0),
            SIMD4(0, -s, c, 0),
            SIMD4(0, 0, 0, 1)
        )
    }

    public static func lookAt(eye: SIMD3<Float>, target: SIMD3<Float>, up: SIMD3<Float>) -> simd_float4x4 {
        let z = simd_normalize(eye - target)
        let x = simd_normalize(simd_cross(up, z))
        let y = simd_cross(z, x)
        return simd_float4x4(
            SIMD4(x.x, y.x, z.x, 0),
            SIMD4(x.y, y.y, z.y, 0),
            SIMD4(x.z, y.z, z.z, 0),
            SIMD4(-simd_dot(x, eye), -simd_dot(y, eye), -simd_dot(z, eye), 1)
        )
    }

    public static func perspective(fovy: Float, aspect: Float, near: Float, far: Float) -> simd_float4x4 {
        let ys = 1 / tan(fovy * 0.5)
        let xs = ys / aspect
        let zs = far / (near - far)
        return simd_float4x4(
            SIMD4(xs, 0, 0, 0),
            SIMD4(0, ys, 0, 0),
            SIMD4(0, 0, zs, -1),
            SIMD4(0, 0, zs * near, 0)
        )
    }

    public static func perspectiveReverseZ(fovy: Float, aspect: Float, near: Float, far: Float) -> simd_float4x4 {
        let ys = 1 / tan(fovy * 0.5)
        let xs = ys / aspect
        let zs = near / (far - near)
        return simd_float4x4(
            SIMD4(xs, 0, 0, 0),
            SIMD4(0, ys, 0, 0),
            SIMD4(0, 0, zs, -1),
            SIMD4(0, 0, far * zs, 0)
        )
    }

    public static func orthographic(halfExtent: Float, near: Float, far: Float) -> simd_float4x4 {
        let inv = 1 / halfExtent
        return simd_float4x4(
            SIMD4(inv, 0, 0, 0),
            SIMD4(0, inv, 0, 0),
            SIMD4(0, 0, -1 / (far - near), 0),
            SIMD4(0, 0, -near / (far - near), 1)
        )
    }

    public static func makeDepthState(
        _ device: MTLDevice,
        compare: MTLCompareFunction,
        write: Bool,
        stencilCompare: MTLCompareFunction = .always,
        stencilPass: MTLStencilOperation = .keep
    ) -> MTLDepthStencilState {
        let desc = MTLDepthStencilDescriptor()
        desc.depthCompareFunction = compare
        desc.isDepthWriteEnabled = write
        let st = MTLStencilDescriptor()
        st.stencilCompareFunction = stencilCompare
        st.depthStencilPassOperation = stencilPass
        desc.frontFaceStencil = st
        desc.backFaceStencil = st
        return device.makeDepthStencilState(descriptor: desc)!
    }

    public static func drawIndexed(_ enc: MTLRenderCommandEncoder, mesh: ThreeDMesh) {
        enc.setVertexBuffer(mesh.vertexBuffer, offset: 0, index: 0)
        enc.drawIndexedPrimitives(
            type: .triangle, indexCount: mesh.indexCount, indexType: .uint16,
            indexBuffer: mesh.indexBuffer16, indexBufferOffset: 0
        )
    }

    public static func makeMesh(_ gpu: GPU, vertices: [ThreeDVertex], indices: [UInt16]) throws -> ThreeDMesh {
        ThreeDMesh(
            vertexBuffer: try gpu.buffer(vertices),
            indexBuffer16: try gpu.buffer(indices),
            indexBuffer32: try gpu.buffer(indices.map(UInt32.init)),
            indexCount: indices.count
        )
    }

    public static func cubeMesh(_ gpu: GPU, half: Float = 0.5, uvScale: Float = 1) throws -> ThreeDMesh {
        let h = half, s = uvScale
        let faces: [(SIMD3<Float>, SIMD3<Float>, [SIMD3<Float>], (UInt8, UInt8, UInt8, UInt8))] = [
            (SIMD3(0, 0, 1), SIMD3(1, 0, 0), [
                SIMD3(-h, -h, h), SIMD3(h, -h, h), SIMD3(h, h, h), SIMD3(-h, h, h),
            ], (235, 55, 55, 255)),
            (SIMD3(0, 0, -1), SIMD3(-1, 0, 0), [
                SIMD3(h, -h, -h), SIMD3(-h, -h, -h), SIMD3(-h, h, -h), SIMD3(h, h, -h),
            ], (55, 215, 75, 255)),
            (SIMD3(1, 0, 0), SIMD3(0, 0, -1), [
                SIMD3(h, -h, h), SIMD3(h, -h, -h), SIMD3(h, h, -h), SIMD3(h, h, h),
            ], (55, 115, 240, 255)),
            (SIMD3(-1, 0, 0), SIMD3(0, 0, 1), [
                SIMD3(-h, -h, -h), SIMD3(-h, -h, h), SIMD3(-h, h, h), SIMD3(-h, h, -h),
            ], (240, 215, 50, 255)),
            (SIMD3(0, 1, 0), SIMD3(1, 0, 0), [
                SIMD3(-h, h, h), SIMD3(h, h, h), SIMD3(h, h, -h), SIMD3(-h, h, -h),
            ], (60, 220, 225, 255)),
            (SIMD3(0, -1, 0), SIMD3(1, 0, 0), [
                SIMD3(-h, -h, -h), SIMD3(h, -h, -h), SIMD3(h, -h, h), SIMD3(-h, -h, h),
            ], (220, 70, 215, 255)),
        ]
        var verts: [ThreeDVertex] = []
        var idx: [UInt16] = []
        let uvs: [SIMD2<Float>] = [SIMD2(0, s), SIMD2(s, s), SIMD2(s, 0), SIMD2(0, 0)]
        for (n, t, corners, color) in faces {
            let base = UInt16(verts.count)
            for i in 0 ..< 4 { verts.append(ThreeDVertex(p: corners[i], n: n, t: t, uv: uvs[i], c: color)) }
            idx += [base, base + 1, base + 2, base, base + 2, base + 3]
        }
        return try makeMesh(gpu, vertices: verts, indices: idx)
    }

    public static func planeMesh(_ gpu: GPU, half: Float, uvScale: Float) throws -> ThreeDMesh {
        let h = half, s = uvScale
        let n = SIMD3<Float>(0, 1, 0), t = SIMD3<Float>(1, 0, 0)
        let verts = [
            ThreeDVertex(p: SIMD3(-h, 0, h), n: n, t: t, uv: SIMD2(0, s)),
            ThreeDVertex(p: SIMD3(h, 0, h), n: n, t: t, uv: SIMD2(s, s)),
            ThreeDVertex(p: SIMD3(h, 0, -h), n: n, t: t, uv: SIMD2(s, 0)),
            ThreeDVertex(p: SIMD3(-h, 0, -h), n: n, t: t, uv: SIMD2(0, 0)),
        ]
        return try makeMesh(gpu, vertices: verts, indices: [0, 1, 2, 0, 2, 3])
    }

    public static func sphereMesh(_ gpu: GPU, radius: Float, stacks: Int, slices: Int) throws -> ThreeDMesh {
        var verts: [ThreeDVertex] = []
        var idx: [UInt16] = []
        for stack in 0 ... stacks {
            let v = Float(stack) / Float(stacks)
            let phi = v * .pi
            let sinPhi = sin(phi), cosPhi = cos(phi)
            for slice in 0 ... slices {
                let u = Float(slice) / Float(slices)
                let theta = u * 2 * .pi
                let sinT = sin(theta), cosT = cos(theta)
                let n = SIMD3<Float>(sinPhi * cosT, cosPhi, sinPhi * sinT)
                let t = SIMD3<Float>(-sinT, 0, cosT)
                verts.append(ThreeDVertex(p: n * radius, n: n, t: t, uv: SIMD2(u * 2, v * 2)))
            }
        }
        let stride = slices + 1
        for stack in 0 ..< stacks {
            for slice in 0 ..< slices {
                let a = UInt16(stack * stride + slice)
                let b = UInt16((stack + 1) * stride + slice)
                let c = UInt16((stack + 1) * stride + slice + 1)
                let d = UInt16(stack * stride + slice + 1)
                idx += [a, d, b, d, c, b]
            }
        }
        return try makeMesh(gpu, vertices: verts, indices: idx)
    }

    public static func makeMipCheckerTexture(_ gpu: GPU, size: Int = 128) async throws -> MTLTexture {
        let levels = Int(log2(Double(size))) + 1
        let tex = try gpu.texture(.rgba8Unorm, size, size, usage: [.shaderRead], mipmaps: levels)
        var bytes = [UInt8](repeating: 255, count: size * size * 4)
        for y in 0 ..< size {
            for x in 0 ..< size {
                let dark = ((x / 8) + (y / 8)) % 2 == 0
                let v: UInt8 = dark ? 48 : 232
                let o = (y * size + x) * 4
                bytes[o] = v
                bytes[o + 1] = v
                bytes[o + 2] = v
            }
        }
        let staging = try gpu.buffer(bytes)
        try await gpu.run { cb in
            let blit = cb.makeBlitCommandEncoder()!
            blit.copy(
                from: staging, sourceOffset: 0, sourceBytesPerRow: size * 4, sourceBytesPerImage: 0,
                sourceSize: MTLSize(width: size, height: size, depth: 1),
                to: tex, destinationSlice: 0, destinationLevel: 0, destinationOrigin: MTLOrigin(x: 0, y: 0, z: 0)
            )
            blit.generateMipmaps(for: tex)
            blit.endEncoding()
        }
        return tex
    }

    public static func makeNormalTexture(_ gpu: GPU, size: Int = 64) async throws -> MTLTexture {
        let tex = try gpu.texture(.rgba8Unorm, size, size, usage: [.shaderRead])
        var bytes = [UInt8](repeating: 255, count: size * size * 4)
        for y in 0 ..< size {
            for x in 0 ..< size {
                let fx = Float(x) / Float(size) * 2 * .pi * 4
                let fy = Float(y) / Float(size) * 2 * .pi * 4
                let n = simd_normalize(SIMD3<Float>(0.35 * cos(fx), 0.35 * sin(fy), 1.0))
                let o = (y * size + x) * 4
                bytes[o] = UInt8(max(0, min(255, Int((n.x * 0.5 + 0.5) * 255))))
                bytes[o + 1] = UInt8(max(0, min(255, Int((n.y * 0.5 + 0.5) * 255))))
                bytes[o + 2] = UInt8(max(0, min(255, Int((n.z * 0.5 + 0.5) * 255))))
            }
        }
        let staging = try gpu.buffer(bytes)
        try await gpu.run { cb in
            let blit = cb.makeBlitCommandEncoder()!
            blit.copy(
                from: staging, sourceOffset: 0, sourceBytesPerRow: size * 4, sourceBytesPerImage: 0,
                sourceSize: MTLSize(width: size, height: size, depth: 1),
                to: tex, destinationSlice: 0, destinationLevel: 0, destinationOrigin: MTLOrigin(x: 0, y: 0, z: 0)
            )
            blit.endEncoding()
        }
        return tex
    }

    public static func makeSkyboxCube(_ gpu: GPU, size: Int = 32) async throws -> MTLTexture {
        let desc = MTLTextureDescriptor.textureCubeDescriptor(pixelFormat: .rgba8Unorm, size: size, mipmapped: false)
        desc.usage = [.shaderRead]
        desc.storageMode = .private
        guard let cube = gpu.device.makeTexture(descriptor: desc) else {
            throw TestFailure("makeTexture(cube) returned nil")
        }
        let faceColors: [(UInt8, UInt8, UInt8)] = [
            (45, 95, 210), (210, 85, 55), (65, 165, 240), (35, 50, 70), (50, 185, 130), (145, 75, 210),
        ]
        var all = [UInt8](repeating: 255, count: 6 * size * size * 4)
        for slice in 0 ..< 6 {
            let (r, g, b) = faceColors[slice]
            for i in 0 ..< (size * size) {
                let o = (slice * size * size + i) * 4
                all[o] = r
                all[o + 1] = g
                all[o + 2] = b
            }
        }
        let staging = try gpu.buffer(all)
        try await gpu.run { cb in
            let blit = cb.makeBlitCommandEncoder()!
            for slice in 0 ..< 6 {
                blit.copy(
                    from: staging, sourceOffset: slice * size * size * 4, sourceBytesPerRow: size * 4,
                    sourceBytesPerImage: 0, sourceSize: MTLSize(width: size, height: size, depth: 1),
                    to: cube, destinationSlice: slice, destinationLevel: 0,
                    destinationOrigin: MTLOrigin(x: 0, y: 0, z: 0)
                )
            }
            blit.endEncoding()
        }
        return cube
    }

    public static func sampleRGB(_ pixels: [UInt8], width: Int, x: Int, y: Int, bgra: Bool = false) -> SIMD3<Float> {
        let o = (y * width + x) * 4
        let c0 = Float(pixels[o]) / 255, c1 = Float(pixels[o + 1]) / 255, c2 = Float(pixels[o + 2]) / 255
        return bgra ? SIMD3(c2, c1, c0) : SIMD3(c0, c1, c2)
    }

    public static func meanRGB(
        _ pixels: [UInt8], width: Int, rect: ThreeDRect, bgra: Bool = false
    ) -> SIMD3<Float> {
        var sum = SIMD3<Float>(0, 0, 0)
        var n = 0
        for y in rect.y0 ..< rect.y1 {
            for x in rect.x0 ..< rect.x1 {
                sum += sampleRGB(pixels, width: width, x: x, y: y, bgra: bgra)
                n += 1
            }
        }
        return n > 0 ? sum / Float(n) : sum
    }

    public static func decodeFloat16(_ bits: UInt16) -> Float {
        Float(Float16(bitPattern: bits))
    }

    public static func projectPixel(
        world: SIMD3<Float>, viewProj: simd_float4x4, width: Int, height: Int
    ) -> (x: Int, y: Int) {
        let clip = viewProj * SIMD4(world, 1)
        let ndc = SIMD3(clip.x, clip.y, clip.z) / clip.w
        let px = Int((ndc.x * 0.5 + 0.5) * Float(width))
        let py = Int((0.5 - ndc.y * 0.5) * Float(height))
        return (max(0, min(width - 1, px)), max(0, min(height - 1, py)))
    }
}
