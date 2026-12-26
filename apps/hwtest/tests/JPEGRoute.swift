import Foundation
import HWTestCore
import HWTestGPU

/// How many JPEG decodes NVJPG finished, failed and refused for this process, the output formats it wrote and the ones
/// asked for (debug kernels): selector 7 of AppleJPEGDriverUserClient, the one CMPhoto's own decodes use, with 0x5050
/// at +0xcac and no source surface (drivers/TegraNVJPG/TegraNVJPGStats.h).
public enum JPEGRoute {
    public struct Counts {
        public let decodes: UInt64
        public let formats: UInt64
        public let failed: UInt64
        public let refused: UInt64
        /// Requests per TEGRA_NVJPG_OUT_* (formatNames' order), refused and failed ones too.
        public let asked: [UInt64]
        public let outputMaps: UInt64
        /// Decodes per TEGRA_NVJPG_ROUTE_* (routeNames' order)
        public let routes: [UInt64]
        /// Jobs the kernel cancelled at their bound or on a falcon error (TegraNVJPG.cpp cancelled())
        public let cancelled: UInt64
    }

    /// TegraNVJPGRoute.h's TEGRA_NVJPG_ROUTE_* order.
    public static let routeNames = ["rows", "copy_rows", "copy_blocks", "tile_probe"]

    /// The routes taken between two reads, with their counts: "copy_blocks:1"; "-" for none.
    public static func routes(from first: Counts, to last: Counts) -> String {
        let named = routeNames.indices.compactMap { index -> String? in
            let count = Int(truncatingIfNeeded: last.routes[index] &- first.routes[index])
            return count > 0 ? "\(routeNames[index]):\(count)" : nil
        }
        return named.isEmpty ? "-" : named.joined(separator: ",")
    }

    /// TegraNVJPGJpeg.h's TEGRA_NVJPG_OUT_* order.
    public static let formatNames = ["420f", "y420", "BGRA", "RGBA", "ARGB", "L008", "422f", "444f", "yuvf"]

    public static func names(_ formats: UInt64) -> String {
        let named = formatNames.enumerated().filter { formats >> UInt64($0.offset) & 1 != 0 }.map(\.element)
        return named.isEmpty ? "-" : named.joined(separator: ",")
    }

    /// The formats asked for between two reads, with their counts: "444f:1,BGRA:1".
    public static func asked(from first: Counts, to last: Counts) -> String {
        let named = formatNames.indices.compactMap { index -> String? in
            let count = Int(truncatingIfNeeded: last.asked[index] &- first.asked[index])
            return count > 0 ? "\(formatNames[index]):\(count)" : nil
        }
        return named.isEmpty ? "-" : named.joined(separator: ",")
    }

    public static let requestBytes = 0xda0

    /// The count, or why there is none.
    public static func decodes() -> Result<Counts, TestFailure> {
        var request = [UInt8](repeating: 0, count: requestBytes)
        request.withUnsafeMutableBytes {
            $0.storeBytes(of: UInt32(0x5050).littleEndian, toByteOffset: 0xcac, as: UInt32.self)
        }
        return IOKitClient.callExact(
            service: "AppleJPEGDriver", selector: 7, request, replyBytes: requestBytes, label: "selector 7"
        ).map { reply in
            reply.withUnsafeBytes { words in
                Counts(
                    decodes: words.load(as: UInt64.self), formats: words.load(fromByteOffset: 8, as: UInt64.self),
                    failed: words.load(fromByteOffset: 16, as: UInt64.self),
                    refused: words.load(fromByteOffset: 24, as: UInt64.self),
                    asked: formatNames.indices.map { words.load(fromByteOffset: 32 + 8 * $0, as: UInt64.self) },
                    outputMaps: words.load(fromByteOffset: 32 + 8 * formatNames.count, as: UInt64.self),
                    routes: routeNames.indices.map {
                        words.load(fromByteOffset: 40 + 8 * formatNames.count + 8 * $0, as: UInt64.self)
                    },
                    cancelled: words.load(
                        fromByteOffset: 40 + 8 * formatNames.count + 8 * routeNames.count, as: UInt64.self
                    )
                )
            }
        }
    }
}
