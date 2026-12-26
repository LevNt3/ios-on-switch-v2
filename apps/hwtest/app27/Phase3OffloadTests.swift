import CommonCrypto
import Compression
import CryptoKit
import Darwin
import Foundation
import HWTestCore
import HWTestKit
import JavaScriptCore

/// Verifies the 24B119 TegraSE/ARMv8 crypto, zlib hardware CRC-32, and libcompression splices against known
/// standards vectors and round-trip payloads.
struct Phase3CryptoCompressionTest: HWTest {
    let id = "cpu.phase3_crypto_compression"
    let name = "Phase 3 crypto, hardware CRC-32 and compression splice accuracy"
    let subsystem = Subsystem.cpu
    var timeout: TimeInterval { 30 }

    private typealias ZlibCrc32Fn = @convention(c) (UInt, UnsafePointer<UInt8>?, UInt32) -> UInt

    func run(_ context: TestContext) async throws -> Outcome {
        var metrics = Metrics()
        var checks: [(String, Bool)] = []
        checks.append(runAesCbcAndSha256(metrics: &metrics))
        checks.append(runAesGcm(metrics: &metrics))
        checks.append(runCrc32(metrics: &metrics))
        checks.append(runCompression(metrics: &metrics))
        return .judged(checks, metrics)
    }

    private func runAesCbcAndSha256(metrics: inout Metrics) -> (String, Bool) {
        let key: [UInt8] = [
            0x60, 0x3D, 0xEB, 0x10, 0x15, 0xCA, 0x71, 0xBE, 0x2B, 0x73, 0xAE, 0xF0, 0x85, 0x7D, 0x77, 0x81,
            0x1F, 0x35, 0x2C, 0x07, 0x3B, 0x61, 0x08, 0xD7, 0x2D, 0x98, 0x10, 0xA3, 0x09, 0x14, 0xDF, 0xF4,
        ]
        let iv: [UInt8] = [
            0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F,
        ]
        let plain: [UInt8] = [
            0x6B, 0xC1, 0xBE, 0xE2, 0x2E, 0x40, 0x9F, 0x96, 0xE9, 0x3D, 0x7E, 0x11, 0x73, 0x93, 0x17, 0x2A,
        ]
        let wantCipher: [UInt8] = [
            0xF5, 0x8C, 0x4C, 0x04, 0xD6, 0xE5, 0xF1, 0xBA, 0x77, 0x9E, 0xAB, 0xFB, 0x5F, 0x7B, 0xFB, 0xD6,
        ]

        var cipher = [UInt8](repeating: 0, count: 16)
        var moved = 0
        let encSt = CCCrypt(
            CCOperation(kCCEncrypt), CCAlgorithm(kCCAlgorithmAES), CCOptions(0),
            key, key.count, iv, plain, plain.count, &cipher, cipher.count, &moved
        )
        var dec = [UInt8](repeating: 0, count: 16)
        var decMoved = 0
        let decSt = CCCrypt(
            CCOperation(kCCDecrypt), CCAlgorithm(kCCAlgorithmAES), CCOptions(0),
            key, key.count, iv, cipher, cipher.count, &dec, dec.count, &decMoved
        )
        let cbcKatOk = encSt == kCCSuccess && decSt == kCCSuccess &&
            moved == 16 && decMoved == 16 && cipher == wantCipher && dec == plain

        let abc = Array("abc".utf8)
        var shaOut = [UInt8](repeating: 0, count: Int(CC_SHA256_DIGEST_LENGTH))
        _ = CC_SHA256(abc, CC_LONG(abc.count), &shaOut)
        let wantSha: [UInt8] = [
            0xBA, 0x78, 0x16, 0xBF, 0x8F, 0x01, 0xCF, 0xEA, 0x41, 0x41, 0x40, 0xDE, 0x5D, 0xAE, 0x22, 0x23,
            0xB0, 0x03, 0x61, 0xA3, 0x96, 0x17, 0x7A, 0x9C, 0xB4, 0x10, 0xFF, 0x61, 0xF2, 0x00, 0x15, 0xAD,
        ]
        let payload = Self.makePayload(count: 1 << 20)
        let cbcLargeOk = Self.aesCbcRoundTrip(payload: payload, key: key, iv: iv)
        let ckSha = Data(SHA256.hash(data: payload))
        var ccSha = [UInt8](repeating: 0, count: Int(CC_SHA256_DIGEST_LENGTH))
        payload.withUnsafeBytes { _ = CC_SHA256($0.baseAddress, CC_LONG(payload.count), &ccSha) }
        let shaOk = shaOut == wantSha && ckSha == Data(ccSha)

        let cbcOk = cbcKatOk && cbcLargeOk
        metrics.set("aes_cbc_kat", cbcOk)
        metrics.set("sha256_kat", shaOk)
        return ("AES-256-CBC NIST+1MiB + SHA-256 (cbc=\(cbcOk) sha=\(shaOk))", cbcOk && shaOk)
    }

