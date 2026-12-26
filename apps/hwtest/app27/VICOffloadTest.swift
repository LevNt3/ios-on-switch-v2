import Accelerate
import CoreGraphics
import Darwin
import Foundation
import HWTestCore
import HWTestKit

/// Verifies the 24B119 VIC offload splices (vImageScale, vImagePermuteChannels, vImageRotate90 and CoreGraphics
/// CGBlt_fillBytes/CGBlt_copyBytes) using 256-byte-aligned buffers above VIC offload thresholds.
struct VICOffloadTest: HWTest {
    let id = "images.vic_offload"
    let name = "VIC offload accuracy for vImage scale, permute, rotate and CoreGraphics blit"
    let subsystem = Subsystem.images
    var timeout: TimeInterval { 30 }

    func run(_ context: TestContext) async throws -> Outcome {
        var metrics = Metrics()
        var checks: [(String, Bool)] = []
        checks.append(runScale(metrics: &metrics))
        checks.append(runPermute(metrics: &metrics))
        checks.append(runRotate90(metrics: &metrics))
        checks.append(runCoreGraphicsBlit(metrics: &metrics))
        return .judged(checks, metrics)
    }

    private func runScale(metrics: inout Metrics) -> (String, Bool) {
        let srcSide = 512
        let dstSide = 256
        guard let srcMem = AlignedBuffer(byteCount: srcSide * srcSide * 4),
              let dstMem = AlignedBuffer(byteCount: dstSide * dstSide * 4)
        else { return ("vImageScale alloc", false) }
        defer {
            srcMem.deallocate()
            dstMem.deallocate()
        }

        let srcPx = srcMem.pointer.bindMemory(to: UInt8.self, capacity: srcMem.byteCount)
        for y in 0 ..< srcSide {
            for x in 0 ..< srcSide {
                let off = (y * srcSide + x) * 4
                srcPx[off] = 255
                srcPx[off + 1] = UInt8(x / 2)
                srcPx[off + 2] = UInt8(y / 2)
                srcPx[off + 3] = UInt8((x + y) / 4)
            }
        }

        var srcBuf = srcMem.vImageBuffer(side: srcSide)
        var dstBuf = dstMem.vImageBuffer(side: dstSide)
        let err = vImageScale_ARGB8888(&srcBuf, &dstBuf, nil, vImage_Flags(kvImageEdgeExtend))
        let dstPx = dstMem.pointer.bindMemory(to: UInt8.self, capacity: dstMem.byteCount)

        var maxDiff = 0
        for y in 4 ..< (dstSide - 4) {
            for x in 4 ..< (dstSide - 4) {
                let off = (y * dstSide + x) * 4
                maxDiff = max(maxDiff, abs(Int(dstPx[off]) - 255))
                maxDiff = max(maxDiff, abs(Int(dstPx[off + 1]) - x))
                maxDiff = max(maxDiff, abs(Int(dstPx[off + 2]) - y))
                maxDiff = max(maxDiff, abs(Int(dstPx[off + 3]) - ((x + y) / 2)))
            }
        }
        metrics.set("scale_err", Int(err))
        metrics.set("scale_diff", maxDiff)
        return ("vImageScale 512->256 (err=\(err) diff=\(maxDiff))", err == kvImageNoError && maxDiff <= 3)
    }

    private func runPermute(metrics: inout Metrics) -> (String, Bool) {
        let side = 512
        guard let srcMem = AlignedBuffer(byteCount: side * side * 4),
              let dstMem = AlignedBuffer(byteCount: side * side * 4)
        else { return ("vImagePermute alloc", false) }
        defer {
            srcMem.deallocate()
            dstMem.deallocate()
        }

        let srcPx = srcMem.pointer.bindMemory(to: UInt8.self, capacity: srcMem.byteCount)
        for i in 0 ..< (side * side) {
            let off = i * 4
            srcPx[off] = UInt8((i * 3) & 0xFF)
            srcPx[off + 1] = UInt8((i * 5 + 17) & 0xFF)
            srcPx[off + 2] = UInt8((i * 7 + 41) & 0xFF)
            srcPx[off + 3] = 0xFF
        }

        var srcBuf = srcMem.vImageBuffer(side: side)
        var dstBuf = dstMem.vImageBuffer(side: side)
        let map: [UInt8] = [2, 1, 0, 3]
        let err = vImagePermuteChannels_ARGB8888(&srcBuf, &dstBuf, map, vImage_Flags(kvImageNoFlags))

        let dstPx = dstMem.pointer.bindMemory(to: UInt8.self, capacity: dstMem.byteCount)
        var mismatches = 0
        for i in 0 ..< (side * side) {
            let off = i * 4
            let match = dstPx[off] == srcPx[off + 2] && dstPx[off + 1] == srcPx[off + 1] &&
                dstPx[off + 2] == srcPx[off] && dstPx[off + 3] == srcPx[off + 3]
            if !match { mismatches += 1 }
        }
        metrics.set("permute_err", Int(err))
        metrics.set("permute_bad", mismatches)
        return ("vImagePermute 512x512 (err=\(err) bad=\(mismatches))", err == kvImageNoError && mismatches == 0)
    }

