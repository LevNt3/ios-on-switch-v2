import Darwin
import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import Metal
import notify
import SwitchCompilerProbe

/// A render state the pack lacks is usable when its creation returns: each salted state (no pack or store holds it
/// before its run) is drawn by the first command buffer after its creation, on the driver, every pixel its colour.
/// Made once by the synchronous form, once by the completion-handler form, and once while the shader compiler dies
/// holding its request (a debug compiler's com.brunostjohn.switch.debug.compiler-dies-at-next-request, its state this
/// app's pid: the compiler dies at this app's next request): the creation completes once launchd's next compiler has
/// made it. No state is returned still being made, and the synchronous creation's state is the compiler's.
struct CompileFirstDrawTest: HWTest {
    let id = "gpu.compile.first_draw"
    let name = "A state the pack lacks draws raw from the first command buffer after its creation"
    let subsystem = Subsystem.metal
    var timeout: TimeInterval { 180 }

    static let size = 16

    func run(_ context: TestContext) async throws -> Outcome {
        let gpu = try FacadeRun.device()
        var metrics = Metrics()
        var checks: [(String, Bool)] = []
        let salt = UInt32.random(in: 1 ... UInt32.max / 4)

        let made = try SaltedCompile.pipeline(gpu, salt: salt)
        if let answer = GM20BFacade.compile(of: made) {
            let madeHow = answer["how"] as? String ?? "?"
            metrics.set("created_how", madeHow)
            checks.append(("created: made by the shader compiler", ["compiled", "joined", "stored"].contains(madeHow)))
        }
        checks += try await drawn(gpu, made, salt: salt, label: "created", &metrics)

        let later = try await gpu.device.makeRenderPipelineState(
            descriptor: try SaltedCompile.descriptor(gpu, salt: salt + 1)
        )
        checks += try await drawn(gpu, later, salt: salt + 1, label: "handler", &metrics)

        var probe = switch_compiler_probe()
        switch_compiler_probe(&probe)
        let generation = probe.generation
        let armed = Self.armCompilerDeath()
        metrics.set("armed", armed ? "yes" : "no")
        checks.append(("the compiler's death armed for this app's next request", armed))
        let survived = try SaltedCompile.pipeline(gpu, salt: salt + 2)
        switch_compiler_probe(&probe)
        if probe.generation > generation {
            do {
                try DeliberateCompilerDeaths.tally.add()
            } catch {
                checks.append(("the death recorded for system.compiler_alive (\(error))", false))
            }
        }
        metrics.set("generations", Int(probe.generation) - Int(generation))
        checks.append(("the compiler died holding the request and the next one made it", probe.generation > generation))
        if let answer = GM20BFacade.compile(of: survived) {
            metrics.set("killed_how", answer["how"] as? String ?? "?")
            metrics.set("killed_wait_ms", Double((answer["wait_us"] as? NSNumber)?.intValue ?? 0) / 1000, digits: 1)
        }
        checks += try await drawn(gpu, survived, salt: salt + 2, label: "killed", &metrics)

        let paths = gpu.paths.paths.keys.sorted()
        metrics.set("paths", paths.joined(separator: ","))
        checks.append(("every command buffer on the driver", paths == ["gm20b"]))
        return .judged(checks, metrics, proof: "salt \(salt)")
    }

    /// The debug compiler's death at this process's next request: the name's notify state is the pid it dies for, which
    /// the compiler reads as it takes each request
    static func armCompilerDeath() -> Bool {
        var token: Int32 = 0
        guard
            notify_register_check("com.brunostjohn.switch.debug.compiler-dies-at-next-request", &token)
            == NOTIFY_STATUS_OK
        else { return false }
        defer { notify_cancel(token) }
        return notify_set_state(token, UInt64(getpid())) == NOTIFY_STATUS_OK
    }

    /// The state drawn by the first command buffer after its creation, read back: salted_fragment's colour everywhere
    func drawn(
        _ gpu: GPU, _ state: MTLRenderPipelineState, salt: UInt32, label: String, _ metrics: inout Metrics
    ) async throws -> [(String, Bool)] {
        let target = try gpu.texture(.bgra8Unorm, Self.size, Self.size)
        let timing = try await gpu.run { commands in
            let encoder = commands.makeRenderCommandEncoder(descriptor: GPU.pass(target))!
            GPU.drawQuad(encoder, pipeline: state)
            encoder.endEncoding()
        }
        let bytes = try await gpu.read(target, bytesPerPixel: 4)
        let want: [UInt8] = [64, UInt8((salt >> 8) & 0xff), UInt8(salt & 0xff), 255]
        let wrong = (0 ..< (Self.size * Self.size)).filter {
            Array(bytes.pixel($0 % Self.size, $0 / Self.size, width: Self.size)) != want
        }.count
        metrics.set(label + "_path", timing.path)
        metrics.set(label + "_wrong", wrong)
        return [
            ("\(label): its first command buffer on the driver", timing.path == "gm20b"),
            ("\(label): every pixel its colour", wrong == 0),
        ]
    }
}

/// The compiler deaths a test caused on purpose this boot, which system.compiler_alive counts as no loss. On the card,
/// so a Run All resumed after the app's process ended still counts the deaths its earlier process caused.
enum DeliberateCompilerDeaths {
    static var tally: BootTally {
        BootTally(url: AppFiles.working.appendingPathComponent("compiler-deaths"), boot: DeviceInfo.bootUUID)
    }
}