    private static func aesCbcRoundTrip(payload: Data, key: [UInt8], iv: [UInt8]) -> Bool {
        var enc = Data(count: payload.count + kCCBlockSizeAES128)
        var encMoved = 0
        let encCap = enc.count
        let encSt = enc.withUnsafeMutableBytes { out in
            payload.withUnsafeBytes { inp in
                CCCrypt(
                    CCOperation(kCCEncrypt), CCAlgorithm(kCCAlgorithmAES), CCOptions(kCCOptionPKCS7Padding),
                    key, key.count, iv, inp.baseAddress, payload.count, out.baseAddress, encCap, &encMoved
                )
            }
        }
        guard encSt == kCCSuccess else { return false }
        var dec = Data(count: encMoved + kCCBlockSizeAES128)
        var decMoved = 0
        let decCap = dec.count
        let decSt = dec.withUnsafeMutableBytes { out in
            enc.withUnsafeBytes { inp in
                CCCrypt(
                    CCOperation(kCCDecrypt), CCAlgorithm(kCCAlgorithmAES), CCOptions(kCCOptionPKCS7Padding),
                    key, key.count, iv, inp.baseAddress, encMoved, out.baseAddress, decCap, &decMoved
                )
            }
        }
        return decSt == kCCSuccess && decMoved == payload.count && dec.prefix(decMoved) == payload
    }

    private func runAesGcm(metrics: inout Metrics) -> (String, Bool) {
        let payload = Self.makePayload(count: 1 << 20)
        let key = SymmetricKey(size: .bits256)
        do {
            let sealed = try AES.GCM.seal(payload, using: key)
            let opened = try AES.GCM.open(sealed, using: key)
            var badCipher = Data(sealed.ciphertext)
            badCipher[badCipher.startIndex] ^= 0x01
            let tampered = try AES.GCM.SealedBox(nonce: sealed.nonce, ciphertext: badCipher, tag: sealed.tag)
            var tamperRejected = false
            do {
                _ = try AES.GCM.open(tampered, using: key)
            } catch {
                tamperRejected = true
            }
            let ok = opened == payload && tamperRejected
            metrics.set("aes_gcm_ok", ok)
            return ("AES-256-GCM 1 MiB round-trip + tamper reject", ok)
        } catch {
            metrics.set("aes_gcm_ok", false)
            return ("AES-256-GCM threw: \(error)", false)
        }
    }

    private func runCrc32(metrics: inout Metrics) -> (String, Bool) {
        guard let handle = dlopen("/usr/lib/libz.1.dylib", RTLD_NOW | RTLD_LOCAL),
              let sym = dlsym(handle, "crc32")
        else { return ("resolve libz crc32", false) }
        defer { dlclose(handle) }
        let crcFn = unsafeBitCast(sym, to: ZlibCrc32Fn.self)

        let checkVec = Array("123456789".utf8)
        let kat = checkVec.withUnsafeBufferPointer { crcFn(0, $0.baseAddress, UInt32($0.count)) }
        let katOk = kat == 0xCBF4_3926

        let payload = Self.makePayload(count: 1 << 20)
        let whole = payload.withUnsafeBytes { raw -> UInt in
            let ptr = raw.bindMemory(to: UInt8.self).baseAddress
            return crcFn(0, ptr, UInt32(payload.count))
        }
        let chunks = [1, 3, 7, 13, 4093]
        let chunked = payload.withUnsafeBytes { raw -> UInt in
            let base = raw.bindMemory(to: UInt8.self).baseAddress!
            var acc: UInt = 0
            var off = 0
            for len in chunks {
                acc = crcFn(acc, base.advanced(by: off), UInt32(len))
                off += len
            }
            return crcFn(acc, base.advanced(by: off), UInt32(payload.count - off))
        }

        let sliceLen = 4096
        let sliceCrc = payload.withUnsafeBytes { raw -> UInt in
            let ptr = raw.bindMemory(to: UInt8.self).baseAddress!.advanced(by: 3)
            return crcFn(0, ptr, UInt32(sliceLen))
        }
        let refSlice = Self.refCrc32(Array(payload.dropFirst(3).prefix(sliceLen)))

        metrics.set("crc32_kat", katOk)
        let ok = katOk && whole == chunked && UInt32(sliceCrc) == refSlice
        return ("zlib crc32 KAT + unaligned + chunked (kat=\(katOk))", ok)
    }

