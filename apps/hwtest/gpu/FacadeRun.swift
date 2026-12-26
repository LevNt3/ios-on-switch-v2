import Foundation
import HWTestCore
import Metal

public enum FacadeRun {
    public static func device() throws -> GPU {
        let gpu = try GPU.make()
        let kind = GM20BFacade.kind(of: gpu.device)
        guard kind == "gm20b" else { throw TestSkip("the default device is not the facade (\(kind))") }
        return gpu
    }

    public static func caLibrary(on gpu: GPU) throws -> MTLLibrary {
        do {
            return try gpu.device.makeLibrary(URL: CAState.library)
        } catch {
            throw TestSkip("no QuartzCore library here (\(GPU.describe(error)))")
        }
    }

    public static func judged(
        catchErrors: Bool = false,
        checkRaw: Bool = true,
        pathsKey: String? = "paths",
        mergeCounters: Bool = true,
        expecting: [String: Int] = [:],
        fitLogLimit: Int? = nil,
        fitLogKeeping: Set<String> = ["paths", "failed_cbs"],
        _ body: (GPU, inout Metrics, inout [(String, Bool)]) async throws -> Void
    ) async throws -> Outcome {
        let gpu: GPU
        do {
            gpu = try device()
        } catch let skip as TestSkip {
            return .skip(skip.description, skip.metrics)
        }
        let before = GM20BFacade.counters(of: gpu.device)
        var metrics = Metrics()
        var checks: [(String, Bool)] = []
        do {
            try await body(gpu, &metrics, &checks)
        } catch let skip as TestSkip {
            return .skip(skip.description, skip.metrics)
        } catch {
            if catchErrors {
                checks.append(("\(GPU.describe(error))", false))
            } else {
                throw error
            }
        }
        return finish(
            gpu, before: before, metrics: metrics, checks: checks,
            checkRaw: checkRaw, pathsKey: pathsKey, mergeCounters: mergeCounters, expecting: expecting,
            fitLogLimit: fitLogLimit, fitLogKeeping: fitLogKeeping
        )
    }

    public static func judged(
        catchErrors: Bool = true,
        checkRaw: Bool = true,
        pathsKey: String? = "paths",
        mergeCounters: Bool = true,
        expecting: [String: Int] = [:],
        fitLogLimit: Int? = nil,
        fitLogKeeping: Set<String> = ["paths", "failed_cbs"],
        _ body: (GPU, inout Metrics) async throws -> [(String, Bool)]
    ) async throws -> Outcome {
        try await judged(
            catchErrors: catchErrors, checkRaw: checkRaw, pathsKey: pathsKey, mergeCounters: mergeCounters,
            expecting: expecting, fitLogLimit: fitLogLimit, fitLogKeeping: fitLogKeeping
        ) { gpu, metrics, checks in
            checks = try await body(gpu, &metrics)
        }
    }

    public static func finish(
        _ gpu: GPU, before: [String: Int], metrics: Metrics, checks: [(String, Bool)],
        checkRaw: Bool = true, pathsKey: String? = "paths", mergeCounters: Bool = true,
        expecting: [String: Int] = [:], fitLogLimit: Int? = nil,
        fitLogKeeping: Set<String> = ["paths", "failed_cbs"]
    ) -> Outcome {
        var metrics = metrics
        var checks = checks
        if let pathsKey { metrics.set(pathsKey, gpu.paths.isEmpty ? "-" : gpu.paths.text) }
        let counted = GM20BFacade.counters(of: gpu.device)
        if mergeCounters { metrics.merge(PathTally.counterMetrics(before: before, after: counted)) }
        if checkRaw { checks.append(("every command buffer on the driver", gpu.paths.offRaw.isEmpty)) }
        checks.append(
            FailedCounts.judged(before: before, after: counted, expecting: expecting, own: gpu.paths, &metrics)
        )
        if let fitLogLimit { metrics.fitLog(within: fitLogLimit, keeping: fitLogKeeping) }
        return .judged(checks, metrics, proof: gpu.proof)
    }

    public static func checked(
        _ body: (GPU, inout Metrics, inout [String]) async throws -> Void
    ) async throws -> Outcome {
        let gpu: GPU
        do {
            gpu = try device()
        } catch let skip as TestSkip {
            return .skip(skip.description, skip.metrics)
        }
        let before = GM20BFacade.counters(of: gpu.device)
        var metrics = Metrics()
        var wrong: [String] = []
        try await body(gpu, &metrics, &wrong)
        let failed = FailedCounts.judged(
            before: before, after: GM20BFacade.counters(of: gpu.device), own: gpu.paths, &metrics
        )
        if !failed.1 { wrong.append(failed.0) }
        return wrong.isEmpty ? .pass(metrics) : .fail(wrong.joined(separator: ","), metrics)
    }
}
