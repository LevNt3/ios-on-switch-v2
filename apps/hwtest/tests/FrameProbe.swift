import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import Metal
import QuartzCore
import UIKit

/// A small CAMetalLayer that presents a cleared drawable at every frame of a display link on a thread of its own, so it
/// keeps presenting while a test's main thread is busy or blocked, and keeps each drawable's commit and presented time
/// (CACurrentMediaTime's clock; 0: not shown). Its presented times are the compositor's and the display's frames.
public final class FrameProbe: NSObject, @unchecked Sendable {
    public struct Frame {
        public let committed: Double
        public var presented: Double
    }

    public let layer = CAMetalLayer()
    private let queue: MTLCommandQueue?
    private let lock = NSLock()
    private var frames: [Frame] = []
    private var pending = 0
    private var generation: UInt64 = 0
    private var drained: Waiter<Bool>?
    private var link: CADisplayLink?
    private var thread: Thread?
    private var level = 0
    private var stopped = Waiter<Bool>()

    @MainActor
    public init(frame: CGRect) {
        let device = MTLCreateSystemDefaultDevice()
        queue = device?.makeCommandQueue()
        layer.device = device
        layer.pixelFormat = .bgra8Unorm
        layer.framebufferOnly = true
        layer.frame = frame
        layer.contentsScale = UIScreen.main.scale
    }

    /// Starts the probe's thread, which presents from its next display-link frame on; again after `stop`, the frames
    /// kept. QuartzCore finishes the first drawable a layer presents after a second with no presented report at once,
    /// with no presented time (24B119 layer_private_present_impl), so a restart's first frame has none.
    public func start() {
        lock.lock()
        generation &+= 1
        pending = 0
        drained = nil
        lock.unlock()
        let stopped = Waiter<Bool>()
        self.stopped = stopped
        let thread = Thread { [self] in run(stopped) }
        thread.qualityOfService = .userInteractive
        thread.name = "FrameProbe"
        self.thread = thread
        thread.start()
    }

