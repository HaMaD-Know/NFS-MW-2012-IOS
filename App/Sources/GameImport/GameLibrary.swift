import CryptoKit
import Foundation

/// "Import Your Game" (Milestone G1, BYOG_DESIGN.md). The user picks their own game folder with
/// the iPadOS Files picker; the app keeps a security-scoped bookmark to it ("use in place") and
/// checks it with GameCheck.c. The app only reads the folder: it never changes, copies or
/// uploads the user's files.
///
/// No edition has a real manifest yet (that needs the owner's own copy, Milestone G2), so a real
/// copy can be identified but not yet checked for completeness. For testing, "Make test game
/// folder" writes a synthetic folder (no game content) and a test manifest into Documents.
final class GameLibrary: ObservableObject {
    static let shared = GameLibrary()

    enum Phase: Equatable {
        case noGame
        case verifying
        case result(state: Int32)
        case needsAttention(String)
    }

    @Published private(set) var phase: Phase = .noGame
    @Published private(set) var title = "No game chosen"
    @Published private(set) var message = "Choose the folder that holds your own copy's default.xex."
    @Published private(set) var details: [String] = []
    @Published private(set) var folderName = ""
    @Published private(set) var testManifestActive = false

    private let bookmarkKey = "gameFolderBookmark"
    private let kindKey = "gameSourceIsImage"  // true: the bookmark is a disc image, not a folder
    private let queue = DispatchQueue(label: "game-import", qos: .userInitiated)

    private var documents: URL {
        FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
    }
    private var testRoot: URL { documents.appendingPathComponent("ImportTest", isDirectory: true) }
    private var testManifest: URL { testRoot.appendingPathComponent("test-manifest.txt") }

    private init() {}

    var busy: Bool { phase == .verifying }

    // MARK: Choosing and restoring

    /// Called with the folder the Files picker returned.
    func choseFolder(_ url: URL) { chose(url, image: false) }

    /// Called with the file the Files picker returned for "Choose Disc Image". The image is read
    /// in place, never extracted or copied.
    func choseImage(_ url: URL) { chose(url, image: true) }

    private func chose(_ url: URL, image: Bool) {
        let access = url.startAccessingSecurityScopedResource()
        defer { if access { url.stopAccessingSecurityScopedResource() } }
        do {
            let bookmark = try url.bookmarkData(options: [], includingResourceValuesForKeys: nil, relativeTo: nil)
            UserDefaults.standard.set(bookmark, forKey: bookmarkKey)
            UserDefaults.standard.set(image, forKey: kindKey)
            log("Chose \(image ? "disc image" : "folder") \"\(url.lastPathComponent)\" (bookmark saved, used in place)")
        } catch {
            log("Could not remember the \(image ? "disc image" : "folder"): \(error.localizedDescription)")
        }
        verify(url, full: true)
    }

    private var sourceIsImage: Bool { UserDefaults.standard.bool(forKey: kindKey) }

    /// At launch: find the remembered folder again and run the quick check.
    func restore() {
        refreshTestManifest()
        guard let url = resolveBookmark() else { return }
        verify(url, full: false)
    }

    func verifyAgain() {
        refreshTestManifest()
        guard let url = resolveBookmark() else { return }
        verify(url, full: true)
    }

    /// Forgets the remembered folder. The user's files are not touched.
    func forget() {
        UserDefaults.standard.removeObject(forKey: bookmarkKey)
        UserDefaults.standard.removeObject(forKey: kindKey)
        log("Forgot the game folder or image (the files themselves were not changed)")
        publish(.noGame, title: "No game chosen",
                message: "Choose the folder that holds your own copy's default.xex.", details: [])
        DispatchQueue.main.async { self.folderName = "" }
    }

