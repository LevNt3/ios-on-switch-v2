import Darwin
import HWTestCore

/// A kernel sysctl the app reads, or why it could not: the sandbox denies the app's reads of some kern.* names (EPERM),
/// which is not the same finding as a kernel that lacks them (ENOENT).
public enum KernelSysctl {
    public enum Read<Value> {
        case value(Value)
        case failed(Int32)

        public var error: Int32 {
            if case .failed(let error) = self { return error }
            return 0
        }
    }

    public static func integer<T: FixedWidthInteger>(_ name: String, as type: T.Type) -> Read<T> {
        var value: T = 0
        var size = MemoryLayout<T>.size
        return sysctlbyname(name, &value, &size, nil, 0) == 0 ? .value(value) : .failed(errno)
    }

    public static func string(_ name: String) -> Read<String> {
        var size = 0
        guard sysctlbyname(name, nil, &size, nil, 0) == 0 else { return .failed(errno) }
        var bytes = [CChar](repeating: 0, count: max(size, 1))
        guard sysctlbyname(name, &bytes, &size, nil, 0) == 0 else { return .failed(errno) }
        return .value(String(cString: bytes))
    }

    /// "eperm", "enoent" or "errno<N>": the metric value of a failed read.
    public static func code(_ error: Int32) -> String {
        switch error {
        case EPERM: return "eperm"
        case ENOENT: return "enoent"
        default: return "errno\(error)"
        }
    }

    public static func isReleaseKernel() -> Bool {
        if case .value(let version) = string("kern.version") {
            return version.contains("/RELEASE_")
        }
        return false
    }

    /// The skip text for names the app could not read.
    public static func unreadable(_ names: String, _ error: Int32, flag: String? = nil) -> String {
        if error == EPERM {
            return "the sandbox denies the app's read of \(names) (EPERM)"
        }
        if error == ENOENT {
            if let flag, !isReleaseKernel() {
                return "the kernel has no \(names) (build with \(flag))"
            }
            return "the kernel has no \(names) (ENOENT: a release kernel)"
        }
        return "\(names) unreadable (errno \(error))"
    }

    public static func totals(_ names: [String], key: (String) -> String) -> (values: [String: Int], unread: Int32) {
        var values: [String: Int] = [:]
        var unread: Int32 = 0
        for name in names {
            switch integer(key(name), as: Int32.self) {
            case .value(let value): values[name] = Int(value)
            case .failed(let error): if unread == 0 { unread = error }
            }
        }
        return (values, unread)
    }

    public static func trigger(_ name: String, value: Int32 = 1) -> Read<String> {
        var input = value
        guard sysctlbyname(name, nil, nil, &input, MemoryLayout<Int32>.size) == 0 else {
            return .failed(errno)
        }
        return string(name)
    }

    public static func triggered(
        _ name: String, value: Int32 = 1, flag: String? = nil, _ judge: (String) -> Outcome
    ) -> Outcome {
        switch trigger(name, value: value) {
        case .value(let line): return judge(line)
        case .failed(let error): return skipOutcome(name, error, flag: flag)
        }
    }

    public static func skipOutcome(
        _ names: String, _ unread: Int32, flag: String? = nil, metrics: Metrics = Metrics()
    ) -> Outcome {
        var metrics = metrics
        metrics.set("sysctl", code(unread))
        return .skip(unreadable(names, unread, flag: flag), metrics)
    }

    public static let suspendStatus = "kern.switch_suspend_status"

    public static func withSuspendStatus(_ body: (PowerSuspendStatus) async throws -> Outcome) async throws -> Outcome {
        let read = string(suspendStatus)
        guard case .value(let line) = read else {
            return skipOutcome(suspendStatus, read.error)
        }
        guard let status = PowerSuspendStatus.parse(line) else {
            return .fail("unparseable \(suspendStatus): \(line)")
        }
        return try await body(status)
    }

    public static func statsSkip(_ what: String, flag: String) -> String {
        isReleaseKernel() ? "no \(what): a release kernel" : "no \(what) (build with \(flag))"
    }
}
