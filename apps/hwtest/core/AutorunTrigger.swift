import Foundation

/// One-shot trigger beside a staged pending report so an automated launch continues that exact run without waiting on
/// the resume sheet. Always removed on read; normal launches see no file.
public enum AutorunTrigger {
    public static let fileName = ".autorun"

    public static func consume(in directory: URL, runID: String) -> Bool {
        let url = directory.appendingPathComponent(fileName)
        guard FileManager.default.fileExists(atPath: url.path) else { return false }
        let raw = try? String(contentsOf: url, encoding: .utf8)
        try? FileManager.default.removeItem(at: url)
        let target = raw?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        return !target.isEmpty && target == runID
    }
}
