import Foundation
import HWTestCore
import IOSurface
import Metal

extension GPU {
    public static let black = MTLClearColor(red: 0, green: 0, blue: 0, alpha: 1)

    public static func pass(
        _ color: MTLTexture? = nil,
        load: MTLLoadAction = .clear,
        store: MTLStoreAction = .store,
        clear: MTLClearColor? = nil,
        slice: Int = 0,
        level: Int = 0,
        resolve: MTLTexture? = nil,
        depth: MTLTexture? = nil,
        depthLoad: MTLLoadAction = .clear,
        depthStore: MTLStoreAction = .store,
        clearDepth: Double? = nil,
        stencil: MTLTexture? = nil,
        stencilLoad: MTLLoadAction = .clear,
        stencilStore: MTLStoreAction = .store,
        clearStencil: UInt32? = nil,
        arrayLength: Int = 0
    ) -> MTLRenderPassDescriptor {
        let pass = MTLRenderPassDescriptor()
        if let color {
            let att = pass.colorAttachments[0]!
            att.texture = color
            att.loadAction = load
            att.storeAction = store
            if let clear { att.clearColor = clear }
            if slice != 0 { att.slice = slice }
            if level != 0 { att.level = level }
            if let resolve { att.resolveTexture = resolve }
        }
        if let depth {
            pass.depthAttachment.texture = depth
            pass.depthAttachment.loadAction = depthLoad
            pass.depthAttachment.storeAction = depthStore
            if let clearDepth { pass.depthAttachment.clearDepth = clearDepth }
        }
        if let stencil {
            pass.stencilAttachment.texture = stencil
            pass.stencilAttachment.loadAction = stencilLoad
            pass.stencilAttachment.storeAction = stencilStore
            if let clearStencil { pass.stencilAttachment.clearStencil = clearStencil }
        }
        if arrayLength != 0 { pass.renderTargetArrayLength = arrayLength }
        return pass
    }

    public static func clear(
        _ commands: MTLCommandBuffer,
        _ color: MTLTexture?,
        clear: MTLClearColor? = nil,
        slice: Int = 0,
        level: Int = 0,
        store: MTLStoreAction = .store
    ) {
        commands.makeRenderCommandEncoder(
            descriptor: pass(color, load: .clear, store: store, clear: clear, slice: slice, level: level)
        )!.endEncoding()
    }

