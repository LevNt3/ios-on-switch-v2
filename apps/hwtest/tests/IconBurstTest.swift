import CoreGraphics
import Foundation
import HWTestCommon
import HWTestCore
import HWTestKit
import UIKit

struct IconBurstTest: HWTest {
    let id = "system.icon_burst"
    let name = "Concurrent uncached IconServices burst across installed apps"
    let subsystem = Subsystem.system
    var timeout: TimeInterval { 60 }

    static let agentName = "iconservicesagent"
    static let targetRequests = 32
    static let concurrency = 8
    static let burstTimeoutSeconds = 35.0
    static let fallbackBundles = [
        "com.apple.Preferences", "com.apple.mobilecal", "com.apple.mobilesafari", "com.apple.MobileAddressBook",
        "com.apple.mobilemail", "com.apple.MobileSMS", "com.apple.mobileslideshow", "com.apple.mobilenotes",
        "com.apple.reminders", "com.apple.mobiletimer", "com.apple.calculator", "com.apple.weather",
        "com.apple.Maps", "com.apple.Music", "com.apple.tv", "com.apple.AppStore", "com.apple.DocumentsApp",
        "com.apple.iBooks", "com.apple.podcasts", "com.apple.news", "com.apple.stocks", "com.apple.tips",
        "com.apple.VoiceMemos", "com.apple.shortcuts", "com.apple.Home", "com.apple.facetime",
        "com.apple.Passbook", "com.apple.Health", "com.apple.Measure", "com.apple.Magnifier",
        "com.apple.Translate", "com.apple.freeform", "com.apple.findmy", "com.apple.Fitness",
        "com.apple.camera", "com.apple.compass", "com.apple.PhotoBooth", "com.apple.Passwords",
    ]

    struct BurstRequest {
        let bundle: String
        let points: CGFloat
    }

    struct BurstResult {
        let latenciesMs: [Double]
        let rendered: Int
        let placeholders: Int
        let placeholderBundles: [String]
        let blank: Int
        let failed: Int
        let timedOut: Bool
    }

    func run(_ context: TestContext) async throws -> Outcome {
        let scale: CGFloat = await MainActor.run {
            let scene = UIApplication.shared.connectedScenes.compactMap { $0 as? UIWindowScene }.first
            return scene?.screen.scale ?? 2
        }
        let installed = Self.discoverInstalledBundles()
        guard !installed.isEmpty else {
            return .skip("no installed icon-bearing bundles discovered")
        }
        let requests = Self.buildRequests(bundles: installed, target: Self.targetRequests)
        let sizes = Set(requests.map(\.points))
        var placeholderImages: [CGFloat: IconServicesCache.Image] = [:]
        for points in sizes {
            if let placeholder = IconServicesCache.icon(
                IconServicesCache.missingApp, points: points, scale: scale, ignoreCache: true
            ) {
                placeholderImages[points] = placeholder
            }
        }
        guard !placeholderImages.isEmpty else {
            return .skip("IconServices ISIcon API unavailable")
        }

        let pidBefore = Self.agentPID()
        let started = CACurrentMediaTime()
        let result = await Self.runBurst(requests: requests, scale: scale, placeholders: placeholderImages)
        let totalMs = (CACurrentMediaTime() - started) * 1000
        let pidAfter = Self.agentPID()
        let alive = pidAfter != nil
        let restarted = pidBefore != nil && pidAfter != pidBefore

        var metrics = Metrics()
        metrics.set("requests", requests.count)
        metrics.set("installed_bundles", installed.count)
        metrics.set("concurrency", Self.concurrency)
        metrics.set("total_ms", totalMs, digits: 1)
        metrics.set("p50_ms", Stats.percentile(result.latenciesMs, 0.5), digits: 1)
        metrics.set("p99_ms", Stats.percentile(result.latenciesMs, 0.99), digits: 1)
        metrics.set("max_ms", result.latenciesMs.max() ?? 0, digits: 1)
        metrics.set("rendered", result.rendered)
        metrics.set("placeholders", result.placeholders)
        metrics.set("blank", result.blank)
        metrics.set("failed", result.failed)
        metrics.set("agent_alive", alive)
        metrics.set("agent_restarted", restarted)

        let placeholderSample = result.placeholderBundles.prefix(6).joined(separator: ",")
        let placeholderNote = placeholderSample.isEmpty ? "" : " [\(placeholderSample)]"
        return .judged(
            [
                ("burst finished without hanging \(Self.agentName)", !result.timedOut),
                ("zero failed or blank icons (failed=\(result.failed) blank=\(result.blank))", result.failed == 0),
                ("zero placeholder icons (\(result.placeholders)\(placeholderNote))", result.placeholders == 0),
                ("every request rendered (\(result.rendered)/\(requests.count))", result.rendered == requests.count),
                ("\(Self.agentName) stayed alive without restarting", alive && !restarted),
            ],
            metrics
        )
    }

