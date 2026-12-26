import Darwin
import Foundation
import HWTestCommon
import HWTestCore
import HWTestGPU
import HWTestKit
import HWTestShared
import IOSurface
import Metal
import QuartzCore
import UIKit

@MainActor
private final class CdeStageRun: NSObject {
    let layer = CAMetalLayer()
    private let gpu: GPU
    private let solid: MTLRenderPipelineState
    private let pattern: MTLRenderPipelineState
    private let done: Waiter<Bool>
    private var link: CADisplayLink?
    private(set) var presented = 0
    private let targetFrames: Int

    init(
        gpu: GPU, solid: MTLRenderPipelineState, pattern: MTLRenderPipelineState,
        targetFrames: Int, done: Waiter<Bool>
    ) {
        self.gpu = gpu
        self.solid = solid
        self.pattern = pattern
        self.targetFrames = targetFrames
        self.done = done
        layer.device = gpu.device
        layer.pixelFormat = .bgra8Unorm
        layer.framebufferOnly = true
        layer.isOpaque = true
    }

    func start() {
        let link = CADisplayLink(target: self, selector: #selector(tick))
        link.preferredFrameRateRange = CAFrameRateRange(minimum: 60, maximum: 60, preferred: 60)
        link.add(to: .main, forMode: .common)
        self.link = link
    }

    func drawOne() {
        guard let drawable = layer.nextDrawable(), let commands = gpu.queue.makeCommandBuffer() else { return }
        DisplayCdeTest.encodePattern(
            commands, target: drawable.texture, solid: solid, pattern: pattern
        )
        commands.present(drawable)
        commands.commit()
        presented += 1
    }

    @objc private func tick(_ link: CADisplayLink) {
        drawOne()
        if presented >= targetFrames {
            link.invalidate()
            self.link = nil
            done.resume(true)
        }
    }
}

/// Renders a 720x1280 BGRA8 compressed 0xdb IOSurface mixing ZBC clear, flat compressible and high-entropy
/// uncompressed regions, verifies CRC/pixel match against an uncompressed pitch reference, then presents
/// full-screen on Window A and checks ScanoutReadback and DC_WINBUF_CDE_PM_COUNTER telemetry when available.
struct DisplayCdeTest: HWTest {
    let id = "display.cde"
    let name = "Window A compressed 0xdb scanout via Display CDE"
    let subsystem = Subsystem.display

    static let width = 720
    static let height = 1280
    static let rowBytes = 3072
    static let solidColor = SIMD4<Float>(51.0 / 255.0, 153.0 / 255.0, 204.0 / 255.0, 1.0)
    static let midBand: [SIMD4<Float>] = [
        SIMD4(-1, -1.0 / 3.0, 0, 1), SIMD4(1, -1.0 / 3.0, 0, 1),
        SIMD4(-1, 1.0 / 3.0, 0, 1), SIMD4(1, 1.0 / 3.0, 0, 1),
    ]
    static let bottomBand: [SIMD4<Float>] = [
        SIMD4(-1, -1, 0, 1), SIMD4(1, -1, 0, 1),
        SIMD4(-1, -1.0 / 3.0, 0, 1), SIMD4(1, -1.0 / 3.0, 0, 1),
    ]