    private func resolveBookmark() -> URL? {
        guard let data = UserDefaults.standard.data(forKey: bookmarkKey) else {
            publish(.noGame, title: "No game chosen",
                    message: "Choose the folder that holds your own copy's default.xex.", details: [])
            return nil
        }
        var stale = false
        guard let url = try? URL(resolvingBookmarkData: data, options: [], relativeTo: nil,
                                 bookmarkDataIsStale: &stale),
              FileManager.default.fileExists(atPath: url.path) || startAndCheck(url) else {
            log("The remembered game \(sourceIsImage ? "disc image" : "folder") cannot be found")
            publish(.needsAttention("missing"), title: "Needs attention",
                    message: "The game \(sourceIsImage ? "disc image" : "folder") you chose before cannot be found. It may have been moved, renamed or deleted, or its drive is not connected. Choose it again.",
                    details: [])
            return nil
        }
        if stale, let fresh = try? url.bookmarkData(options: [], includingResourceValuesForKeys: nil, relativeTo: nil) {
            UserDefaults.standard.set(fresh, forKey: bookmarkKey)
            log("Bookmark was stale and has been renewed")
        }
        return url
    }

    private func startAndCheck(_ url: URL) -> Bool {
        let access = url.startAccessingSecurityScopedResource()
        defer { if access { url.stopAccessingSecurityScopedResource() } }
        return FileManager.default.fileExists(atPath: url.path)
    }

    // MARK: Verification

    private func verify(_ url: URL, full: Bool) {
        let name = url.lastPathComponent
        let manifest = testManifestActive ? testManifest.path : nil
        let image = sourceIsImage
        publish(.verifying, title: full ? "Verifying…" : "Checking…",
                message: full ? "Reading every listed file. A full game takes several minutes." : "", details: [])
        log("Verify \"\(name)\" (\(full ? "full" : "quick") check, \(manifest == nil ? "no manifest" : "test manifest"))")
        queue.async {
            let access = url.startAccessingSecurityScopedResource()
            defer { if access { url.stopAccessingSecurityScopedResource() } }
            var lines: [String] = []
            var report = gamecheck_report()
            let state = GameLibrary.collect(into: &lines) { sink in
                image ? gamecheck_verify_image(url.path, manifest, full ? 1 : 0, sink, &report)
                      : gamecheck_verify_folder(url.path, manifest, full ? 1 : 0, sink, &report)
            }
            self.finish(state: state, report: report, lines: lines, name: name)
        }
    }

    private func finish(state: Int32, report: gamecheck_report, lines: [String], name: String) {
        var report = report
        let message = GameLibrary.text(&report.message)
        let title: String
        switch UInt32(bitPattern: state) {
        case GC_VERIFIED.rawValue: title = "✓ Game data verified"
        case GC_IDENTIFIED_NO_MANIFEST.rawValue: title = "✓ Game identified (edition not yet supported)"
        case GC_INCOMPLETE.rawValue: title = "⚠ Incomplete or damaged"
        case GC_DISC_IMAGE_NOT_YET.rawValue: title = "Disc image found"
        default: title = "✗ Cannot use this"
        }
        log("Result: \(String(cString: gamecheck_state_name(state))). \(message)")
        publish(.result(state: state), title: title, message: message, details: lines)
        DispatchQueue.main.async { self.folderName = name }
    }

    // MARK: Export for the private build

    /// Documents/Export, visible in the Files app, where the exported file and the file list go.
    private var exportFolder: URL { documents.appendingPathComponent("Export", isDirectory: true) }

    /// Copies only default.xex out of the chosen game folder or disc image into Documents/Export,
    /// for the owner's private build. Nothing else is copied and nothing is uploaded by the app.
    func exportMainFile() {
        refreshTestManifest()
        guard let url = resolveBookmark() else { return }
        let image = sourceIsImage
        let destination = exportFolder.appendingPathComponent("default.xex")
        try? FileManager.default.createDirectory(at: exportFolder, withIntermediateDirectories: true)
        publish(.verifying, title: "Exporting default.xex…", message: "", details: [])
        log("Export default.xex from \"\(url.lastPathComponent)\"")
        queue.async {
            let access = url.startAccessingSecurityScopedResource()
            defer { if access { url.stopAccessingSecurityScopedResource() } }
            var lines: [String] = []
            // The game's code: default.xex is a launcher that loads hawaii.xex.dll, the real
            // game code (found from the file list, 2026-11-20). Both are exported, nothing else.
            var ok = GameLibrary.collect(into: &lines) { sink in
                gamecheck_export_file(url.path, image ? 1 : 0, "default.xex", destination.path, sink)
            } != 0
            var more: [String] = []
            let dll = self.exportFolder.appendingPathComponent("hawaii.xex.dll")
            ok = ok && GameLibrary.collect(into: &more) { sink in
                gamecheck_export_file(url.path, image ? 1 : 0, "hawaii.xex.dll", dll.path, sink)
            } != 0
            lines += more
            for line in lines { self.log(line) }
            self.publish(.noGame, title: ok ? "✓ Game code exported (2 files)" : "✗ Export failed",
                         message: ok ? "Saved in Files › NFS MW Shell › Export: default.xex and hawaii.xex.dll. Upload only these two files to your own PRIVATE GitHub repository (build guide: Kit/README.md on the project page). Never share them publicly."
                                     : "The file could not be copied. See the details.",
                         details: lines)
        }
    }

