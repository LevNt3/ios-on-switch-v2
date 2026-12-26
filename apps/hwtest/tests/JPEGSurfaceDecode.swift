import CoreGraphics
import Darwin
import Foundation
import HWTestCore
import HWTestGPU
import HWTestShared
import ImageIO
import IOSurface
import UniformTypeIdentifiers

/// A JPEG decoded by NVJPG straight into an IOSurface of the caller's: selector 7 of AppleJPEGDriverUserClient, the
/// synchronous request CMPhoto sends (drivers/TegraNVJPG/TegraNVJPGRequest.h), from a surface holding the file into a
/// BGRA destination at full size.
public enum JPEGSurfaceDecode {
    /// Within this of the picture a byte is right: JPEG at quality 1 and NVJPG's YCbCr to RGB stay inside it, a byte a
    /// layout mistake moves by a GOB's 16-byte run or more does not.
    public static let tolerance = 10

    /// Triangle waves 64 pixels across (blue) and 128 rows down (green), red their sum: smooth enough for JPEG, steep
    /// enough that a texel moved by a GOB's run reads another value.
    public static func byte(_ x: Int, _ y: Int, _ c: Int) -> UInt8 {
        func wave(_ v: Int, _ period: Int) -> Int {
            let at = v % period
            return (at < period / 2 ? at : period - at) * 510 / period
        }
        switch c {
        case 0: return UInt8(min(255, wave(x, 64)))
        case 1: return UInt8(min(255, wave(y, 128)))
        case 2: return UInt8(min(255, (wave(x, 64) + wave(y, 128)) / 2))
        default: return 255
        }
    }

    public static func file(_ size: Int) -> Data? {
        var pixels = [UInt8](repeating: 0, count: size * size * 4)
        for y in 0 ..< size {
            for x in 0 ..< size {
                for c in 0 ..< 4 { pixels[(y * size + x) * 4 + c] = byte(x, y, c) }
            }
        }
        let info = CGImageAlphaInfo.noneSkipFirst.rawValue | CGBitmapInfo.byteOrder32Little.rawValue
        guard let provider = CGDataProvider(data: Data(pixels) as CFData),
              let image = CGImage(
                  width: size, height: size, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: size * 4,
                  space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: CGBitmapInfo(rawValue: info), provider: provider,
                  decode: nil, shouldInterpolate: false, intent: .defaultIntent
              )
        else { return nil }
        let data = NSMutableData()
        guard let destination = CGImageDestinationCreateWithData(data, UTType.jpeg.identifier as CFString, 1, nil)
        else { return nil }
        CGImageDestinationAddImage(
            destination, image, [kCGImageDestinationLossyCompressionQuality: 1.0] as CFDictionary
        )
        return CGImageDestinationFinalize(destination) ? data as Data : nil
    }

    /// The file's TEGRA_NVJPG_SUB_* code from its frame header's first component: 4:2:0 0, 4:2:2 1, 4:4:4 2
    public static func subsampling(_ file: Data) -> UInt32? {
        let bytes = [UInt8](file)
        var at = 2
        while at + 12 < bytes.count, bytes[at] == 0xff {
            let marker = bytes[at + 1]
            let length = Int(bytes[at + 2]) << 8 | Int(bytes[at + 3])
            if marker == 0xc0 || marker == 0xc1 {
                switch bytes[at + 11] {
                case 0x22: return 0
                case 0x21: return 1
                case 0x11: return 2
                default: return nil
                }
            }
            at += 2 + length
        }
        return nil
    }

    /// NVJPG's decode of `file` into `surface` (BGRA, the file's size), or why there is none
    /// `tile`: a debug kernel's tile probe (TegraNVJPGRoute.h tegra_nvjpg_route_tile_probe): NVJPG writes the
    /// destination's blocks told this tile_mode and block height code
    /// `magic`: a debug kernel's probe word at +0xcac (TegraNVJPGUserClient.cpp), 0 for none
    public static func decode(
        _ file: Data, into surface: IOSurface, tile: (mode: UInt32, gob: UInt32)? = nil, magic: UInt32 = 0
    )
        -> TestFailure?
    {
        guard let sub = subsampling(file) else { return TestFailure("no baseline frame header in the JPEG") }
        let rowBytes = 4096
        let rows = (file.count + rowBytes - 1) / rowBytes
        guard
            let source = IOSurface(properties: [
                .width: rowBytes, .height: rows, .bytesPerElement: 1, .bytesPerRow: rowBytes,
                .pixelFormat: UInt32(0x4C30_3038),
            ]), source.allocationSize >= file.count
        else { return TestFailure("no source surface for \(file.count) bytes") }
        source.lock(options: [], seed: nil)
        file.withUnsafeBytes { source.baseAddress.copyMemory(from: $0.baseAddress!, byteCount: file.count) }
        source.unlock(options: [], seed: nil)
        let client: IOKitClient
        switch IOKitClient.open(service: "AppleJPEGDriver") {
        case .failure(let failure): return failure
        case .success(let opened): client = opened
        }
        defer { client.close() }
        var request = [UInt8](repeating: 0, count: JPEGRoute.requestBytes)
        let fields: [(Int, UInt32)] = [
            (0x00, IOSurfaceGetID(unsafeBitCast(source, to: IOSurfaceRef.self))),
            (0x04, UInt32(min(source.allocationSize, file.count))),
            (0x08, IOSurfaceGetID(unsafeBitCast(surface, to: IOSurfaceRef.self))),
            (0x0c, UInt32(surface.allocationSize)), (0x14, UInt32(surface.width)), (0x18, UInt32(surface.height)),
            (0x2c, sub), (0x4c, UInt32(surface.width)), (0x50, UInt32(surface.height)),
        ] + (tile.map { [(0xcac, UInt32(0x5054)), (0xcb0, $0.mode), (0xcb4, $0.gob)] } ?? [])
            + (magic != 0 ? [(0xcac, magic)] : [])
        request.withUnsafeMutableBytes { raw in
            for (offset, value) in fields {
                raw.storeBytes(of: value.littleEndian, toByteOffset: offset, as: UInt32.self)
            }
        }
        let (kr, _, _) = client.send(7, request, replyBytes: JPEGRoute.requestBytes)
        withExtendedLifetime(source) {}
        return kr == KERN_SUCCESS ? nil : TestFailure("selector 7 \(String(UInt32(bitPattern: kr), radix: 16))")
    }

    /// The arrangement NVJPG's writes match when a read is wrong, and how many bytes even that one leaves off
    /// (JpegLayoutGuess)
    public static func explained(_ got: [UInt8], _ surface: IOSurface) -> String {
        JpegLayoutGuess.best(
            got,
            JpegLayoutGuess.Surface(width: surface.width, height: surface.height, allocation: surface.allocationSize),
            tolerance: tolerance, picture: byte
        )
    }

    /// Bytes further than `tolerance` from the picture, and the first one's offset in the rows (-1: none)
    public static func wrong(_ got: [UInt8], _ surface: IOSurface) -> (Int, Int) {
        var wrong = 0, first = -1
        for y in 0 ..< surface.height {
            for x in 0 ..< surface.width {
                for c in 0 ..< 4 where abs(Int(got[(y * surface.width + x) * 4 + c]) - Int(byte(x, y, c))) > tolerance {
                    wrong += 1
                    if first < 0 { first = (y * surface.width + x) * 4 + c }
                }
            }
        }
        return (wrong, first)
    }
}