    static func agentPID() -> pid_t? {
        RunningProcesses.pid(named: agentName, in: RunningProcesses.list(sysctl: "kern.proc.all"))
    }

    static func discoverInstalledBundles() -> [String] {
        var found = Set<String>()
        for dir in ["/Applications", "/System/Applications"] {
            guard let entries = try? FileManager.default.contentsOfDirectory(atPath: dir) else { continue }
            for entry in entries where entry.hasSuffix(".app") {
                let plistPath = dir + "/" + entry + "/Info.plist"
                guard let info = NSDictionary(contentsOfFile: plistPath),
                      let bundle = info["CFBundleIdentifier"] as? String,
                      Self.hasDeclaredIcon(info),
                      let proxy = OverlayAppsTest.proxy(bundle),
                      Self.isUserVisibleApp(info: info, proxy: proxy)
                else { continue }
                found.insert(bundle)
            }
        }
        for bundle in fallbackBundles {
            if let proxy = OverlayAppsTest.proxy(bundle), Self.isUserVisibleApp(info: nil, proxy: proxy) {
                found.insert(bundle)
            }
        }
        return found.sorted()
    }

    static func isUserVisibleApp(info: NSDictionary?, proxy: NSObject) -> Bool {
        guard (proxy.value(forKey: "isInstalled") as? Bool) == true else { return false }
        if proxy.responds(to: NSSelectorFromString("applicationType")),
           (proxy.value(forKey: "applicationType") as? String) == "Hidden"
        {
            return false
        }
        if proxy.responds(to: NSSelectorFromString("isLaunchProhibited")),
           (proxy.value(forKey: "isLaunchProhibited") as? Bool) == true
        {
            return false
        }
        if proxy.responds(to: NSSelectorFromString("appTags")),
           let tags = proxy.value(forKey: "appTags") as? [String],
           tags.contains("hidden")
        {
            return false
        }
        guard let info else { return true }
        if let tags = info["SBAppTags"] as? [String], tags.contains("hidden") { return false }
        if (info["UIApplicationIsHidden"] as? Bool) == true { return false }
        if (info["LSUIElement"] as? Bool) == true || (info["LSUIElement"] as? String) == "1" { return false }
        if (info["LSBackgroundOnly"] as? Bool) == true { return false }
        if info["NSExtension"] != nil || info["XPCService"] != nil { return false }
        if info["UIViewService"] != nil || info["UIViewServiceClassName"] != nil || info["ISViewService"] != nil {
            return false
        }
        return true
    }

    static func hasDeclaredIcon(_ info: NSDictionary) -> Bool {
        func hasNonEmptyString(_ value: Any?) -> Bool {
            if let text = value as? String { return !text.isEmpty }
            if let list = value as? [String] { return list.contains { !$0.isEmpty } }
            return false
        }
        if hasNonEmptyString(info["CFBundleIconName"]) || hasNonEmptyString(info["CFBundleIconFile"])
            || hasNonEmptyString(info["CFBundleIconFiles"])
        {
            return true
        }
        for key in ["CFBundleIcons", "CFBundleIcons~ipad"] {
            if let icons = info[key] as? NSDictionary,
               let primary = icons["CFBundlePrimaryIcon"] as? NSDictionary
            {
                if hasNonEmptyString(primary["CFBundleIconName"]) || hasNonEmptyString(primary["CFBundleIconFile"])
                    || hasNonEmptyString(primary["CFBundleIconFiles"])
                {
                    return true
                }
            }
        }
        return false
    }