    /// Writes the file list (names, sizes and SHA-256 fingerprints, no contents) of the chosen
    /// game folder or disc image into Documents/Export/file-list.txt. Reads every file once.
    func makeFileList() {
        refreshTestManifest()
        guard let url = resolveBookmark() else { return }
        let image = sourceIsImage
        let destination = exportFolder.appendingPathComponent("file-list.txt")
        try? FileManager.default.createDirectory(at: exportFolder, withIntermediateDirectories: true)
        publish(.verifying, title: "Making the file list…",
                message: "Reading every game file once. A full game takes several minutes; keep the app open.",
                details: [])
        log("File list of \"\(url.lastPathComponent)\"")
        queue.async {
            let access = url.startAccessingSecurityScopedResource()
            defer { if access { url.stopAccessingSecurityScopedResource() } }
            var lines: [String] = []
            let ok = GameLibrary.collect(into: &lines) { sink in
                gamecheck_write_manifest(url.path, image ? 1 : 0, destination.path, sink)
            } != 0
            for line in lines { self.log(line) }
            self.publish(.noGame, title: ok ? "✓ File list made" : "✗ File list failed",
                         message: ok ? "Saved in Files › NFS MW Shell › Export › file-list.txt. It holds only names, sizes and fingerprints, no game content. Send it to the project."
                                     : "See the details.",
                         details: lines.filter { $0.hasPrefix("Code file") || $0.hasPrefix("Large file") || $0.hasPrefix("File list:") }.suffix(60).map { $0 })
        }
    }

    // MARK: Play (private build)

    /// True when this app contains the game's translated code (only the private build does).
    var hasGame: Bool {
        selftest_set_frameworks_dir(Bundle.main.privateFrameworksPath ?? "")
        selftest_set_documents_dir(documents.path)
        return selftest_rexglue_has_game() != 0
    }

