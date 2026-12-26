import Foundation
import HWTestGPU
import Metal
import XCTest

/// Which Mac a host GPU test ran on: remote build hosts differ in chip and macOS build, and a result that one host
/// gives and another does not names the host by these fields.
enum HostFacts {
    static var testRoot: String {
        ProcessInfo.processInfo.environment["TEST_SRCDIR"].map { $0 + "/_main/" } ?? ""
    }

    static func makeGPU(shaders: [String], strictMath: Bool = false) throws -> GPU {
        try makeGPU(paths: shaders.map { "apps/hwtest/shaders/" + $0 }, strictMath: strictMath)
    }

    static func makeGPU(paths: [String], strictMath: Bool = false) throws -> GPU {
        let device = try XCTUnwrap(MTLCreateSystemDefaultDevice())
        let queue = try XCTUnwrap(device.makeCommandQueue())
        let root = testRoot
        let sources = try paths.map { try String(contentsOfFile: root + $0, encoding: .utf8) }
        let options = MTLCompileOptions()
        if strictMath { options.fastMathEnabled = false }
        let library = try device.makeLibrary(source: sources.joined(separator: "\n"), options: options)
        return GPU(device: device, queue: queue, library: library)
    }

    static func fields(_ device: MTLDevice) -> String {
        "mac=\(hostName()) gpu=\(device.name.replacingOccurrences(of: " ", with: "_"))"
            + " arch=\(device.architecture.name) os=\(osBuild())"
    }

    private static func hostName() -> String {
        var name = [CChar](repeating: 0, count: 256)
        guard gethostname(&name, name.count) == 0 else { return "-" }
        return String(cString: name)
    }

    private static func osBuild() -> String {
        var size = 0
        guard sysctlbyname("kern.osversion", nil, &size, nil, 0) == 0, size > 0 else { return "-" }
        var build = [CChar](repeating: 0, count: size)
        guard sysctlbyname("kern.osversion", &build, &size, nil, 0) == 0 else { return "-" }
        return String(cString: build)
    }
}
