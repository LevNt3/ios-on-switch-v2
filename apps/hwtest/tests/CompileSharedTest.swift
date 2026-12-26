import CryptoKit
import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import Metal

enum SaltedCompile {
    static func constants(_ salt: UInt32) -> MTLFunctionConstantValues {
        var value = salt
        let constants = MTLFunctionConstantValues()
        constants.setConstantValue(&value, type: .uint, index: 0)
        return constants
    }

    static func descriptor(
        _ gpu: GPU, salt: UInt32, fragment: String = "salted_fragment", format: MTLPixelFormat = .bgra8Unorm,
        configure: (MTLRenderPipelineDescriptor) -> Void = { _ in }
    ) throws -> MTLRenderPipelineDescriptor {
        let descriptor = MTLRenderPipelineDescriptor()
        descriptor.vertexFunction = gpu.library.makeFunction(name: "quad_vertex")
        descriptor.fragmentFunction = try gpu.library.makeFunction(name: fragment, constantValues: constants(salt))
        descriptor.colorAttachments[0].pixelFormat = format
        configure(descriptor)
        return descriptor
    }

    static func pipeline(
        _ gpu: GPU, salt: UInt32, fragment: String = "salted_fragment", format: MTLPixelFormat = .bgra8Unorm,
        configure: (MTLRenderPipelineDescriptor) -> Void = { _ in }
    ) throws -> MTLRenderPipelineState {
        try gpu.device.makeRenderPipelineState(
            descriptor: try descriptor(gpu, salt: salt, fragment: fragment, format: format, configure: configure)
        )
    }

    static func runKernel(_ gpu: GPU, salt: UInt32) async throws -> Int {
        let function = try await gpu.library.makeFunction(name: "salted_kernel", constantValues: constants(salt))
        let state = try await gpu.device.makeComputePipelineState(function: function)
        let count = 1024
        let data = try gpu.buffer(count * 4)
        try await gpu.run { commands in
            let encoder = commands.makeComputeCommandEncoder()!
            encoder.setComputePipelineState(state)
            encoder.setBuffer(data, offset: 0, index: 0)
            encoder.dispatchThreads(
                MTLSize(width: count, height: 1, depth: 1),
                threadsPerThreadgroup: MTLSize(width: 64, height: 1, depth: 1)
            )
            encoder.endEncoding()
        }
        let values = data.contents().bindMemory(to: UInt32.self, capacity: count)
        return (0 ..< count).filter { values[$0] != UInt32($0) ^ salt }.count
    }
}

/// The system shader compiler's store (drivers/TegraGM20BMetal/compiler) across requesters and processes. Each run salts a
/// render state and a kernel no pack or store holds yet. Two threads that create the state at once get it from one
/// compile; the state the previous run salted comes from the store with no request at all (that run was another process,
/// maybe another boot, of the same store); a creation on the main thread sleeps while the compiler compiles it, its worker
/// at the main thread's class.
struct CompileSharedTest: HWTest {
    let id = "gpu.compile.shared"
    let name = "States the pack lacks compiled once for every process and boot, never on a UI thread"
    let subsystem = Subsystem.metal
    var timeout: TimeInterval { 180 }

    static let saltKey = "gpu.compile.shared.salt"
    static let storeKey = "gpu.compile.shared.store"

    static func libraryDigest() -> String {
        guard let url = Bundle.main.url(forResource: "default", withExtension: "metallib"),
              let data = try? Data(contentsOf: url, options: .mappedIfSafe)
        else { return "" }
        return SHA256.hash(data: data).prefix(8).map { String(format: "%02x", $0) }.joined()
    }

    func run(_ context: TestContext) async throws -> Outcome {
        let gpu = try FacadeRun.device()
        var metrics = Metrics()
        var checks: [(String, Bool)] = []

        let store = GM20BFacade.compilerStore(of: gpu.device) ?? ""
        let library = Self.libraryDigest()
        let identity = library.isEmpty ? store : "\(store):\(library)"
        metrics.set("store", store.isEmpty ? "none" : String(store.prefix(16)))
        checks.append(("the process maps the shader compiler's store", !store.isEmpty))
        let previousStore = UserDefaults.standard.string(forKey: Self.storeKey)
        if let previous = UserDefaults.standard.object(forKey: Self.saltKey) as? Int, previousStore == identity {
            let again = try CompileAnswerLatencyTest.Account(of: try SaltedCompile.pipeline(
                gpu,
                salt: UInt32(previous)
            ))
            metrics.set("relaunch_how", again.how)
            checks.append(("the previous run's state came from the store with no request", again.how == "store"))
        } else {
            metrics.set("relaunch_how", "first_run_of_this_store")
        }

        let salt = UInt32.random(in: 1 ... UInt32.max)
        UserDefaults.standard.set(Int(salt), forKey: Self.saltKey)
        UserDefaults.standard.set(identity, forKey: Self.storeKey)
        let pair = try await together(gpu, salt: salt)
        let compiled = pair.filter { $0.how == "compiled" }.count
        let shared = pair.filter { ["joined", "stored", "table", "store"].contains($0.how) }.count
        metrics.set("first_how", pair[0].how)
        metrics.set("second_how", pair[1].how)
        checks.append(("two requesters: one compile, the other shares it", compiled == 1 && shared == 1))

        let mainSalt = salt ^ 0x5a5a_5a5a
        let main = try await MainActor.run {
            try CompileAnswerLatencyTest.Account(of: try SaltedCompile.pipeline(gpu, salt: mainSalt))
        }
        metrics.set("main_how", main.how)
        metrics.set("main_wait_ms", Double(main.us["wait_us"] ?? 0) / 1000, digits: 1)
        metrics.set("main_qos", String(format: "0x%x", main.us["qos"] ?? 0))
        metrics.set("compiler_class", main.us["ran_class"] ?? 0)
        checks.append(("the main thread's state was compiled by the compiler", main.how == "compiled"))
        checks.append(("at the main thread's class", (main.us["ran_class"] ?? 0) == 4))

        let wrong = try await SaltedCompile.runKernel(gpu, salt: salt)
        metrics.set("kernel_wrong", wrong)
        checks.append(("the salted kernel's every element exact", wrong == 0))

        return .judged(checks, metrics, proof: "salt \(salt)").onRawPath(gpu)
    }

    /// The same state created on two threads released together
    func together(_ gpu: GPU, salt: UInt32) async throws -> [CompileAnswerLatencyTest.Account] {
        let start = DispatchSemaphore(value: 0)
        let results = Results()
        let group = DispatchGroup()
        for slot in 0 ..< 2 {
            group.enter()
            DispatchQueue.global(qos: .userInitiated).async {
                start.wait()
                results.set(
                    slot,
                    Result { try CompileAnswerLatencyTest.Account(of: try SaltedCompile.pipeline(gpu, salt: salt)) }
                )
                group.leave()
            }
        }
        start.signal()
        start.signal()
        await withCheckedContinuation { continuation in group.notify(queue: .global()) { continuation.resume() } }
        return try results.all()
    }

    final class Results: @unchecked Sendable {
        private let lock = NSLock()
        private var made: [Int: Result<CompileAnswerLatencyTest.Account, Error>] = [:]

        func set(_ slot: Int, _ result: Result<CompileAnswerLatencyTest.Account, Error>) {
            lock.withLock { made[slot] = result }
        }

        func all() throws -> [CompileAnswerLatencyTest.Account] {
            try lock.withLock { try (0 ..< 2).map { try made[$0]!.get() } }
        }
    }
}