    private func runCompression(metrics: inout Metrics) -> (String, Bool) {
        let input = Self.makeCompressiblePayload(count: 128 * 1024)
        let algos: [(String, compression_algorithm)] = [
            ("lzfse", COMPRESSION_LZFSE),
            ("lz4", COMPRESSION_LZ4),
            ("zlib", COMPRESSION_ZLIB),
            ("lzma", COMPRESSION_LZMA),
        ]
        var encoded = [UInt8](repeating: 0, count: input.count + 4096)
        var decoded = [UInt8](repeating: 0, count: input.count)
        var passed = 0
        for (name, algo) in algos {
            let encLen = input.withUnsafeBufferPointer { src in
                encoded.withUnsafeMutableBufferPointer { dst in
                    compression_encode_buffer(dst.baseAddress!, dst.count, src.baseAddress!, src.count, nil, algo)
                }
            }
            guard encLen > 0 else {
                metrics.set("comp_\(name)", false)
                continue
            }
            let decLen = encoded.withUnsafeBufferPointer { src in
                decoded.withUnsafeMutableBufferPointer { dst in
                    compression_decode_buffer(dst.baseAddress!, dst.count, src.baseAddress!, encLen, nil, algo)
                }
            }
            let ok = decLen == input.count && decoded == input
            metrics.set("comp_\(name)", ok)
            if ok { passed += 1 }
        }
        return ("compression round-trip (\(passed)/\(algos.count) algorithms)", passed == algos.count)
    }

    private static func makePayload(count: Int) -> Data {
        var bytes = [UInt8](repeating: 0, count: count)
        for i in 0 ..< count {
            bytes[i] = UInt8(truncatingIfNeeded: (i &* 131) &+ (i >> 9) ^ 0x5A)
        }
        return Data(bytes)
    }

    private static func makeCompressiblePayload(count: Int) -> [UInt8] {
        var bytes = [UInt8](repeating: 0, count: count)
        for i in 0 ..< count {
            let phrase = (i / 64) & 7
            let pos = i & 63
            bytes[i] = pos < 48
                ? UInt8((phrase * 19 + pos * 3) & 0xFF)
                : UInt8(truncatingIfNeeded: (i &* 73) ^ (i >> 5))
        }
        return bytes
    }

    private static func refCrc32(_ bytes: [UInt8]) -> UInt32 {
        var crc: UInt32 = 0xFFFF_FFFF
        for b in bytes {
            crc ^= UInt32(b)
            for _ in 0 ..< 8 {
                crc = (crc & 1) != 0 ? (crc >> 1) ^ 0xEDB8_8320 : (crc >> 1)
            }
        }
        return ~crc
    }
}

/// Smoke-checks JavaScriptCore execution (exercising JSC bytecode and JIT splice lowering when JIT is enabled)
/// plus a non-fatal MAP_JIT mmap probe.
struct Phase3JSCSmokeTest: HWTest {
    let id = "cpu.phase3_jsc_smoke"
    let name = "JavaScriptCore hot-loop smoke and MAP_JIT probe"
    let subsystem = Subsystem.cpu
    var timeout: TimeInterval { 30 }

    func run(_ context: TestContext) async throws -> Outcome {
        var metrics = Metrics()
        guard let js = JSContext() else {
            return .fail("JSContext() returned nil", metrics)
        }
        var caught: String?
        js.exceptionHandler = { _, exception in
            caught = exception?.toString() ?? "unknown"
        }

        let script = """
        (function() {
            var arr = new Int32Array(256);
            for (var i = 0; i < 256; i++) {
                arr[i] = ((i * 37) ^ 0x5A) & 0xFF;
            }
            function step(acc, idx) {
                return (Math.imul(acc, 33) + arr[idx & 255] + idx) | 0;
            }
            var acc = 17;
            for (var n = 0; n < 50000; n++) {
                acc = step(acc, n);
            }
            var meta = JSON.parse(JSON.stringify({ ok: true, len: arr.length }));
            return meta.ok && meta.len === 256 ? acc : -1;
        })();
        """

        let value = js.evaluateScript(script)
        let got = value?.toInt32() ?? 0
        let want = Self.expectedAcc()
        metrics.set("jsc_result", Int(got))
        metrics.set("jsc_expected", Int(want))

        let page = Int(vm_page_size)
        let mapJit: Int32 = 0x0800
        let mapped = mmap(nil, page, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | mapJit, -1, 0)
        let mapFailed = UnsafeMutableRawPointer(bitPattern: -1)
        if mapped != nil && mapped != mapFailed {
            munmap(mapped, page)
            metrics.set("map_jit", true)
        } else {
            metrics.set("map_jit", false)
            metrics.set("map_jit_errno", Int(errno))
        }

        return .judged(
            [
                ("JSContext ran with no exception (\(caught ?? "none"))", caught == nil),
                ("hot loop result matches reference (\(got) == \(want))", got == want),
            ],
            metrics
        )
    }

    private static func expectedAcc() -> Int32 {
        var arr = [Int32](repeating: 0, count: 256)
        for i in 0 ..< 256 {
            arr[i] = Int32(((i * 37) ^ 0x5A) & 0xFF)
        }
        var acc: Int32 = 17
        for n in 0 ..< 50_000 {
            acc = (acc &* 33) &+ arr[n & 255] &+ Int32(n)
        }
        return acc
    }
}
