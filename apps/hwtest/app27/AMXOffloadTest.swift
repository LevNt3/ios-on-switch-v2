import Accelerate
import Darwin
import Foundation
import HWTestCore
import HWTestKit

private struct AmxCounters {
    let gpuDispatches: UInt64
    let cpuFallbacks: UInt64
    let zeroCopyBinds: UInt64
    let stagingBinds: UInt64

    static func delta(_ after: AmxCounters, _ before: AmxCounters) -> AmxCounters {
        AmxCounters(
            gpuDispatches: after.gpuDispatches &- before.gpuDispatches,
            cpuFallbacks: after.cpuFallbacks &- before.cpuFallbacks,
            zeroCopyBinds: after.zeroCopyBinds &- before.zeroCopyBinds,
            stagingBinds: after.stagingBinds &- before.stagingBinds
        )
    }
}

private struct AmxLibrary {
    typealias GpuAvailableFn = @convention(c) () -> Bool
    typealias GetStatsFn = @convention(c) (UnsafeMutablePointer<UInt64>?) -> Void

    let handle: UnsafeMutableRawPointer
    let gpuAvailable: GpuAvailableFn
    let getStats: GetStatsFn

    static func open() -> AmxLibrary? {
        guard let handle = dlopen("/usr/lib/Switch/libSwitchAMX.dylib", RTLD_NOW | RTLD_LOCAL),
              let availSym = dlsym(handle, "switch_amx_gpu_available"),
              let statsSym = dlsym(handle, "switch_amx_get_stats")
        else { return nil }
        return AmxLibrary(
            handle: handle,
            gpuAvailable: unsafeBitCast(availSym, to: GpuAvailableFn.self),
            getStats: unsafeBitCast(statsSym, to: GetStatsFn.self)
        )
    }

    func stats() -> AmxCounters {
        var raw = [UInt64](repeating: 0, count: 4)
        raw.withUnsafeMutableBufferPointer { getStats($0.baseAddress) }
        return AmxCounters(
            gpuDispatches: raw[0],
            cpuFallbacks: raw[1],
            zeroCopyBinds: raw[2],
            stagingBinds: raw[3]
        )
    }
}

struct AlignedBuffer {
    let pointer: UnsafeMutableRawPointer
    let byteCount: Int

    init?(byteCount: Int, alignment: Int = 4096) {
        var raw: UnsafeMutableRawPointer?
        guard posix_memalign(&raw, alignment, byteCount) == 0, let ptr = raw else { return nil }
        memset(ptr, 0, byteCount)
        self.pointer = ptr
        self.byteCount = byteCount
    }

    func vImageBuffer(side: Int) -> vImage_Buffer {
        vImage_Buffer(data: pointer, height: vImagePixelCount(side), width: vImagePixelCount(side), rowBytes: side * 4)
    }

    func deallocate() {
        free(pointer)
    }
}

private struct GemmRefInput {
    let a: UnsafePointer<Float>
    let b: UnsafePointer<Float>
    let c: UnsafePointer<Float>?
    let dim: Int
    let alpha: Double
    let beta: Double
}

/// Verifies the 24B119 AMX compute offload path end-to-end: libSwitchAMX loads, Metal compute initializes on GM20B,
/// and Accelerate BLAS/vDSP/vImage/BNNS calls dispatch to GPU with accurate results against CPU references.
struct AMXOffloadTest: HWTest {
    let id = "compute.amx_offload"
    let name = "AMX GPU compute offload via BLAS, vDSP, vImage and BNNS"
    let subsystem = Subsystem.metal
    var timeout: TimeInterval { 60 }

    private typealias CblasSgemmFn = @convention(c) (
        Int32, Int32, Int32, Int32, Int32, Int32, Float,
        UnsafePointer<Float>, Int32, UnsafePointer<Float>, Int32,
        Float, UnsafeMutablePointer<Float>, Int32
    ) -> Void