    private func runRotate90(metrics: inout Metrics) -> (String, Bool) {
        let side = 512
        let bytes = side * side * 4
        guard let srcMem = AlignedBuffer(byteCount: bytes),
              let rotMem = AlignedBuffer(byteCount: bytes),
              let backMem = AlignedBuffer(byteCount: bytes),
              let r180Mem = AlignedBuffer(byteCount: bytes)
        else { return ("vImageRotate90 alloc", false) }
        defer {
            srcMem.deallocate()
            rotMem.deallocate()
            backMem.deallocate()
            r180Mem.deallocate()
        }

        let srcPx = srcMem.pointer.bindMemory(to: UInt32.self, capacity: side * side)
        for y in 0 ..< side {
            for x in 0 ..< side {
                let px: UInt32 = 0xFF00_0000 | UInt32((x & 0xFF) << 16)
                    | UInt32((y & 0xFF) << 8) | UInt32((x ^ y) & 0xFF)
                srcPx[y * side + x] = px
            }
        }

        var srcBuf = srcMem.vImageBuffer(side: side)
        var rotBuf = rotMem.vImageBuffer(side: side)
        var backBuf = backMem.vImageBuffer(side: side)
        var r180Buf = r180Mem.vImageBuffer(side: side)
        var bg: [UInt8] = [0xFF, 0, 0, 0]
        let e1 = vImageRotate90_ARGB8888(
            &srcBuf, &rotBuf, UInt8(kRotate90DegreesCounterClockwise), &bg, vImage_Flags(kvImageNoFlags)
        )
        let e2 = vImageRotate90_ARGB8888(
            &rotBuf, &backBuf, UInt8(kRotate90DegreesClockwise), &bg, vImage_Flags(kvImageNoFlags)
        )
        let e3 = vImageRotate90_ARGB8888(
            &srcBuf, &r180Buf, UInt8(kRotate180DegreesClockwise), &bg, vImage_Flags(kvImageNoFlags)
        )

        let rotChanged = memcmp(srcMem.pointer, rotMem.pointer, bytes) != 0
        let roundTrip = memcmp(srcMem.pointer, backMem.pointer, bytes) == 0
        let r180Px = r180Mem.pointer.bindMemory(to: UInt32.self, capacity: side * side)
        var bad180 = 0
        for y in 0 ..< side {
            for x in 0 ..< side where r180Px[y * side + x] != srcPx[(side - 1 - y) * side + (side - 1 - x)] {
                bad180 += 1
            }
        }
        metrics.set("rotate_bad180", bad180)
        let ok = e1 == kvImageNoError && e2 == kvImageNoError && e3 == kvImageNoError &&
            rotChanged && roundTrip && bad180 == 0
        return ("vImageRotate90 512x512 (bad180=\(bad180) rt=\(roundTrip))", ok)
    }

    private func runCoreGraphicsBlit(metrics: inout Metrics) -> (String, Bool) {
        let side = 512
        let bytes = side * side * 4
        guard let srcMem = AlignedBuffer(byteCount: bytes),
              let dstMem = AlignedBuffer(byteCount: bytes)
        else { return ("CGContext alloc", false) }
        defer {
            srcMem.deallocate()
            dstMem.deallocate()
        }

        let srcPx = srcMem.pointer.bindMemory(to: UInt8.self, capacity: bytes)
        for y in 0 ..< side {
            for x in 0 ..< side {
                let off = (y * side + x) * 4
                srcPx[off] = UInt8((x + y) & 0xFF)
                srcPx[off + 1] = UInt8((x * 3) & 0xFF)
                srcPx[off + 2] = UInt8((y * 5) & 0xFF)
                srcPx[off + 3] = 0xFF
            }
        }

        guard let srcCtx = Self.makeBGRA32Context(srcMem, side: side),
              let dstCtx = Self.makeBGRA32Context(dstMem, side: side),
              let image = srcCtx.makeImage()
        else { return ("CGContext creation", false) }

        let rect = CGRect(x: 0, y: 0, width: side, height: side)
        dstCtx.setFillColor(red: 0.0, green: 0.5, blue: 1.0, alpha: 1.0)
        dstCtx.fill(rect)
        let dstPx = dstMem.pointer.bindMemory(to: UInt8.self, capacity: bytes)
        let fillOk = dstPx[0] == 255 && abs(Int(dstPx[1]) - 128) <= 1 && dstPx[2] == 0 && dstPx[3] == 255

        dstCtx.setBlendMode(.copy)
        dstCtx.draw(image, in: rect)
        let copyExact = memcmp(srcMem.pointer, dstMem.pointer, bytes) == 0
        metrics.set("cg_fill_ok", fillOk)
        metrics.set("cg_copy_exact", copyExact)
        return ("CGContext fill+draw 512x512 (fill=\(fillOk) copy=\(copyExact))", fillOk && copyExact)
    }

    private static func makeBGRA32Context(_ buf: AlignedBuffer, side: Int) -> CGContext? {
        let info = CGImageAlphaInfo.premultipliedFirst.rawValue | CGBitmapInfo.byteOrder32Little.rawValue
        return CGContext(
            data: buf.pointer, width: side, height: side, bitsPerComponent: 8,
            bytesPerRow: side * 4, space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: info
        )
    }
}
