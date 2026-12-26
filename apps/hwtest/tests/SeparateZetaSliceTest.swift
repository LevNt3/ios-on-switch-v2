import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import Metal

/// A Depth32Float array and a Stencil8 array of three slices as one pass's attachments, each from a slice of its own (a pair
/// from a slice past 0 was pass.ds, m2v's). Three passes clear depth slice s to 0.1 x (s + 1) and stencil slice s to s + 1;
/// a fourth loads depth slice 1 beside stencil slice 2, draws z 0.5 with stencil 0x5A replaced over the left half and stores
/// both. Read back: depth slice 1 is 0.5 on the left and 0.2 on the right, stencil slice 2 0x5A on the left and 3 on the
/// right, every other slice its clear; every pass on the driver.
struct SeparateZetaSliceTest: HWTest {
    let id = "gpu.gm20b.separate_zeta_slice"
    let name = "Depth32Float and Stencil8 array slices past 0 as one pass's attachments, on the driver"
    let subsystem = Subsystem.metal
    var timeout: TimeInterval { 60 }

    func run(_ context: TestContext) async throws -> Outcome {
        let gpu = try FacadeRun.device()
        let n = 16, slices = 3
        let depth = try gpu.texture(.depth32Float, n, n, usage: [.renderTarget], arrayLength: slices)
        let stencil = try gpu.texture(.stencil8, n, n, usage: [.renderTarget], arrayLength: slices)
        let colour = try gpu.texture(.rgba8Unorm, n, n)
        let state = try gpu.render(
            fragment: "solid_fragment", format: .rgba8Unorm, depth: .depth32Float, stencil: .stencil8
        )
        let write = try gpu.stencilState(compare: .always, pass: .replace, depthCompare: .always, depthWrite: true)
        func pass(depthSlice: Int, stencilSlice: Int, clear: Bool) -> MTLRenderPassDescriptor {
            let p = GPU.pass(
                colour, depth: depth, depthLoad: clear ? .clear : .load, clearDepth: 0.1 * Double(depthSlice + 1),
                stencil: stencil, stencilLoad: clear ? .clear : .load, clearStencil: UInt32(stencilSlice + 1)
            )
            p.depthAttachment.slice = depthSlice
            p.stencilAttachment.slice = stencilSlice
            return p
        }
        var paths: [String] = []
        for s in 0 ..< slices {
            paths.append(
                try await gpu.run { commands in
                    commands.makeRenderCommandEncoder(
                        descriptor: pass(depthSlice: s, stencilSlice: s, clear: true)
                    )!.endEncoding()
                }.path
            )
        }
        let depths = try gpu.buffer(slices * n * n * 4), stencils = try gpu.buffer(slices * n * n)
        paths.append(
            try await gpu.run { commands in
                let e = commands.makeRenderCommandEncoder(
                    descriptor: pass(depthSlice: 1, stencilSlice: 2, clear: false)
                )!
                e.setRenderPipelineState(state)
                e.setDepthStencilState(write)
                e.setStencilReferenceValue(0x5A)
                GPU.draw(e, corners: GPU.quad(x0: -1, y0: -1, x1: 0, y1: 1, z: 0.5), color: [1, 0, 0, 1])
                e.endEncoding()
                let b = commands.makeBlitCommandEncoder()!
                b.copySlices(depth, to: depths, bytesPerPixel: 4, slices: slices)
                b.copySlices(stencil, to: stencils, bytesPerPixel: 1, slices: slices)
                b.endEncoding()
            }.path
        )
        let z = depths.contents().bindMemory(to: Float.self, capacity: slices * n * n)
        let st = stencils.contents().bindMemory(to: UInt8.self, capacity: slices * n * n)
        var depthWrong = [0, 0, 0], stencilWrong = [0, 0, 0]
        for s in 0 ..< slices {
            for y in 0 ..< n {
                for x in 0 ..< n {
                    let i = s * n * n + y * n + x, left = x < n / 2
                    let wantDepth = s == 1 && left ? Float(0.5) : Float(0.1 * Double(s + 1))
                    let wantStencil = s == 2 && left ? UInt8(0x5A) : UInt8(s + 1)
                    depthWrong[s] += z[i] == wantDepth ? 0 : 1
                    stencilWrong[s] += st[i] == wantStencil ? 0 : 1
                }
            }
        }
        var metrics = Metrics()
        metrics.set("paths", paths.joined(separator: ","))
        metrics.set("depth_wrong", depthWrong.map(String.init).joined(separator: "/"))
        metrics.set("stencil_wrong", stencilWrong.map(String.init).joined(separator: "/"))
        metrics.set("slice1_depth", String(format: "%.3f/%.3f", z[n * n + 2], z[n * n + n - 2]))
        metrics.set("slice2_stencil", String(format: "%02x/%02x", st[2 * n * n + 2], st[2 * n * n + n - 2]))
        var failures: [String] = []
        if paths.contains(where: { $0 != "gm20b" }) { failures.append("a pass went off the driver") }
        if depthWrong.reduce(0, +) != 0 { failures.append("depth texels wrong by slice \(depthWrong)") }
        if stencilWrong.reduce(0, +) != 0 { failures.append("stencil texels wrong by slice \(stencilWrong)") }
        try await mipArms(gpu, metrics: &metrics, failures: &failures)
        return failures.isEmpty ? .pass(metrics, proof: gpu.proof) : .fail(
            failures.joined(separator: "; "),
            metrics
        )
    }