    private typealias BnnsMatMulFn = @convention(c) (
        Bool, Bool, Float, UnsafeRawPointer, UnsafeRawPointer, UnsafeRawPointer,
        UnsafeMutableRawPointer?, UnsafeRawPointer?
    ) -> Int32

    func run(_ context: TestContext) async throws -> Outcome {
        var metrics = Metrics()
        guard let amx = AmxLibrary.open() else {
            metrics.set("dylib_loaded", false)
            return .fail("failed to load /usr/lib/Switch/libSwitchAMX.dylib or resolve stats exports", metrics)
        }
        metrics.set("dylib_loaded", true)

        let ready = amx.gpuAvailable()
        metrics.set("gpu_available", ready)
        guard ready else {
            return .fail("switch_amx_gpu_available returned false", metrics)
        }

        let startStats = amx.stats()
        var checks: [(String, Bool)] = []
        checks.append(runSgemm(amx, metrics: &metrics))
        checks.append(runVdspMmul(amx, metrics: &metrics))
        checks.append(runBlur(amx, tent: false, metrics: &metrics))
        checks.append(runBlur(amx, tent: true, metrics: &metrics))
        checks.append(runBnnsMatMulF32(amx, metrics: &metrics))
        checks.append(runBnnsMatMulF16(amx, metrics: &metrics))

        let total = AmxCounters.delta(amx.stats(), startStats)
        metrics.set("gpu_dispatches", Int(total.gpuDispatches))
        metrics.set("cpu_fallbacks", Int(total.cpuFallbacks))
        metrics.set("zero_copy_binds", Int(total.zeroCopyBinds))
        metrics.set("staging_binds", Int(total.stagingBinds))
        checks.append(("all 6 AMX subtests dispatched to GPU", total.gpuDispatches >= 6))
        return .judged(checks, metrics, proof: "libSwitchAMX gpu_dispatches=\(total.gpuDispatches)")
    }

    private func resolveSymbol(_ name: String, fallbackPath: String) -> UnsafeMutableRawPointer? {
        if let sym = dlsym(UnsafeMutableRawPointer(bitPattern: -2), name) { return sym }
        guard let handle = dlopen(fallbackPath, RTLD_LAZY | RTLD_LOCAL) else { return nil }
        return dlsym(handle, name)
    }

    private func runSgemm(_ amx: AmxLibrary, metrics: inout Metrics) -> (String, Bool) {
        let blasPath = "/System/Library/Frameworks/Accelerate.framework/Frameworks/vecLib.framework/libBLAS.dylib"
        guard let sym = resolveSymbol("cblas_sgemm", fallbackPath: blasPath) else {
            return ("resolve cblas_sgemm", false)
        }
        let sgemm = unsafeBitCast(sym, to: CblasSgemmFn.self)
        let n = 128
        let page = Int(vm_page_size)
        let bytes = n * n * MemoryLayout<Float>.size
        guard let bufA = AlignedBuffer(byteCount: bytes, alignment: page),
              let bufB = AlignedBuffer(byteCount: bytes, alignment: page),
              let bufC = AlignedBuffer(byteCount: bytes, alignment: page)
        else { return ("sgemm aligned alloc", false) }
        defer {
            bufA.deallocate()
            bufB.deallocate()
            bufC.deallocate()
        }

        let pA = bufA.pointer.bindMemory(to: Float.self, capacity: n * n)
        let pB = bufB.pointer.bindMemory(to: Float.self, capacity: n * n)
        let pC = bufC.pointer.bindMemory(to: Float.self, capacity: n * n)
        for i in 0 ..< n * n {
            pA[i] = Self.detFloat(i, salt: 1)
            pB[i] = Self.detFloat(i, salt: 2)
            pC[i] = Self.detFloat(i, salt: 3)
        }
        let ref = Self.refGemm(GemmRefInput(a: pA, b: pB, c: pC, dim: n, alpha: 1.25, beta: -0.5))

        let before = amx.stats()
        sgemm(101, 111, 111, Int32(n), Int32(n), Int32(n), 1.25, pA, Int32(n), pB, Int32(n), -0.5, pC, Int32(n))
        let delta = AmxCounters.delta(amx.stats(), before)

        let (maxErr, finite) = Self.maxFloatError(got: pC, want: ref)
        metrics.set("sgemm_gpu", Int(delta.gpuDispatches))
        metrics.set("sgemm_zc", Int(delta.zeroCopyBinds))
        metrics.set("sgemm_err", Double(maxErr), digits: 6)
        let ok = finite && delta.gpuDispatches >= 1 && delta.zeroCopyBinds >= 3 && maxErr <= 1e-3
        return ("cblas_sgemm 128x128 (gpu=\(delta.gpuDispatches) zc=\(delta.zeroCopyBinds) err=\(maxErr))", ok)
    }

