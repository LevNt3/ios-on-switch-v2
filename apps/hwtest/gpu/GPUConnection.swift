import Darwin
import Foundation
import HWTestCore

public final class IOKitClient: @unchecked Sendable {
    typealias Matching = @convention(c) (UnsafePointer<CChar>) -> UnsafeMutableRawPointer?
    typealias Service = @convention(c) (mach_port_t, UnsafeMutableRawPointer?) -> mach_port_t
    typealias Open =
        @convention(c) (mach_port_t, mach_port_t, UInt32, UnsafeMutablePointer<mach_port_t>) -> kern_return_t
    typealias Release = @convention(c) (mach_port_t) -> kern_return_t
    typealias Call =
        @convention(c) (
            mach_port_t, UInt32, UnsafeRawPointer?, Int, UnsafeMutableRawPointer?, UnsafeMutablePointer<Int>?
        ) -> kern_return_t

    private var connection: mach_port_t
    private let callStruct: Call
    private let closeFunction: Release

    private init(connection: mach_port_t, callStruct: Call, closeFunction: Release) {
        self.connection = connection
        self.callStruct = callStruct
        self.closeFunction = closeFunction
    }

    deinit { close() }

    public func close() {
        guard connection != 0 else { return }
        _ = closeFunction(connection)
        connection = 0
    }

    public static func open(service serviceName: String, type: UInt32 = 0) -> Result<IOKitClient, TestFailure> {
        guard let iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW),
              let matching = dlsym(iokit, "IOServiceMatching"),
              let service = dlsym(iokit, "IOServiceGetMatchingService"),
              let open = dlsym(iokit, "IOServiceOpen"),
              let release = dlsym(iokit, "IOObjectRelease"),
              let close = dlsym(iokit, "IOServiceClose"),
              let call = dlsym(iokit, "IOConnectCallStructMethod")
        else { return .failure(TestFailure("no IOKit")) }
        let matched = unsafeBitCast(service, to: Service.self)(
            0, unsafeBitCast(matching, to: Matching.self)(serviceName)
        )
        guard matched != 0 else { return .failure(TestFailure("no \(serviceName) service")) }
        var connection: mach_port_t = 0
        let kr = unsafeBitCast(open, to: Open.self)(matched, mach_task_self_, type, &connection)
        _ = unsafeBitCast(release, to: Release.self)(matched)
        guard kr == KERN_SUCCESS else {
            return .failure(TestFailure("open \(String(UInt32(bitPattern: kr), radix: 16))"))
        }
        return .success(
            IOKitClient(
                connection: connection, callStruct: unsafeBitCast(call, to: Call.self),
                closeFunction: unsafeBitCast(close, to: Release.self)
            )
        )
    }

    public func send(_ selector: UInt32, _ input: [UInt8], replyBytes: Int) -> (kern_return_t, [UInt8], Int) {
        var output = [UInt8](repeating: 0, count: max(replyBytes, 1))
        var size = replyBytes
        let kr = input.withUnsafeBytes { inBytes in
            output.withUnsafeMutableBytes { outBytes in
                callStruct(
                    connection, selector, inBytes.baseAddress, inBytes.count,
                    replyBytes > 0 ? outBytes.baseAddress : nil, &size
                )
            }
        }
        return (kr, Array(output.prefix(replyBytes)), size)
    }

    public func callExact(
        _ selector: UInt32, _ input: [UInt8], replyBytes: Int, label: String = "call"
    ) -> Result<[UInt8], TestFailure> {
        let (kr, output, size) = send(selector, input, replyBytes: replyBytes)
        guard kr == KERN_SUCCESS, size == replyBytes else {
            return .failure(TestFailure("\(label) \(String(UInt32(bitPattern: kr), radix: 16)) size \(size)"))
        }
        return .success(output)
    }

    public static func callExact(
        service: String, selector: UInt32, _ input: [UInt8], replyBytes: Int, label: String = "call"
    ) -> Result<[UInt8], TestFailure> {
        open(service: service).flatMap { client in
            defer { client.close() }
            return client.callExact(selector, input, replyBytes: replyBytes, label: label)
        }
    }
}

/// A TegraGM20B connection of the test's own (drivers/TegraGM20B/TegraGM20BABI.h's wire form): IOKit through dlsym,
/// which the iOS SDK has no headers for. Debug kernels answer the methods kept out of that header (the scanout
/// read-back, the register dump) on it; a release kernel answers them kIOReturnUnsupported.
public final class GPUConnection {
    public struct Mapping {
        public let token: UInt32
        public let address: UInt64
        public var base: UnsafeRawPointer { UnsafeRawPointer(bitPattern: UInt(address))! }