    /// Starts the game: the launcher from Documents/Export (default.xex exported with "Export game
    /// code"), every other file straight from the chosen disc image. Main thread, as UIKit
    /// requires for the game's window; returns when the game ends.
    /// safe: 0.1.31's drawing (no render pass trimming, Metal's default math) instead of the
    /// speed changes. Upload batching (0.1.36) is off in both since 0.1.37.
    /// speedTest: patch 0029's speed test (shell 0.1.34), which leaves out one kind of GPU work
    /// at a time to measure what the iPad GPU spends a frame on.
    /// d3dLog: Metal renderer Tool 2 (MetalRenderer/CallLog): the private build's pass-through
    /// hooks on the game's Direct3D functions count calls per frame and write
    /// Documents/rexglue/logs/d3d-calls.log. Off in every other Play.
    func play(safe: Bool = false, speedTest: Bool = false, d3dLog: Bool = false) {
        refreshTestManifest()
        guard sourceIsImage, let url = resolveBookmark() else {
            publish(.noGame, title: "Choose the disc image first",
                    message: "Play needs your disc image (Choose Disc Image) and the exported game code (Export game code).",
                    details: [])
            return
        }
        let launcher = exportFolder.appendingPathComponent("default.xex")
        guard FileManager.default.fileExists(atPath: launcher.path) else {
            publish(.noGame, title: "Export the game code first",
                    message: "Tap Export game code once; Play starts the game from it.", details: [])
            return
        }
        if let problem = moduleMismatch() {
            publish(.noGame, title: "✗ This app was built for another copy", message: problem, details: [])
            return
        }
        log("Play: disc image \"\(url.lastPathComponent)\"")
        selftest_set_frameworks_dir(Bundle.main.privateFrameworksPath ?? "")
        selftest_set_documents_dir(documents.path)
        setenv("MVK_CONFIG_LOG_LEVEL", "2", 1)
        setenv("NFSMW_RENDER_PATH", "fbo", 1)
        setenv("NFSMW_RENDER_AREA_TRIM", safe ? "0" : "1", 1)
        // Shell 0.1.37: upload batching (patch 0031) off: in 0.1.36 it uploaded 13 GB every 10 s
        // while driving, and both drives crashed.
        setenv("NFSMW_UPLOAD_BATCH", "0", 1)
        // Shell 0.1.38 (patch 0033): memory exports are copied back in the background instead of
        // waiting for the whole GPU (0.1.37: ~7.7 s of every 10 s waiting while driving).
        setenv("NFSMW_EXPORT_ASYNC", safe ? "0" : "1", 1)
        // Shell 0.1.40: a bigger texture cache (1 GB soft, 1.5 GB hard) against texture reloads.
        setenv("NFSMW_TEXTURE_CACHE_BIG", safe ? "0" : "1", 1)
        // Shell 0.1.36: Metal fast math for every shader (1); MoltenVK's default (2, on demand)
        // turns it off for the translated shaders, which mark much of their math as precise.
        setenv("MVK_CONFIG_FAST_MATH_ENABLED", safe ? "2" : "1", 1)
        setenv("NFSMW_SPEED_TEST", speedTest ? "1" : "0", 1)
        setenv("NFSMW_D3D_LOG", d3dLog ? "1" : "0", 1)
        setenv("NFSMW_D3D_LOG_PATH", documents.appendingPathComponent("rexglue/logs/d3d-calls.log").path, 1)
        if d3dLog { log("Play: D3D call log on (rexglue/logs/d3d-calls.log every 300 frames)") }
        if speedTest { log("Play: speed test (background export copy and the old waiting copy, in turn)") }
        log("Play: \(safe ? "safe drawing (as 0.1.31)" : "speed changes on (trimming, fast math, background export copy started early, bigger texture cache)")")
        crashlog_redirect_stderr()
        // A crash then also copies the end of ReXGlue's own log into shell-log.txt.
        crashlog_set_rexglue_logs(documents.appendingPathComponent("rexglue/logs").path)
        let access = url.startAccessingSecurityScopedResource()
        DispatchQueue.main.async {
            defer { if access { url.stopAccessingSecurityScopedResource() } }
            let ok = selftest_rexglue_play(playLogSink, url.path, self.exportFolder.path) != 0
            self.log("Play ended: \(ok ? "normally" : "with an error, see shell-log.txt")")
        }
    }

    /// The binding check (BYOG_DESIGN.md §3). A personal build records the SHA-256 of the
    /// default.xex and hawaii.xex.dll its game code was translated from (GameModule.txt in the
    /// app). Play goes ahead only when the exported files are those same files. nil means OK.
    private func moduleMismatch() -> String? {
        guard let record = Bundle.main.url(forResource: "GameModule", withExtension: "txt"),
              let text = try? String(contentsOf: record, encoding: .utf8) else {
            log("Play: this app has no record of the game files it was built from; not checked")
            return nil
        }
        for line in text.split(whereSeparator: \.isNewline) where !line.hasPrefix("#") {
            let parts = line.split(separator: " ")
            guard parts.count == 2, parts[0].hasSuffix(".xex") || parts[0].hasSuffix(".dll") else { continue }
            let name = String(parts[0])
            let file = exportFolder.appendingPathComponent(name)
            guard let actual = GameLibrary.sha256(of: file) else {
                return "\(name) is missing from Files › NFS MW Shell › Export. Tap Export game code again."
            }
            if actual != String(parts[1]).lowercased() {
                log("Play: \(name) is \(actual), this app was built for \(parts[1])")
                return "This app's game code was built from a different copy of \(name). Export the game code from the disc this app was built for, or build a personal app from this disc."
            }
        }
        log("Play: the exported game files match this app's game code")
        return nil
    }

    private static func sha256(of url: URL) -> String? {
        guard let handle = try? FileHandle(forReadingFrom: url) else { return nil }
        defer { try? handle.close() }
        var hasher = SHA256()
        while let chunk = try? handle.read(upToCount: 4 << 20), !chunk.isEmpty {
            hasher.update(data: chunk)
        }
        return hasher.finalize().map { String(format: "%02x", $0) }.joined()
    }

    // MARK: Test data