    private func runVdspMmul(_ amx: AmxLibrary, metrics: inout Metrics) -> (String, Bool) {
        let n = 80
        let a = (0 ..< n * n).map { Self.detFloat($0, salt: 11) }
        let b = (0 ..< n * n).map { Self.detFloat($0, salt: 12) }
        var c = [Float](repeating: 0, count: n * n)
        let ref = a.withUnsafeBufferPointer { aPtr in
            b.withUnsafeBufferPointer { bPtr in
                Self.refGemm(
                    GemmRefInput(a: aPtr.baseAddress!, b: bPtr.baseAddress!, c: nil, dim: n, alpha: 1, beta: 0)
                )
            }
        }

        let before = amx.stats()
        vDSP_mmul(a, 1, b, 1, &c, 1, vDSP_Length(n), vDSP_Length(n), vDSP_Length(n))
        let delta = AmxCounters.delta(amx.stats(), before)

        let (maxErr, finite) = c.withUnsafeBufferPointer { Self.maxFloatError(got: $0.baseAddress!, want: ref) }
        metrics.set("vdsp_gpu", Int(delta.gpuDispatches))
        metrics.set("vdsp_err", Double(maxErr), digits: 6)
        let ok = finite && delta.gpuDispatches >= 1 && maxErr <= 1e-3
        return ("vDSP_mmul 80x80 (gpu=\(delta.gpuDispatches) err=\(maxErr))", ok)
    }

    private func runBlur(_ amx: AmxLibrary, tent: Bool, metrics: inout Metrics) -> (String, Bool) {
        let w = 256
        let h = 256
        let k: UInt32 = 11
        let page = Int(vm_page_size)
        let bytes = w * h * 4
        guard let srcMem = AlignedBuffer(byteCount: bytes, alignment: page),
              let dstMem = AlignedBuffer(byteCount: bytes, alignment: page)
        else { return ("blur alloc", false) }
        defer {
            srcMem.deallocate()
            dstMem.deallocate()
        }

        let srcPx = srcMem.pointer.bindMemory(to: UInt8.self, capacity: bytes)
        for y in 0 ..< h {
            for x in 0 ..< w {
                let off = (y * w + x) * 4
                srcPx[off] = UInt8(200 + ((x + y) & 0x37))
                srcPx[off + 1] = UInt8((x * 3 + y * 5) & 0xFF)
                srcPx[off + 2] = UInt8(((x * 7) ^ (y * 11)) & 0xFF)
                srcPx[off + 3] = UInt8((x * 13 + y * 2) & 0xFF)
            }
        }

        var srcBuf = srcMem.vImageBuffer(side: w)
        var dstBuf = dstMem.vImageBuffer(side: w)
        var bg: [UInt8] = [0xFF, 0, 0, 0]
        let flags = vImage_Flags(kvImageEdgeExtend)

        let before = amx.stats()
        let err = tent
            ? vImageTentConvolve_ARGB8888(&srcBuf, &dstBuf, nil, 0, 0, k, k, &bg, flags)
            : vImageBoxConvolve_ARGB8888(&srcBuf, &dstBuf, nil, 0, 0, k, k, &bg, flags)
        let delta = AmxCounters.delta(amx.stats(), before)

        let ref = Self.refBlur(src: srcPx, side: w, kernel: Int(k), tent: tent)
        let dstPx = dstMem.pointer.bindMemory(to: UInt8.self, capacity: bytes)
        var maxDiff = 0
        for i in 0 ..< bytes {
            maxDiff = max(maxDiff, abs(Int(dstPx[i]) - Int(ref[i])))
        }
        let label = tent ? "tent" : "box"
        metrics.set("blur_\(label)_gpu", Int(delta.gpuDispatches))
        metrics.set("blur_\(label)_diff", maxDiff)
        let ok = err == kvImageNoError && delta.gpuDispatches >= 1 && maxDiff <= 1
        return ("vImage \(label) 256x256 k=11 (err=\(err) gpu=\(delta.gpuDispatches) diff=\(maxDiff))", ok)
    }

