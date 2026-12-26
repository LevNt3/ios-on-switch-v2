import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import Metal

/// DynamicStrides.swift on the driver, which once refused strides past 4095 (gm20b:draw.stride_twin, its own refusal
/// line, held to none by tools/devicerun refusal.hwtest-m2v): wrong= pixels off the colour (0 on an M4 Max), path=,
/// failed_cbs=.
struct DynamicStridesTest: HWTest {
    let id = "gpu.gm20b.draw_five_dynamic_strides"
    let name = "Five dynamic-stride vertex buffers at strides past 4095 bytes draw on raw"
    let subsystem = Subsystem.metal

    func run(_ context: TestContext) async throws -> Outcome {
        try await FacadeRun.judged(catchErrors: false, checkRaw: false, pathsKey: nil) { gpu, metrics in
            let (wrong, path) = try await DynamicStrides.run(gpu)
            metrics.set("wrong", wrong)
            metrics.set("path", String(path.prefix(80)))
            return [("every pixel at the buffers' colour", wrong == 0), ("on the driver", path == "gm20b")]
        }
    }
}