    public static func drawQuad(
        _ encoder: MTLRenderCommandEncoder,
        pipeline: MTLRenderPipelineState? = nil,
        corners: [SIMD4<Float>] = fullScreen
    ) {
        if let pipeline { encoder.setRenderPipelineState(pipeline) }
        var corners = corners
        encoder.setVertexBytes(&corners, length: MemoryLayout<SIMD4<Float>>.stride * corners.count, index: 0)
        encoder.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4)
    }

    public func render(
        library: MTLLibrary, vertex: String = "quad_vertex", fragment: String,
        format: MTLPixelFormat = .rgba8Unorm, samples: Int = 1,
        depth: MTLPixelFormat = .invalid, stencil: MTLPixelFormat = .invalid,
        configure: (MTLRenderPipelineDescriptor) -> Void = { _ in }
    ) throws -> MTLRenderPipelineState {
        let descriptor = MTLRenderPipelineDescriptor()
        descriptor.vertexFunction = library.makeFunction(name: vertex)
        descriptor.fragmentFunction = library.makeFunction(name: fragment)
        descriptor.colorAttachments[0].pixelFormat = format
        descriptor.rasterSampleCount = samples
        descriptor.depthAttachmentPixelFormat = depth
        descriptor.stencilAttachmentPixelFormat = stencil
        configure(descriptor)
        return try device.makeRenderPipelineState(descriptor: descriptor)
    }

    public func depthStencil(
        _ compare: MTLCompareFunction = .always,
        write: Bool = false,
        configure: (MTLDepthStencilDescriptor) -> Void = { _ in }
    ) throws -> MTLDepthStencilState {
        let descriptor = MTLDepthStencilDescriptor()
        descriptor.depthCompareFunction = compare
        descriptor.isDepthWriteEnabled = write
        configure(descriptor)
        guard let state = device.makeDepthStencilState(descriptor: descriptor) else {
            throw TestFailure("makeDepthStencilState returned nil")
        }
        return state
    }

    public func stencilState(
        compare: MTLCompareFunction,
        pass: MTLStencilOperation = .keep,
        fail: MTLStencilOperation = .keep,
        depthFail: MTLStencilOperation = .keep,
        depthCompare: MTLCompareFunction = .always,
        depthWrite: Bool = false
    ) throws -> MTLDepthStencilState {
        try depthStencil(depthCompare, write: depthWrite) { descriptor in
            let face = MTLStencilDescriptor()
            face.stencilCompareFunction = compare
            face.stencilFailureOperation = fail
            face.depthFailureOperation = depthFail
            face.depthStencilPassOperation = pass
            descriptor.frontFaceStencil = face
            descriptor.backFaceStencil = face
        }
    }

    public func sampler(
        min: MTLSamplerMinMagFilter = .nearest,
        mag: MTLSamplerMinMagFilter = .nearest,
        mip: MTLSamplerMipFilter = .notMipmapped,
        address: MTLSamplerAddressMode = .clampToEdge,
        configure: (MTLSamplerDescriptor) -> Void = { _ in }
    ) throws -> MTLSamplerState {
        let descriptor = MTLSamplerDescriptor()
        descriptor.minFilter = min
        descriptor.magFilter = mag
        descriptor.mipFilter = mip
        descriptor.sAddressMode = address
        descriptor.tAddressMode = address
        configure(descriptor)
        guard let state = device.makeSamplerState(descriptor: descriptor) else {
            throw TestFailure("makeSamplerState returned nil")
        }
        return state
    }

    public static func enableAlphaBlend(_ descriptor: MTLRenderPipelineDescriptor, constantAlpha: Bool = false) {
        let color = descriptor.colorAttachments[0]!
        color.isBlendingEnabled = true
        color.sourceRGBBlendFactor = constantAlpha ? .blendAlpha : .sourceAlpha
        color.destinationRGBBlendFactor = constantAlpha ? .oneMinusBlendAlpha : .oneMinusSourceAlpha
        color.sourceAlphaBlendFactor = .one
        color.destinationAlphaBlendFactor = .oneMinusSourceAlpha
    }

    public static func makeBGRA8Surface(
        width: Int, height: Int, rowBytes: Int? = nil, fill: [UInt8]? = nil
    ) throws -> IOSurface {
        let rowBytes = rowBytes ?? width * 4
        let properties: [IOSurfacePropertyKey: Any] = [
            .width: width, .height: height, .bytesPerElement: 4, .bytesPerRow: rowBytes,
            .allocSize: rowBytes * height, .pixelFormat: 0x4247_5241,
        ]
        guard let surface = IOSurface(properties: properties) else {
            throw TestFailure("IOSurface(\(width)x\(height)) returned nil")
        }
        if let fill, fill.count == 4 {
            surface.lock(options: [], seed: nil)
            for at in stride(from: 0, to: rowBytes * height, by: 4) {
                (surface.baseAddress + at).copyMemory(from: fill, byteCount: 4)
            }
            surface.unlock(options: [], seed: nil)
        }
        return surface
    }

    public static func makeRB4Surface(width: Int, height: Int, scribble: Bool = false) throws -> IOSurface {
        let lumaBytes = width * height, chromaOffset = 4096 * ((lumaBytes + 4095) / 4096)
        let plane = { (bytes: Int, offset: Int) -> [String: Any] in
            [
                IOSurfacePropertyKey.planeWidth.rawValue: width, IOSurfacePropertyKey.planeHeight.rawValue: height,
                IOSurfacePropertyKey.planeBytesPerElement.rawValue: bytes,
                IOSurfacePropertyKey.planeBytesPerRow.rawValue: width * bytes,
                IOSurfacePropertyKey.planeOffset.rawValue: offset,
                IOSurfacePropertyKey.planeSize.rawValue: width * height * bytes,
            ]
        }
        let properties: [IOSurfacePropertyKey: Any] = [
            .width: width, .height: height, .pixelFormat: OSType(0x5F52_4234),
            .planeInfo: [plane(1, 0), plane(2, chromaOffset)], .allocSize: chromaOffset + 2 * width * height,
        ]
        guard let surface = IOSurface(properties: properties) else { throw TestFailure("no '_RB4' surface") }
        if scribble {
            surface.lock(options: [], seed: nil)
            let base = surface.baseAddress.assumingMemoryBound(to: UInt8.self)
            for i in 0 ..< surface.allocationSize { base[i] = UInt8(truncatingIfNeeded: i * 31 + 7) }
            surface.unlock(options: [], seed: nil)
        }
        return surface
    }

    public static func readTwoPlanes(_ surface: IOSurface, width: Int,
                                     height: Int) -> (luma: [UInt8], chroma: [UInt8]) {
        surface.lock(options: .readOnly, seed: nil)
        defer { surface.unlock(options: .readOnly, seed: nil) }
        let ref = unsafeBitCast(surface, to: IOSurfaceRef.self)
        let luma = IOSurfaceGetBaseAddressOfPlane(ref, 0).assumingMemoryBound(to: UInt8.self)
        let chroma = IOSurfaceGetBaseAddressOfPlane(ref, 1).assumingMemoryBound(to: UInt8.self)
        return (
            Array(UnsafeBufferPointer(start: luma, count: width * height)),
            Array(UnsafeBufferPointer(start: chroma, count: 2 * width * height))
        )
    }

    public static func quadPatchVertices() -> MTLVertexDescriptor {
        let vertices = MTLVertexDescriptor()
        vertices.attributes[0].format = .float4
        vertices.attributes[0].bufferIndex = 0
        vertices.layouts[0].stride = MemoryLayout<SIMD4<Float>>.stride
        vertices.layouts[0].stepFunction = .perPatchControlPoint
        return vertices
    }

    public static let unitQuadPatch: [SIMD4<Float>] = [
        SIMD4(-1, -1, 0, 1), SIMD4(1, -1, 0, 1), SIMD4(1, 1, 0, 1), SIMD4(-1, 1, 0, 1),
    ]

    public func quadPatchPipelineDescriptor(
        library: MTLLibrary, vertex: String, fragment: String,
        format: MTLPixelFormat = .rgba8Unorm, depth: MTLPixelFormat = .invalid,
        maxFactor: Int = 16, step: MTLTessellationFactorStepFunction = .constant, indirect: Bool = false
    ) -> MTLRenderPipelineDescriptor {
        let descriptor = MTLRenderPipelineDescriptor()
        descriptor.vertexFunction = library.makeFunction(name: vertex)
        descriptor.fragmentFunction = library.makeFunction(name: fragment)
        descriptor.colorAttachments[0].pixelFormat = format
        descriptor.depthAttachmentPixelFormat = depth
        descriptor.vertexDescriptor = Self.quadPatchVertices()
        descriptor.tessellationPartitionMode = .integer
        descriptor.tessellationFactorStepFunction = step
        descriptor.maxTessellationFactor = maxFactor
        descriptor.supportIndirectCommandBuffers = indirect
        return descriptor
    }
}