    private func runBnnsMatMulF32(_ amx: AmxLibrary, metrics: inout Metrics) -> (String, Bool) {
        let bnnsPath = "/System/Library/Frameworks/Accelerate.framework/Frameworks/vecLib.framework/libBNNS.dylib"
        guard let sym = resolveSymbol("BNNSMatMul", fallbackPath: bnnsPath) else {
            return ("resolve BNNSMatMul", false)
        }
        let matmul = unsafeBitCast(sym, to: BnnsMatMulFn.self)
        let n = 80
        var a = (0 ..< n * n).map { Self.detFloat($0, salt: 21) }
        var b = (0 ..< n * n).map { Self.detFloat($0, salt: 22) }
        var c = [Float](repeating: 0, count: n * n)
        let ref = a.withUnsafeBufferPointer { aPtr in
            b.withUnsafeBufferPointer { bPtr in
                Self.refGemm(
                    GemmRefInput(a: aPtr.baseAddress!, b: bPtr.baseAddress!, c: nil, dim: n, alpha: 1.5, beta: 0)
                )
            }
        }

        let before = amx.stats()
        let call = BnnsMatMulCall(fn: matmul, alpha: 1.5, dataType: 0x10020, dim: n)
        let status = Self.invokeBnnsMatMul(call, a: &a, b: &b, c: &c)
        let delta = AmxCounters.delta(amx.stats(), before)

        let (maxErr, finite) = c.withUnsafeBufferPointer { Self.maxFloatError(got: $0.baseAddress!, want: ref) }
        metrics.set("bnns_f32_gpu", Int(delta.gpuDispatches))
        metrics.set("bnns_f32_err", Double(maxErr), digits: 6)
        let ok = finite && status == 0 && delta.gpuDispatches >= 1 && maxErr <= 1e-3
        return ("BNNSMatMul FP32 80x80 (status=\(status) gpu=\(delta.gpuDispatches) err=\(maxErr))", ok)
    }