    func run(_ context: TestContext) async throws -> Outcome {
        try await FacadeRun.judged { gpu, metrics in
            let solid = try gpu.render(fragment: "solid_fragment", format: .bgra8Unorm)
            let pattern = try gpu.render(fragment: "comp_pattern_fragment", format: .bgra8Unorm)

            let referenceSurface = try GPU.makeBGRA8Surface(
                width: Self.width, height: Self.height, rowBytes: Self.rowBytes
            )
            let compressedSurface = try GPU.makeBGRA8Surface(
                width: Self.width, height: Self.height, rowBytes: Self.rowBytes
            )
            let connection = GPUConnection()
            // Ask non-writing layout first on the reference surface so the kernel locks it to pitch (kind 0).
            if let connection {
                _ = connection.surfaceLayout(referenceSurface)
            }
            let referenceTex = try Self.wrapSurface(gpu, referenceSurface)
            let compressedTex = try Self.wrapSurface(gpu, compressedSurface)

            try await gpu.run { commands in
                Self.encodePattern(commands, target: referenceTex, solid: solid, pattern: pattern)
                Self.encodePattern(commands, target: compressedTex, solid: solid, pattern: pattern)
            }

            let (layout, kind) = connection.map { Self.surfaceLayoutAndKind($0, compressedSurface) } ?? (0, 0)
            metrics.set("surface_layout", Int(layout))
            metrics.set("surface_kind", String(format: "0x%02x", kind))

            let refBytes = Self.readBGRA(referenceSurface)
            let compBytes = Self.readBGRA(compressedSurface)
            let refCrc = Self.crc32(refBytes)
            let compCrc = Self.crc32(compBytes)
            let mismatches = Self.countPixelMismatches(refBytes, compBytes)
            metrics.set("ref_crc", String(format: "0x%08x", refCrc))
            metrics.set("comp_crc", String(format: "0x%08x", compCrc))
            metrics.set("offscreen_mismatches", mismatches)

            let flipsBefore = KernelSysctl.integer("kern.switch_display_cde_flips", as: UInt32.self)
            let pmBefore = KernelSysctl.integer("kern.switch_display_cde_pm", as: UInt32.self)

            let done = Waiter<Bool>()
            let run = await context.onStage(fullScreen: true) { stage -> CdeStageRun in
                let stageRun = CdeStageRun(
                    gpu: gpu, solid: solid, pattern: pattern, targetFrames: 45, done: done
                )
                let scale = UIScreen.main.scale
                stageRun.layer.frame = stage.bounds
                stageRun.layer.contentsScale = scale
                stageRun.layer.drawableSize = CGSize(
                    width: (stage.bounds.width * scale).rounded(),
                    height: (stage.bounds.height * scale).rounded()
                )
                stage.layer.addSublayer(stageRun.layer)
                return stageRun
            }

            let readback = await ScanoutReadback.capture {
                run.drawOne()
            }
            await MainActor.run { run.start() }
            _ = await done.wait(timeout: 10)
            try? await Task.sleep(nanoseconds: 100_000_000)

            let flipsAfter = KernelSysctl.integer("kern.switch_display_cde_flips", as: UInt32.self)
            let pmAfter = KernelSysctl.integer("kern.switch_display_cde_pm", as: UInt32.self)
            let presented = await MainActor.run { run.presented }
            metrics.set("presented", presented)

            var checks: [(String, Bool)] = [
                ("compressed IOSurface matches uncompressed reference (mismatches = 0)", mismatches == 0),
                ("compressed IOSurface CRC matches reference", compCrc == refCrc),
                ("full-screen CDE frames presented", presented >= 30),
            ]
            if connection != nil {
                checks.append(("720x1280 IOSurface is block-linear", layout == 1))
            }

            switch readback {
            case .frame(let frame):
                metrics.set("readback", "ok")
                metrics.set("readback_direct", frame.direct)
                metrics.set("readback_copy_rows", frame.copyRows)
                checks.append(("scanout matches framebuffer (copyRows = 0)", frame.copyRows == 0))
                if frame.scanout.width == Self.width && frame.scanout.height == Self.height {
                    let probeMismatch = Self.verifySampleBands(scanout: frame.scanout, refBGRA: refBytes)
                    metrics.set("scanout_probe_mismatches", probeMismatch)
                    checks.append(("scanout ZBC/solid/noise bands match reference", probeMismatch == 0))
                }
            case .unavailable(let reason):
                metrics.set("readback", reason)
            }

            if case .value(let f0) = flipsBefore, case .value(let f1) = flipsAfter {
                let dFlips = Int(f1 &- f0)
                metrics.set("d_cde_flips", dFlips)
                if kind == 0xdb {
                    checks.append(("Window A scanned out with CDE enabled (d_cde_flips > 0)", dFlips > 0))
                }
            } else {
                metrics.set("cde_flips", KernelSysctl.code(flipsBefore.error))
            }

            if case .value(let p0) = pmBefore, case .value(let p1) = pmAfter {
                let dPm = Int(p1 &- p0)
                metrics.set("d_cde_pm", dPm)
                if kind == 0xdb {
                    checks.append(("DC_WINBUF_CDE_PM_COUNTER advanced (d_cde_pm > 0)", dPm > 0))
                }
            } else {
                metrics.set("cde_pm", KernelSysctl.code(pmBefore.error))
            }

            withExtendedLifetime((referenceTex, compressedTex)) {}
            return checks
        }
    }

    static func encodePattern(
        _ commands: MTLCommandBuffer, target: MTLTexture,
        solid: MTLRenderPipelineState, pattern: MTLRenderPipelineState
    ) {
        let pass = GPU.pass(target, load: .clear, store: .store, clear: GPU.black)
        guard let encoder = commands.makeRenderCommandEncoder(descriptor: pass) else { return }
        var color = solidColor
        encoder.setRenderPipelineState(solid)
        encoder.setFragmentBytes(&color, length: MemoryLayout<SIMD4<Float>>.size, index: 0)
        GPU.drawQuad(encoder, corners: midBand)
        GPU.drawQuad(encoder, pipeline: pattern, corners: bottomBand)
        encoder.endEncoding()
    }