    static func buildRequests(bundles: [String], target: Int) -> [BurstRequest] {
        var requests = bundles.map { BurstRequest(bundle: $0, points: 68) }
        let extraSizes: [CGFloat] = [40, 28, 60]
        var sizeIndex = 0
        while requests.count < target {
            let size = extraSizes[sizeIndex % extraSizes.count]
            for bundle in bundles where requests.count < target {
                requests.append(BurstRequest(bundle: bundle, points: size))
            }
            sizeIndex += 1
        }
        return requests
    }

    static func runBurst(
        requests: [BurstRequest], scale: CGFloat, placeholders: [CGFloat: IconServicesCache.Image]
    ) async -> BurstResult {
        let state = BurstState(requests: requests, scale: scale, placeholders: placeholders)
        let waiter = Waiter<Bool>()
        let group = DispatchGroup()
        let workers = min(concurrency, requests.count)
        for _ in 0 ..< workers {
            group.enter()
            let thread = Thread {
                state.runWorker()
                group.leave()
            }
            thread.qualityOfService = .userInitiated
            thread.start()
        }
        group.notify(queue: DispatchQueue.global(qos: .userInitiated)) { waiter.resume(true) }
        let completed = await waiter.wait(timeout: burstTimeoutSeconds) == true
        return state.result(timedOut: !completed)
    }

    static func isBlank(_ image: IconServicesCache.Image) -> Bool {
        guard image.rgba.count >= 4 else { return true }
        var anyOpaque = false
        var varies = false
        let r0 = image.rgba[0], g0 = image.rgba[1], b0 = image.rgba[2], a0 = image.rgba[3]
        for offset in stride(from: 0, to: image.rgba.count, by: 4) {
            let r = image.rgba[offset], g = image.rgba[offset + 1]
            let b = image.rgba[offset + 2], a = image.rgba[offset + 3]
            if a > 0 { anyOpaque = true }
            if r != r0 || g != g0 || b != b0 || a != a0 { varies = true }
            if anyOpaque && varies { return false }
        }
        return true
    }
}

private final class BurstState: @unchecked Sendable {
    private let lock = NSLock()
    private let requests: [IconBurstTest.BurstRequest]
    private let scale: CGFloat
    private let placeholders: [CGFloat: IconServicesCache.Image]
    private var nextIndex = 0
    private var latenciesMs: [Double] = []
    private var rendered = 0
    private var placeholderCount = 0
    private var placeholderBundles: [String] = []
    private var blankCount = 0
    private var failedCount = 0

    init(
        requests: [IconBurstTest.BurstRequest], scale: CGFloat, placeholders: [CGFloat: IconServicesCache.Image]
    ) {
        self.requests = requests
        self.scale = scale
        self.placeholders = placeholders
    }

    func runWorker() {
        while let request = popRequest() {
            let t0 = CACurrentMediaTime()
            let image = IconServicesCache.icon(
                .bundle(request.bundle), points: request.points, scale: scale, ignoreCache: true
            )
            let ms = (CACurrentMediaTime() - t0) * 1000
            let isPlaceholder: Bool
            let isBlank: Bool
            if let image {
                isBlank = IconBurstTest.isBlank(image)
                if let placeholder = placeholders[request.points] {
                    isPlaceholder = IconServicesCache.differing(placeholder, image) == 0
                } else {
                    isPlaceholder = false
                }
            } else {
                isBlank = false
                isPlaceholder = false
            }

            lock.lock()
            latenciesMs.append(ms)
            if image == nil {
                failedCount += 1
            } else if isBlank {
                blankCount += 1
                failedCount += 1
            } else if isPlaceholder {
                placeholderCount += 1
                placeholderBundles.append(request.bundle)
            } else {
                rendered += 1
            }
            lock.unlock()
        }
    }

    func result(timedOut: Bool) -> IconBurstTest.BurstResult {
        lock.lock()
        defer { lock.unlock() }
        return IconBurstTest.BurstResult(
            latenciesMs: latenciesMs, rendered: rendered, placeholders: placeholderCount,
            placeholderBundles: placeholderBundles, blank: blankCount, failed: failedCount, timedOut: timedOut
        )
    }

    private func popRequest() -> IconBurstTest.BurstRequest? {
        lock.lock()
        defer { lock.unlock() }
        guard nextIndex < requests.count else { return nil }
        let req = requests[nextIndex]
        nextIndex += 1
        return req
    }
}