    private func runBnnsMatMulF16(_ amx: AmxLibrary, metrics: inout Metrics) -> (String, Bool) {
        let bnnsPath = "/System/Library/Frameworks/Accelerate.framework/Frameworks/vecLib.framework/libBNNS.dylib"
        guard let sym = resolveSymbol("BNNSMatMul", fallbackPath: bnnsPath) else {
            return ("resolve BNNSMatMul", false)
        }
        let matmul = unsafeBitCast(sym, to: BnnsMatMulFn.self)
        let n = 72
        var aH = [UInt16](repeating: 0, count: n * n)
        var bH = [UInt16](repeating: 0, count: n * n)
        var cH = [UInt16](repeating: 0, count: n * n)
        var aF = [Float](repeating: 0, count: n * n)
        var bF = [Float](repeating: 0, count: n * n)
        for i in 0 ..< n * n {
            let ha = Float16(Self.detFloat(i, salt: 31) * 0.5)
            let hb = Float16(Self.detFloat(i, salt: 32) * 0.5)
            aH[i] = ha.bitPattern
            bH[i] = hb.bitPattern
            aF[i] = Float(ha)
            bF[i] = Float(hb)
        }
        let ref = aF.withUnsafeBufferPointer { aPtr in
            bF.withUnsafeBufferPointer { bPtr in
                Self.refGemm(
                    GemmRefInput(a: aPtr.baseAddress!, b: bPtr.baseAddress!, c: nil, dim: n, alpha: 1, beta: 0)
                )
            }
        }

        let before = amx.stats()
        let call = BnnsMatMulCall(fn: matmul, alpha: 1.0, dataType: 0x10010, dim: n)
        let status = Self.invokeBnnsMatMul(call, a: &aH, b: &bH, c: &cH)
        let delta = AmxCounters.delta(amx.stats(), before)

        var maxErr: Float = 0
        var finite = true
        for i in 0 ..< n * n {
            let got = Float(Float16(bitPattern: cH[i]))
            if !got.isFinite { finite = false }
            maxErr = max(maxErr, abs(got - ref[i]))
        }
        metrics.set("bnns_f16_gpu", Int(delta.gpuDispatches))
        metrics.set("bnns_f16_err", Double(maxErr), digits: 5)
        let ok = finite && status == 0 && delta.gpuDispatches >= 1 && maxErr <= 5e-2
        return ("BNNSMatMul FP16 72x72 (status=\(status) gpu=\(delta.gpuDispatches) err=\(maxErr))", ok)
    }

    private struct BnnsMatMulCall {
        let fn: BnnsMatMulFn
        let alpha: Float
        let dataType: UInt32
        let dim: Int
    }

    private static func invokeBnnsMatMul<T>(
        _ call: BnnsMatMulCall, a: inout [T], b: inout [T], c: inout [T]
    ) -> Int32 {
        a.withUnsafeMutableBytes { aBuf in
            b.withUnsafeMutableBytes { bBuf in
                c.withUnsafeMutableBytes { cBuf in
                    let dA = makeBnnsDesc(side: call.dim, data: aBuf.baseAddress!, dataType: call.dataType)
                    let dB = makeBnnsDesc(side: call.dim, data: bBuf.baseAddress!, dataType: call.dataType)
                    let dC = makeBnnsDesc(side: call.dim, data: cBuf.baseAddress!, dataType: call.dataType)
                    return dA.withUnsafeBytes { pA in
                        dB.withUnsafeBytes { pB in
                            dC.withUnsafeBytes { pC in
                                call.fn(
                                    false, false, call.alpha,
                                    pA.baseAddress!, pB.baseAddress!, pC.baseAddress!, nil, nil
                                )
                            }
                        }
                    }
                }
            }
        }
    }

    /// Raw 0xB0-byte BNNSNDArrayDescriptor in RowMajorMatrix layout (matches SwitchBnnsNDArray on arm64).
    private static func makeBnnsDesc(side: Int, data: UnsafeMutableRawPointer, dataType: UInt32) -> [UInt64] {
        var words = [UInt64](repeating: 0, count: 0xB0 / 8)
        words.withUnsafeMutableBytes { raw in
            raw.storeBytes(of: UInt32(0x20000), toByteOffset: 0x04, as: UInt32.self)
            raw.storeBytes(of: UInt64(side), toByteOffset: 0x08, as: UInt64.self)
            raw.storeBytes(of: UInt64(side), toByteOffset: 0x10, as: UInt64.self)
            raw.storeBytes(of: UInt64(UInt(bitPattern: data)), toByteOffset: 0x88, as: UInt64.self)
            raw.storeBytes(of: dataType, toByteOffset: 0x90, as: UInt32.self)
        }
        return words
    }