    /// Ends the probe's display link, waits for its thread to leave its run loop, and briefly drains in-flight
    /// presented handlers so the last committed drawables record their presented timestamps.
    public func stop() async {
        guard let thread else { return }
        self.thread = nil
        perform(#selector(end), on: thread, with: nil, waitUntilDone: false)
        _ = await stopped.wait(timeout: 2)
        if let waiter = makeDrainWaiter() {
            _ = await waiter.wait(timeout: 0.25)
            clearDrainWaiter(waiter)
        }
    }

    private func makeDrainWaiter() -> Waiter<Bool>? {
        lock.lock()
        defer { lock.unlock() }
        guard pending > 0 else { return nil }
        let waiter = Waiter<Bool>()
        drained = waiter
        return waiter
    }

    private func clearDrainWaiter(_ waiter: Waiter<Bool>) {
        lock.lock()
        defer { lock.unlock() }
        if drained === waiter {
            drained = nil
        }
    }

    /// Every frame since `start`, in commit order.
    public var all: [Frame] {
        lock.lock()
        defer { lock.unlock() }
        return frames
    }

    /// The presented times of the frames committed in [from, to] (0 for a frame not shown).
    public func presented(from: Double, to: Double) -> [Double] {
        all.filter { $0.committed >= from && $0.committed <= to }.map(\.presented)
    }

    /// When the first frame committed at or after `time` was shown (0: not shown, or none committed yet).
    public func shown(after time: Double) -> Double {
        all.first { $0.committed >= time }?.presented ?? 0
    }

    private func run(_ stopped: Waiter<Bool>) {
        let link = CADisplayLink(target: self, selector: #selector(tick))
        link.preferredFrameRateRange = CAFrameRateRange(minimum: 60, maximum: 60, preferred: 60)
        link.add(to: .current, forMode: .default)
        self.link = link
        CFRunLoopRun()
        stopped.resume(true)
    }

    @objc private func end() {
        link?.invalidate()
        link = nil
        CFRunLoopStop(CFRunLoopGetCurrent())
    }

    @objc private func tick(_ link: CADisplayLink) {
        guard let queue, let drawable = layer.nextDrawable(), let commands = queue.makeCommandBuffer() else { return }
        level = (level + 1) % 60
        let pass = MTLRenderPassDescriptor()
        pass.colorAttachments[0].texture = drawable.texture
        pass.colorAttachments[0].loadAction = .clear
        let value = Double(level) / 60
        pass.colorAttachments[0].clearColor = MTLClearColor(red: value, green: 0.5, blue: 1 - value, alpha: 1)
        pass.colorAttachments[0].storeAction = .store
        commands.makeRenderCommandEncoder(descriptor: pass)?.endEncoding()
        lock.lock()
        let index = frames.count
        let gen = generation
        frames.append(Frame(committed: CACurrentMediaTime(), presented: 0))
        pending += 1
        lock.unlock()
        drawable
            .addPresentedHandler { [weak self] shown in self?.shown(index, generation: gen, at: shown.presentedTime) }
        commands.present(drawable)
        commands.commit()
    }

    private func shown(_ index: Int, generation gen: UInt64, at time: Double) {
        var waiter: Waiter<Bool>?
        lock.lock()
        frames[index].presented = time
        if gen == generation, pending > 0 {
            pending -= 1
            if pending == 0 {
                waiter = drained
                drained = nil
            }
        }
        lock.unlock()
        waiter?.resume(true)
    }

    @MainActor
    public static func corner(in bounds: CGRect, on stage: UIView) -> FrameProbe {
        let probe = FrameProbe(frame: CGRect(x: bounds.width - 58, y: 10, width: 48, height: 48))
        stage.layer.addSublayer(probe.layer)
        return probe
    }

    public func presentIntervals(from start: Double, to end: Double) -> [Double] {
        Stats.intervalsMs(from: presented(from: start, to: end))
    }

    public func firstPresented(after time: Double) -> Double {
        all.first { $0.committed >= time && $0.presented > 0 }?.presented ?? 0
    }
}

@MainActor
public final class ProbedLinkDriver: NSObject {
    public let probe: FrameProbe
    private let onTick: (CADisplayLink, Int) -> Void
    private var link: CADisplayLink?
    private var frame = 0

    public init(stage: UIView, onTick: @escaping (CADisplayLink, Int) -> Void) {
        probe = FrameProbe.corner(in: stage.screenBounds, on: stage)
        self.onTick = onTick
        super.init()
    }

    public func start() {
        probe.start()
        link = CADisplayLink.make60Hz(target: self, selector: #selector(tick))
    }

    public func stop() async {
        link?.invalidate()
        link = nil
        await probe.stop()
    }

    public func presentIntervals(from start: Double, to end: Double) -> [Double] {
        probe.presentIntervals(from: start, to: end)
    }

    @objc private func tick(_ link: CADisplayLink) {
        frame += 1
        onTick(link, frame)
    }
}

extension UIVisualEffect {
    public static func glassOrBlur(blurStyle: UIBlurEffect.Style = .regular) -> UIVisualEffect {
        if #available(iOS 26.0, *) { return UIGlassEffect(style: .regular) }
        return UIBlurEffect(style: blurStyle)
    }
}

extension CADisplayLink {
    @MainActor
    public static func make60Hz(target: Any, selector: Selector) -> CADisplayLink {
        let link = CADisplayLink(target: target, selector: selector)
        link.preferredFrameRateRange = CAFrameRateRange(minimum: 60, maximum: 60, preferred: 60)
        link.add(to: .main, forMode: .common)
        return link
    }
}

extension UIView {
    @MainActor
    public var screenBounds: CGRect {
        let scene = UIApplication.shared.connectedScenes.compactMap { $0 as? UIWindowScene }.first
        return window?.windowScene?.screen.bounds ?? scene?.screen.bounds ?? bounds
    }

    @MainActor
    public var screenScale: CGFloat {
        let scene = UIApplication.shared.connectedScenes.compactMap { $0 as? UIWindowScene }.first
        return window?.windowScene?.screen.scale ?? scene?.screen.scale ?? traitCollection.displayScale
    }
}

extension CAMetalLayer {
    @MainActor
    public static func fullScreen(device: MTLDevice?, on stage: UIView) -> CAMetalLayer {
        let layer = CAMetalLayer()
        layer.device = device
        layer.pixelFormat = .bgra8Unorm
        layer.framebufferOnly = true
        layer.frame = stage.screenBounds
        layer.contentsScale = stage.screenScale
        stage.layer.addSublayer(layer)
        return layer
    }
}

extension CALayer {
    @MainActor
    public static func spinner(
        frame: CGRect = CGRect(x: 20, y: 20, width: 80, height: 80),
        color: UIColor,
        on stage: UIView
    ) -> CALayer {
        let spinner = CALayer()
        spinner.frame = frame
        spinner.backgroundColor = color.cgColor
        let spin = CABasicAnimation(keyPath: "transform.rotation.z")
        spin.fromValue = 0
        spin.toValue = 2 * Double.pi
        spin.duration = 1
        spin.repeatCount = .infinity
        spinner.add(spin, forKey: "spin")
        stage.layer.addSublayer(spinner)
        return spinner
    }
}
