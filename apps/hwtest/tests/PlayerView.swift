import AVFoundation
import CoreMedia
import CoreVideo
import HWTestCore
import HWTestKit
import HWTestVideo
import IOSurface
import UIKit

public final class PlayerView: UIView {
    override public class var layerClass: AnyClass { AVPlayerLayer.self }
    public var playerLayer: AVPlayerLayer { layer as! AVPlayerLayer }

    public static func playToEnd(
        _ context: TestContext,
        clip: Clip,
        fullScreen: Bool = false,
        timeoutSeconds: Double? = nil,
        clearAfter: Bool = false,
        frame: @escaping @MainActor @Sendable (CGRect) -> CGRect = { $0 },
        autoresizing: UIView.AutoresizingMask = [.flexibleWidth, .flexibleHeight]
    ) async throws -> (finished: Bool, item: AVPlayerItem) {
        let asset = AVURLAsset(url: context.media.appendingPathComponent(clip.file))
        let waitSeconds: Double
        if let timeoutSeconds {
            waitSeconds = timeoutSeconds
        } else {
            let duration = try await asset.load(.duration)
            waitSeconds = duration.seconds + 15
        }
        let (item, player) = await MainActor.run { () -> (AVPlayerItem, AVPlayer) in
            let item = AVPlayerItem(asset: asset)
            return (item, AVPlayer(playerItem: item))
        }
        await context.onStage(fullScreen: fullScreen) { stage in
            let view = PlayerView(frame: frame(stage.bounds))
            view.autoresizingMask = autoresizing
            view.playerLayer.player = player
            view.playerLayer.videoGravity = .resizeAspect
            stage.addSubview(view)
        }
        let finished = await playItemToEnd(item, on: player, timeout: waitSeconds)
        if clearAfter { await context.clearStage() }
        return (finished, item)
    }

    public static func playItemToEnd(_ item: AVPlayerItem, on player: AVPlayer, timeout: TimeInterval) async -> Bool {
        let ended = Waiter<Bool>()
        let observer = NotificationCenter.default.addObserver(
            forName: .AVPlayerItemDidPlayToEndTime, object: item, queue: .main
        ) { _ in ended.resume(true) }
        defer { NotificationCenter.default.removeObserver(observer) }
        await MainActor.run { player.play() }
        let finished = await ended.wait(timeout: timeout)
        await MainActor.run { player.pause() }
        return finished == true
    }
}

@MainActor
public final class YCbCrSampleRun {
    public let layer = AVSampleBufferDisplayLayer()
    public private(set) var buffers: [CVPixelBuffer] = []
    private var format: CMVideoFormatDescription?

    public init(lumas: [Int32], width: Int = 1280, height: Int = 720, alignment: Int? = nil) {
        var attributes: [CFString: Any] = [
            kCVPixelBufferIOSurfacePropertiesKey: [:] as CFDictionary,
        ]
        if let alignment {
            attributes[kCVPixelBufferBytesPerRowAlignmentKey] = alignment
            attributes[kCVPixelBufferPlaneAlignmentKey] = alignment
        }
        for luma in lumas {
            var buffer: CVPixelBuffer?
            CVPixelBufferCreate(
                nil, width, height, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, attributes as CFDictionary, &buffer
            )
            guard let buffer else { continue }
            CVBufferSetAttachment(
                buffer, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2, .shouldPropagate
            )
            CVPixelBufferLockBaseAddress(buffer, [])
            for plane in 0 ..< 2 {
                guard let base = CVPixelBufferGetBaseAddressOfPlane(buffer, plane) else { continue }
                let bytes =
                    CVPixelBufferGetBytesPerRowOfPlane(buffer, plane) * CVPixelBufferGetHeightOfPlane(buffer, plane)
                memset(base, plane == 0 ? luma : 128, bytes)
            }
            CVPixelBufferUnlockBaseAddress(buffer, [])
            buffers.append(buffer)
        }
        if let first = buffers.first {
            CMVideoFormatDescriptionCreateForImageBuffer(
                allocator: nil, imageBuffer: first, formatDescriptionOut: &format
            )
        }
        layer.videoGravity = .resizeAspect
    }

    public var surfaceIDs: [UInt32] {
        buffers.compactMap { CVPixelBufferGetIOSurface($0).map { IOSurfaceGetID($0.takeUnretainedValue()) } }
    }

    public func enqueue(_ index: Int, frame: Int) {
        guard let format, index < buffers.count else { return }
        var timing = CMSampleTimingInfo(
            duration: CMTime(value: 1, timescale: 30),
            presentationTimeStamp: CMTime(value: Int64(frame), timescale: 30), decodeTimeStamp: .invalid
        )
        var sample: CMSampleBuffer?
        CMSampleBufferCreateReadyWithImageBuffer(
            allocator: nil, imageBuffer: buffers[index], formatDescription: format, sampleTiming: &timing,
            sampleBufferOut: &sample
        )
        guard let sample else { return }
        if let attachments = CMSampleBufferGetSampleAttachmentsArray(sample, createIfNecessary: true),
           CFArrayGetCount(attachments) > 0
        {
            let dictionary = unsafeBitCast(CFArrayGetValueAtIndex(attachments, 0), to: CFMutableDictionary.self)
            CFDictionarySetValue(
                dictionary, Unmanaged.passUnretained(kCMSampleAttachmentKey_DisplayImmediately).toOpaque(),
                Unmanaged.passUnretained(kCFBooleanTrue).toOpaque()
            )
        }
        layer.sampleBufferRenderer.enqueue(sample)
    }

    public func inUse(_ index: Int) -> Bool {
        guard index < buffers.count, let surface = CVPixelBufferGetIOSurface(buffers[index]) else { return false }
        return IOSurfaceIsInUse(surface.takeUnretainedValue())
    }
}