    private static func detFloat(_ index: Int, salt: Int) -> Float {
        let v = ((index &* 2654435761) ^ (salt &* 2246822519)) & 0xFFFF
        return (Float(v) / 32768.0) - 1.0
    }

    private static func maxFloatError(got: UnsafePointer<Float>, want: [Float]) -> (Float, Bool) {
        var maxErr: Float = 0
        var finite = true
        for i in 0 ..< want.count {
            if !got[i].isFinite { finite = false }
            maxErr = max(maxErr, abs(got[i] - want[i]))
        }
        return (maxErr, finite)
    }

    private static func refGemm(_ spec: GemmRefInput) -> [Float] {
        let n = spec.dim
        var out = [Float](repeating: 0, count: n * n)
        for i in 0 ..< n {
            for j in 0 ..< n {
                var acc = 0.0
                for p in 0 ..< n {
                    acc += Double(spec.a[i * n + p]) * Double(spec.b[p * n + j])
                }
                let prev = (spec.beta != 0 && spec.c != nil) ? Double(spec.c![i * n + j]) : 0.0
                out[i * n + j] = Float(spec.alpha * acc + spec.beta * prev)
            }
        }
        return out
    }

    private static func refBlur(src: UnsafePointer<UInt8>, side: Int, kernel: Int, tent: Bool) -> [UInt8] {
        let inter = refBlurH(src: src, side: side, radius: kernel / 2, tent: tent)
        return refBlurV(inter: inter, side: side, radius: kernel / 2, tent: tent)
    }

    private static func refBlurH(src: UnsafePointer<UInt8>, side: Int, radius: Int, tent: Bool) -> [Double] {
        var inter = [Double](repeating: 0, count: side * side * 4)
        for y in 0 ..< side {
            for x in 0 ..< side {
                var sum = (0.0, 0.0, 0.0, 0.0)
                var wsum = 0.0
                for k in -radius ... radius {
                    let sx = min(max(x + k, 0), side - 1)
                    let off = (y * side + sx) * 4
                    let w = tent ? Double((radius + 1) - abs(k)) : 1.0
                    sum.0 += Double(src[off]) * w
                    sum.1 += Double(src[off + 1]) * w
                    sum.2 += Double(src[off + 2]) * w
                    sum.3 += Double(src[off + 3]) * w
                    wsum += w
                }
                let o = (y * side + x) * 4
                inter[o] = sum.0 / wsum
                inter[o + 1] = sum.1 / wsum
                inter[o + 2] = sum.2 / wsum
                inter[o + 3] = sum.3 / wsum
            }
        }
        return inter
    }

    private static func refBlurV(inter: [Double], side: Int, radius: Int, tent: Bool) -> [UInt8] {
        var out = [UInt8](repeating: 0, count: side * side * 4)
        for y in 0 ..< side {
            for x in 0 ..< side {
                var sum = (0.0, 0.0, 0.0, 0.0)
                var wsum = 0.0
                for k in -radius ... radius {
                    let sy = min(max(y + k, 0), side - 1)
                    let off = (sy * side + x) * 4
                    let w = tent ? Double((radius + 1) - abs(k)) : 1.0
                    sum.0 += inter[off] * w
                    sum.1 += inter[off + 1] * w
                    sum.2 += inter[off + 2] * w
                    sum.3 += inter[off + 3] * w
                    wsum += w
                }
                let o = (y * side + x) * 4
                out[o] = UInt8(min(max(Int(floor(sum.0 / wsum + 0.5)), 0), 255))
                out[o + 1] = UInt8(min(max(Int(floor(sum.1 / wsum + 0.5)), 0), 255))
                out[o + 2] = UInt8(min(max(Int(floor(sum.2 / wsum + 0.5)), 0), 255))
                out[o + 3] = UInt8(min(max(Int(floor(sum.3 / wsum + 0.5)), 0), 255))
            }
        }
        return out
    }
}