    /// Writes the synthetic test folder Documents/ImportTest/Game (no game content) and its test
    /// manifest. variant: 0 complete, 1 missing file, 2 damaged file, 3 different game.
    func makeTestFolder(variant: Int32) {
        let root = testRoot.appendingPathComponent("Game", isDirectory: true)
        try? FileManager.default.createDirectory(at: testRoot, withIntermediateDirectories: true)
        queue.async {
            let ok = gamecheck_make_test_folder(root.path, self.testManifest.path, variant, nil) != 0
            self.log("Test folder variant \(variant): \(ok ? "written" : "FAILED") at Documents/ImportTest/Game")
            self.refreshTestManifest()
            self.publishDetails(["Test folder written (variant \(variant)). Choose it with Choose Game Folder: Files › On My iPad › NFS MW Shell (inside LiveContainer: LiveContainer › Data › …) › ImportTest › Game"])
        }
    }

    /// Writes the synthetic disc image Documents/ImportTest/Game.iso (an Xbox 360 file system
    /// with fake files, no game content) and its test manifest. variant: 0 complete, 1 missing
    /// file, 2 damaged file.
    func makeTestImage(variant: Int32) {
        let image = testRoot.appendingPathComponent("Game.iso")
        try? FileManager.default.createDirectory(at: testRoot, withIntermediateDirectories: true)
        queue.async {
            let ok = gamecheck_make_test_image(image.path, self.testManifest.path, variant, nil) != 0
            self.log("Test disc image variant \(variant): \(ok ? "written" : "FAILED") at Documents/ImportTest/Game.iso")
            self.refreshTestManifest()
            self.publishDetails(["Test disc image written (variant \(variant)). Choose it with Choose Disc Image: … › ImportTest › Game.iso"])
        }
    }

    /// Removes the synthetic test folder and the test manifest.
    func removeTestData() {
        try? FileManager.default.removeItem(at: testRoot)
        refreshTestManifest()
        log("Test folder and test manifest removed")
    }

    /// Runs every checker case on synthetic folders in the temporary folder.
    func runSelfTest() {
        publish(.verifying, title: "Importer self-test…", message: "", details: [])
        queue.async {
            let work = FileManager.default.temporaryDirectory.appendingPathComponent("gamecheck-selftest")
            var lines: [String] = []
            let passed = GameLibrary.collect(into: &lines) { sink in
                gamecheck_selftest(work.path, sink)
            } != 0
            try? FileManager.default.removeItem(at: work)
            for line in lines { self.log(line) }
            self.publish(.noGame, title: "Importer self-test \(passed ? "PASS" : "FAIL")",
                         message: "Synthetic folders only, no game data.", details: lines)
        }
    }

    private func refreshTestManifest() {
        let active = FileManager.default.fileExists(atPath: testManifest.path)
        DispatchQueue.main.async { self.testManifestActive = active }
    }

    // MARK: Helpers

    private func publish(_ phase: Phase, title: String, message: String, details: [String]) {
        DispatchQueue.main.async {
            self.phase = phase
            self.title = title
            self.message = message
            self.details = details
        }
    }

    private func publishDetails(_ details: [String]) {
        DispatchQueue.main.async { self.details = details }
    }

    private func log(_ text: String) {
        ShellLog.shared.writeSync("[import] \(text)")
    }

    /// Runs a C call that reports lines through a C callback, collecting the lines.
    private static func collect<T>(into lines: inout [String], _ body: (gamecheck_log_fn) -> T) -> T {
        GameLibrary.collected = []
        let result = body(gameCheckSink)
        lines = GameLibrary.collected
        return result
    }

    fileprivate static var collected: [String] = []

    private static func text<T>(_ tuple: inout T) -> String {
        withUnsafeBytes(of: &tuple) { raw in
            String(decoding: raw.prefix { $0 != 0 }, as: UTF8.self)
        }
    }
}

/// C callback for the checker. All checker calls run on GameLibrary's serial queue.
private let gameCheckSink: gamecheck_log_fn = { line in
    guard let line else { return }
    GameLibrary.collected.append(String(cString: line))
}

/// Log callback for the game run: straight into shell-log.txt.
private let playLogSink: selftest_log_fn = { line in
    guard let line else { return }
    ShellLog.shared.writeSync("[play] \(String(cString: line))")
}