        public init(token: UInt32, address: UInt64) {
            self.token = token
            self.address = address
        }
    }

    public static let kIOReturnUnsupported = kern_return_t(bitPattern: 0xe000_02c7)
    static let openType: UInt32 = 0x4e56
    static let tunnelMagic: UInt32 = 0x4e56_544e
    static let tunnelProbe: UInt32 = 0xffff_ffff
    static let mapMethod: UInt32 = 12
    static let unmapMethod: UInt32 = 13
    static let mapReadOnly: UInt32 = 1

    let client: IOKitClient
    /// The first selector the sandbox admits, which carries every method with the tunnel's prefix; nil: none answered
    /// the probe, and each method goes by its own selector.
    var tunnel: UInt32?

    public init?() {
        guard case .success(let opened) = IOKitClient.open(service: "IOAcceleratorES", type: Self.openType) else {
            return nil
        }
        client = opened
        let probe = Self.words([Self.tunnelMagic, Self.tunnelProbe])
        tunnel = (0 ..< 256).map(UInt32.init).first { send($0, probe, 0).0 == KERN_SUCCESS }
    }

    public func map(_ token: UInt32, bytes: Int, readOnly: Bool = true) -> Mapping? {
        let flags: UInt32 = readOnly ? Self.mapReadOnly : 0
        let (kr, reply) = call(Self.mapMethod, Self.words([token, flags, 0, 0]), outputSize: 16)
        guard kr == KERN_SUCCESS else { return nil }
        let mapping = Mapping(token: token, address: Self.uint64(reply, 0))
        guard mapping.address != 0 && Int(Self.uint64(reply, 8)) >= bytes else {
            unmap(mapping)
            return nil
        }
        return mapping
    }

    public func unmap(_ mapping: Mapping) {
        let address = mapping.address
        _ = call(
            Self.unmapMethod, Self.words([mapping.token, 0, UInt32(address & 0xffff_ffff), UInt32(address >> 32)]),
            outputSize: 0
        )
    }

    public func call(_ method: UInt32, _ input: [UInt8], outputSize: Int) -> (kern_return_t, [UInt8]) {
        guard let tunnel else { return send(method, input, outputSize) }
        return send(tunnel, Self.words([Self.tunnelMagic, method]) + input, outputSize)
    }

    func send(_ selector: UInt32, _ input: [UInt8], _ outputSize: Int) -> (kern_return_t, [UInt8]) {
        let (kr, output, _) = client.send(selector, input, replyBytes: outputSize)
        return (kr, output)
    }

    public static func words(_ values: [UInt32]) -> [UInt8] {
        values.flatMap { withUnsafeBytes(of: $0.littleEndian, Array.init) }
    }

    public static func hex(_ kr: kern_return_t) -> String { "0x" + String(UInt32(bitPattern: kr), radix: 16) }
    public static func int32(_ b: [UInt8], _ at: Int) -> Int32 { Int32(bitPattern: uint32(b, at)) }
    public static func uint32(_ b: [UInt8], _ at: Int) -> UInt32 {
        b.withUnsafeBytes { $0.loadUnaligned(fromByteOffset: at, as: UInt32.self) }
    }
    public static func uint64(_ b: [UInt8], _ at: Int) -> UInt64 {
        b.withUnsafeBytes { $0.loadUnaligned(fromByteOffset: at, as: UInt64.self) }
    }
}

extension GPUConnection {
    /// The connection's fence page and the calls that reach it, as drivers/TegraGM20B/TegraGM20BFencePageABI.h (its
    /// regions), TegraGM20BClockABI.h (ClockAnchors) and TegraGM20BABI.h (GetInfo, ChannelCreate, ChannelDestroy) lay
    /// them out.
    public enum FencePage {
        public static let getInfo: UInt32 = 1, infoBytes = 192, infoFenceToken = 28
        public static let channelCreate: UInt32 = 6, channelDestroy: UInt32 = 7, channelReplyBytes = 16
        /// TegraGM20BEngineCopy | TegraGM20BEngineCopyOnly
        public static let copyOnlyEngines: UInt32 = 0x8000_0001
        public static let clockAnchors: UInt32 = 0x4341, clockAnchorsReplyBytes = 16
        public static let anchorsFirst = 2048, anchorsBytes = 1024
        public static let promisesFirst = 3136, promiseWords = 32
        /// TegraGM20BFencePageGpuBytes: the GPU maps the page's first bytes at an address aligned to them, so a GPU
        /// address in the page names its byte by its offset from that alignment
        public static let gpuBytes = 4096
    }
}