    private func mipArms(_ gpu: GPU, metrics: inout Metrics, failures: inout [String]) async throws {
        let test = try gpu.stencilState(compare: .equal, pass: .keep, depthCompare: .less, depthWrite: false)
        let formats: [MTLPixelFormat] = [.depth32Float, .depth16Unorm]
        for format in formats {
            for viewed in [false, true] {
                let label = "mip_\(format == .depth16Unorm ? "d16" : "d32")_\(viewed ? "view" : "direct")"
                let depthSlices = format == .depth16Unorm && !viewed ? 1 : 4
                let depth = try gpu.texture(format, 100, 60, mipmaps: 4, arrayLength: depthSlices)
                let stencil = try gpu.texture(.stencil8, 200, 120, mipmaps: 5, arrayLength: 4)
                func word(_ t: MTLTexture, _ level: Int, _ slice: Int) -> [UInt8] {
                    if t.pixelFormat == .stencil8 { return [UInt8(16 + 4 * level + slice)] }
                    if t.pixelFormat == .depth16Unorm {
                        return withUnsafeBytes(of: UInt16(0x5000 + 0x100 * level + slice)) { Array($0) }
                    }
                    return withUnsafeBytes(of: Float(16 + 2 * level + slice) / 32) { Array($0) }
                }
                for t in [depth, stencil] {
                    for level in 0 ..< t.mipmapLevelCount {
                        for slice in 0 ..< t.arrayLength {
                            let w = t.width >> level, h = t.height >> level
                            let code = word(t, level, slice)
                            try await gpu.upload(
                                Array(repeating: code, count: w * h).flatMap { $0 }, to: t,
                                bytesPerRow: w * code.count, level: level, slice: slice
                            )
                        }
                    }
                }
                var d: MTLTexture = depth, s: MTLTexture = stencil
                if viewed {
                    let d16 = format == .depth16Unorm
                    guard
                        let dv = depth.makeTextureView(
                            pixelFormat: format, textureType: d16 ? .type2D : .type2DArray,
                            levels: 1 ..< 4, slices: d16 ? 2 ..< 3 : 1 ..< 4
                        ),
                        let sv = stencil.makeTextureView(
                            pixelFormat: .stencil8, textureType: .type2DArray, levels: 1 ..< 5, slices: 1 ..< 4
                        )
                    else { throw TestFailure("no \(label) selected views") }
                    d = dv
                    s = sv
                }
                let depthLevel = viewed ? 2 : 1, stencilLevel = viewed ? 3 : 2
                let depthSlice = viewed ? 2 : (depthSlices == 1 ? 0 : 1), stencilSlice = 2
                let w = depth.width >> depthLevel, h = depth.height >> depthLevel
                let colour = try gpu.texture(.rgba8Unorm, w, h)
                let state = try gpu.render(
                    fragment: "solid_fragment", format: .rgba8Unorm, depth: format, stencil: .stencil8
                )
                var paths: [String] = []
                for load in [false, true] {
                    paths.append(
                        try await gpu.run { commands in
                            let p = GPU.pass(
                                colour, clear: GPU.black, depth: d, depthLoad: load ? .load : .clear, clearDepth: 0.25,
                                stencil: s, stencilLoad: load ? .load : .clear, clearStencil: 0x5a
                            )
                            p.depthAttachment.level = 1
                            p.depthAttachment.slice = viewed ? (format == .depth16Unorm ? 0 : 1) : depthSlice
                            p.stencilAttachment.level = 2
                            p.stencilAttachment.slice = viewed ? 1 : stencilSlice
                            let e = commands.makeRenderCommandEncoder(descriptor: p)!
                            if load {
                                e.setRenderPipelineState(state)
                                e.setDepthStencilState(test)
                                e.setStencilReferenceValue(0x5a)
                                for (z, rgba) in [
                                    (Float(0.2), SIMD4<Float>(1, 0, 0, 1)),
                                    (Float(0.75), SIMD4<Float>(0, 1, 0, 1)),
                                ] {
                                    GPU.draw(e, corners: GPU.quad(x0: -1, y0: -1, x1: 1, y1: 1, z: z), color: rgba)
                                }
                            }
                            e.endEncoding()
                        }.path
                    )
                }
                var wrong = 0, neighbors = 0
                for t in [depth, stencil] {
                    for level in 0 ..< t.mipmapLevelCount {
                        for slice in 0 ..< t.arrayLength {
                            let selected =
                                t === depth
                                    ? level == depthLevel && slice == depthSlice
                                    : level == stencilLevel && slice == stencilSlice
                            let code =
                                selected
                                    ? (t === stencil
                                        ? [UInt8(0x5a)]
                                        : format == .depth16Unorm ? [0xff, 0x3f] : [0, 0, 0x80, 0x3e])
                                    : word(t, level, slice)
                            let got = try await gpu.read(t, bytesPerPixel: code.count, level: level, slice: slice)
                            let want = Array(repeating: code, count: (t.width >> level) * (t.height >> level)).flatMap {
                                $0
                            }
                            let off = zip(got, want).filter { $0 != $1 }.count + abs(got.count - want.count)
                            wrong += off
                            if !selected { neighbors += off }
                        }
                    }
                }
                let pixels = try await gpu.read(colour, bytesPerPixel: 4)
                let colourWrong =
                    pixels.enumerated().filter { $0.element != [UInt8(255), 0, 0, 255][$0.offset % 4] }.count
                        + abs(pixels.count - w * h * 4)
                metrics.set("\(label)_completed", paths.count)
                metrics.set("\(label)_raw", paths.allSatisfy { $0 == "gm20b" } ? 1 : 0)
                metrics.set("\(label)_wrong", wrong)
                metrics.set("\(label)_neighbors_wrong", neighbors)
                metrics.set("\(label)_colour_wrong", colourWrong)
                if paths.contains(where: { $0 != "gm20b" }) || wrong != 0 || colourWrong != 0 {
                    failures.append(
                        "\(label): bytes \(wrong), neighbors \(neighbors), colour \(colourWrong), paths \(paths)"
                    )
                }
            }
        }
    }
}
