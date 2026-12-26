import Foundation
import HWTestCore
import HWTestGPU

/// TegraVIC's kernel-test selector 6 on AppleM2ScalerCSCDriver (debug kernels; a release kernel answers
/// kIOReturnNotPermitted): the IOKit client the app's sandbox admits, so the kernel experiments of other drivers come
/// through it too, told apart by the request's first word (drivers/TegraVIC/TegraVICUserClient.cpp kernelTest).
public enum VICKernelTest {
    static let service = "AppleM2ScalerCSCDriver"
    static let selector: UInt32 = 6
    static let notPermitted = "e00002e2"

    /// The reply's `replyBytes` bytes, or why there are none.
    public static func call(_ request: [UInt8], replyBytes: Int) -> Result<[UInt8], TestFailure> {
        IOKitClient.callExact(service: service, selector: selector, request, replyBytes: replyBytes)
    }

    public static func probe(
        _ request: [UInt8], replyBytes: Int, unavailable: String, judge: ([UInt8]) -> Outcome
    ) -> Outcome {
        switch call(request, replyBytes: replyBytes) {
        case .failure(let failure):
            if failure.description.contains(notPermitted) { return .skip(unavailable) }
            return .fail("probe call: \(failure.description)")
        case .success(let reply):
            return judge(reply)
        }
    }

    /// One connection kept open across calls: what the kernel holds for a connection (forced display traits) lasts
    /// until it closes, or until the process dies.
    public final class Session: @unchecked Sendable {
        let client: IOKitClient

        init(client: IOKitClient) { self.client = client }

        public static func open() -> Result<Session, TestFailure> {
            IOKitClient.open(service: VICKernelTest.service).map(Session.init)
        }

        public func close() { client.close() }

        public func call(_ request: [UInt8], replyBytes: Int) -> Result<[UInt8], TestFailure> {
            client.callExact(VICKernelTest.selector, request, replyBytes: replyBytes)
        }
    }
}