extension MTLBlitCommandEncoder {
    public func copyTexture(
        _ texture: MTLTexture, to buffer: MTLBuffer, bytesPerPixel: Int,
        slice: Int = 0, level: Int = 0, plane: Int = 0, destinationOffset: Int = 0,
        options: MTLBlitOption = []
    ) {
        let width = max(1, texture.width >> level), height = max(1, texture.height >> level)
        let rowBytes = width * bytesPerPixel, imageBytes = rowBytes * height
        let origin = MTLOrigin(x: 0, y: 0, z: plane), size = MTLSize(width: width, height: height, depth: 1)
        // m2v's blit encoder has only the form without options: the other is answered zero and copies nothing
        if options.isEmpty {
            copy(
                from: texture, sourceSlice: slice, sourceLevel: level, sourceOrigin: origin, sourceSize: size,
                to: buffer, destinationOffset: destinationOffset, destinationBytesPerRow: rowBytes,
                destinationBytesPerImage: imageBytes
            )
        } else {
            copy(
                from: texture, sourceSlice: slice, sourceLevel: level, sourceOrigin: origin, sourceSize: size,
                to: buffer, destinationOffset: destinationOffset, destinationBytesPerRow: rowBytes,
                destinationBytesPerImage: imageBytes, options: options
            )
        }
    }

    public func copySlices(_ texture: MTLTexture, to buffer: MTLBuffer, bytesPerPixel: Int, slices: Int? = nil) {
        let imageBytes = texture.width * texture.height * bytesPerPixel
        for slice in 0 ..< (slices ?? texture.arrayLength) {
            copyTexture(
                texture, to: buffer, bytesPerPixel: bytesPerPixel, slice: slice, destinationOffset: slice * imageBytes
            )
        }
    }
}

extension MTLTextureDescriptor {
    public static func texture2D(
        _ format: MTLPixelFormat, _ width: Int, _ height: Int,
        mipmapped: Bool = false,
        usage: MTLTextureUsage? = nil,
        storage: MTLStorageMode? = nil,
        samples: Int = 1,
        mipmaps: Int = 0,
        arrayLength: Int = 0
    ) -> MTLTextureDescriptor {
        let d = texture2DDescriptor(pixelFormat: format, width: width, height: height, mipmapped: mipmapped)
        if let usage { d.usage = usage }
        if let storage { d.storageMode = storage }
        if samples > 1 {
            d.sampleCount = samples
            d.textureType = arrayLength > 0 ? .type2DMultisampleArray : .type2DMultisample
        } else if arrayLength > 0 {
            d.textureType = .type2DArray
        }
        if arrayLength > 0 { d.arrayLength = arrayLength }
        if mipmaps > 0 { d.mipmapLevelCount = mipmaps }
        return d
    }
}

extension MTLDevice {
    public func makeTexture2D(
        _ format: MTLPixelFormat, _ width: Int, _ height: Int,
        usage: MTLTextureUsage = [.renderTarget, .shaderRead],
        storage: MTLStorageMode = .private,
        samples: Int = 1,
        mipmaps: Int = 1,
        arrayLength: Int = 1,
        configure: (MTLTextureDescriptor) -> Void = { _ in }
    ) -> MTLTexture? {
        let descriptor = MTLTextureDescriptor.texture2D(
            format, width, height, usage: usage, storage: storage, samples: samples,
            mipmaps: mipmaps, arrayLength: arrayLength > 1 ? arrayLength : 0
        )
        configure(descriptor)
        return makeTexture(descriptor: descriptor)
    }
}