    private static func wrapSurface(_ gpu: GPU, _ surface: IOSurface) throws -> MTLTexture {
        let descriptor = MTLTextureDescriptor.texture2D(
            .bgra8Unorm, width, height, usage: [.renderTarget, .shaderRead], storage: .shared
        )
        guard let texture = gpu.device.makeTexture(
            descriptor: descriptor, iosurface: unsafeBitCast(surface, to: IOSurfaceRef.self), plane: 0
        ) else {
            throw TestFailure("makeTexture(iosurface:) returned nil")
        }
        return texture
    }

    private static func surfaceLayoutAndKind(_ connection: GPUConnection, _ surface: IOSurface) -> (UInt32, UInt32) {
        let page = Int(getpagesize())
        let address = UInt64(UInt(bitPattern: surface.baseAddress))
        let bytes = UInt64((surface.allocationSize + page - 1) / page * page)
        let id = IOSurfaceGetID(unsafeBitCast(surface, to: IOSurfaceRef.self))
        let split: (UInt64) -> [UInt32] = { [UInt32(truncatingIfNeeded: $0), UInt32($0 >> 32)] }
        let (imported, reply) = connection.call(
            GPUConnection.boImportMethod,
            GPUConnection.words(split(address) + split(bytes) + [id, GPUConnection.importGpuReads]),
            outputSize: 16
        )
        guard imported == KERN_SUCCESS else { return (0, 0) }
        let handle = GPUConnection.uint64(reply, 0)
        defer { _ = connection.call(GPUConnection.boFreeMethod, GPUConnection.words(split(handle)), outputSize: 0) }
        let shape = [surface.width, surface.height, surface.bytesPerElement, surface.bytesPerRow].map { UInt32($0) }
        let (asked, info) = connection.call(
            GPUConnection.surfaceLayoutInfoMethod,
            GPUConnection.words(split(handle) + shape + [0, 0]),
            outputSize: 48
        )
        guard asked == KERN_SUCCESS else { return (0, 0) }
        return (GPUConnection.uint32(info, 0), GPUConnection.uint32(info, 28))
    }

    private static func readBGRA(_ surface: IOSurface) -> [UInt8] {
        surface.lock(options: .readOnly, seed: nil)
        defer { surface.unlock(options: .readOnly, seed: nil) }
        let src = surface.baseAddress.assumingMemoryBound(to: UInt8.self)
        var out = [UInt8](repeating: 0, count: width * height * 4)
        for y in 0 ..< height {
            out.withUnsafeMutableBytes { dst in
                (dst.baseAddress! + y * width * 4).copyMemory(from: src + y * rowBytes, byteCount: width * 4)
            }
        }
        return out
    }

    private static func countPixelMismatches(_ a: [UInt8], _ b: [UInt8]) -> Int {
        var diff = 0
        for i in stride(from: 0, to: min(a.count, b.count), by: 4) {
            if a[i] != b[i] || a[i + 1] != b[i + 1] || a[i + 2] != b[i + 2] || a[i + 3] != b[i + 3] {
                diff += 1
            }
        }
        return diff
    }

    private static func verifySampleBands(scanout: Raster, refBGRA: [UInt8]) -> Int {
        let probes = [
            (180, 200), (540, 200),
            (180, 640), (540, 640),
            (180, 1000), (540, 1000),
        ]
        var mismatches = 0
        for (x, y) in probes {
            let p = scanout.pixel(x, y)
            let gotR = Int((p[0] * 255).rounded())
            let gotG = Int((p[1] * 255).rounded())
            let gotB = Int((p[2] * 255).rounded())
            let off = (y * width + x) * 4
            let refB = Int(refBGRA[off])
            let refG = Int(refBGRA[off + 1])
            let refR = Int(refBGRA[off + 2])
            if abs(gotR - refR) > 2 || abs(gotG - refG) > 2 || abs(gotB - refB) > 2 {
                mismatches += 1
            }
        }
        return mismatches
    }

    private static func crc32(_ bytes: [UInt8]) -> UInt32 {
        var crc: UInt32 = 0xffff_ffff
        for b in bytes {
            crc ^= UInt32(b)
            for _ in 0 ..< 8 {
                crc = (crc & 1) != 0 ? (crc >> 1) ^ 0xedb8_8320 : (crc >> 1)
            }
        }
        return ~crc
    }
}
