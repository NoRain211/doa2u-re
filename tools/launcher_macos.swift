// SPDX-License-Identifier: GPL-3.0-or-later
// macOS launcher: pick resolution, display mode, anti-aliasing, sharpening, ambient occlusion,
// lighting, widescreen, 5.1 surround, hit voices, the free camera, the intro skip, the staff-roll
// dedication card and texture dumping, remember them in private/launcher.json, then exit 0 so
// launcher.sh starts the game. Mirrors tools/launcher.cs, its GAME page's build included,
// with MSAA up to SDL_GPU's 8x. Adapted from committed DOA3 tools/launcher_macos.swift at ce393e4.
// Keyboard, mouse and GameController pads all work. Exits 1 if the window is closed.
import AppKit
import GameController
import UniformTypeIdentifiers

let root = URL(fileURLWithPath: CommandLine.arguments.count > 1
    ? CommandLine.arguments[1] : FileManager.default.currentDirectoryPath)
let settingsURL = root.appendingPathComponent("private/launcher.json")
let updaterAvailable = FileManager.default.fileExists(atPath: root.appendingPathComponent("VERSION").path)

let heights = [480, 720, 1080, 1440, 2160]
let samples = [1, 2, 4, 8]
let screens = ["4:3", "16:9", "16:10", "21:9", "32:9"]
let sharpens = ["off", "low", "medium", "high"]
let dumps = ["off", "png", "dds"]
let displayModes = ["windowed", "borderless", "fullscreen"]

var settings: [String: Any] = [:]
var settingsReadable = true
if FileManager.default.fileExists(atPath: settingsURL.path) {
    if let data = try? Data(contentsOf: settingsURL) {
        let trimmed = String(data: data, encoding: .utf8)?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        if !trimmed.isEmpty {
            if let json = try? JSONSerialization.jsonObject(with: data) as? [String: Any] {
                settings = json
            } else {
                settingsReadable = false
            }
        }
    } else {
        settingsReadable = false
    }
}
// The GAME page builds from the player's own Disc 2 ISO, remembered in the shared game_source setting.
var gameSource: String = settings["game_source"] as? String ?? ""
let buildLogURL = root.appendingPathComponent("private/build.log")
func isBuilt() -> Bool {
    FileManager.default.fileExists(atPath: root.appendingPathComponent("build/recomp-program/recomp_program_runner").path)
}
func isIsoExtension(_ path: String) -> Bool {
    let ext = (path as NSString).pathExtension.lowercased()
    return ext == "iso" || ext == "xiso"
}

func intSetting(_ key: String, _ fallback: Int) -> Int {
    (settings[key] as? NSNumber)?.intValue ?? fallback
}
func boolSetting(_ key: String, _ fallback: Bool) -> Bool {
    (settings[key] as? NSNumber)?.boolValue ?? fallback
}
func stringSetting(_ key: String, _ fallback: String) -> String {
    settings[key] as? String ?? fallback
}
func screenSetting() -> String {
    settings["screen"] as? String ?? (boolSetting("widescreen", true) ? "16:9" : "4:3")
}
func ultrawideShape() -> String {
    guard let screen = NSScreen.screens.first else { return "64:27" }
    let w = Int(screen.frame.width * screen.backingScaleFactor)
    let h = Int(screen.frame.height * screen.backingScaleFactor)
    return w * 9 > h * 16 && w < h * 3 ? "\(w):\(h)" : "64:27"
}
let screenHeight: Int = {
    guard let screen = NSScreen.screens.first ?? NSScreen.main else { return 1080 }
    return Int(screen.frame.height * screen.backingScaleFactor)
}()

func wrapIndex(_ value: Int, _ count: Int) -> Int {
    guard count > 0 else { return 0 }
    return ((value % count) + count) % count
}

func rgb(_ r: Int, _ g: Int, _ b: Int, _ a: Int = 255) -> NSColor {
    NSColor(srgbRed: CGFloat(r) / 255, green: CGFloat(g) / 255, blue: CGFloat(b) / 255, alpha: CGFloat(a) / 255)
}
func font(_ name: String, _ size: CGFloat) -> NSFont { NSFont(name: name, size: size) ?? .boldSystemFont(ofSize: size) }

// A setting with its choices, or an action row when action != nil.
final class Row {
    let label: String
    var info: String
    var names: [String]
    var index: Int
    let defaultIndex: Int
    var action: (() -> Void)?
    init(_ label: String, _ info: String, _ names: [String], _ index: Int, defaultIndex: Int = 0) {
        self.label = label; self.info = info; self.names = names
        self.index = max(0, index); self.defaultIndex = max(0, defaultIndex)
    }
}

struct Page { let name: String; let info: String; let rows: [Row] }

// Runs tools/update.py (check or install) off the main thread; done gets whether it succeeded and its last output line.
func runUpdate(_ command: String, done: @escaping (Bool, String) -> Void) {
    let process = Process()
    let output = Pipe()
    let script = root.appendingPathComponent("tools/update.py").path
    let venv = root.appendingPathComponent("private/venv/bin/python3").path
    if FileManager.default.isExecutableFile(atPath: venv) {
        process.executableURL = URL(fileURLWithPath: venv)
        process.arguments = [script, command]
    } else {
        process.executableURL = URL(fileURLWithPath: "/usr/bin/env")
        process.arguments = ["python3", script, command]
    }
    process.standardOutput = output
    process.standardError = output
    process.terminationHandler = { finished in
        let text = String(data: output.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
        let status = finished.terminationStatus
        let last = text.split(separator: "\n").last.map(String.init) ?? (status == 0 ? "" : "Update failed (exit \(status))")
        DispatchQueue.main.async { done(status == 0, last) }
    }
    do { try process.run() } catch { DispatchQueue.main.async { done(false, "Cannot run python3: \(error.localizedDescription)") } }
}

final class LauncherView: NSView {
    static let topH: CGFloat = 44, side: CGFloat = 30, fadeY: CGFloat = 334
    static let panelW: CGFloat = 480, inset: CGFloat = 20
    static let tabY: CGFloat = 54, tabH: CGFloat = 26, listY: CGFloat = 92, rowH: CGFloat = 34
    static let infoDividerY: CGFloat = 476, infoY: CGFloat = 484, taskBarY: CGFloat = 448, taskBarH: CGFloat = 24
    // Fixed right-aligned value control zone so < and > targets never jump as values change.
    static let valueRight: CGFloat = panelW - inset - 14, valueZoneW: CGFloat = 186, arrowHitW: CGFloat = 28
    static let arrowLeftX: CGFloat = valueRight - valueZoneW, arrowRightX: CGFloat = valueRight - arrowHitW
    static let gamePage = 0, updatePage = 4

    static let defaultHeightIdx = heights.lastIndex(where: { $0 <= screenHeight }) ?? 0

    let resolution = Row("Resolution", "Sets the render height; the width follows the screen shape",
                         heights.map { "\($0)p" }, heights.lastIndex(where: { $0 <= intSetting("height", screenHeight) }) ?? 0,
                         defaultIndex: LauncherView.defaultHeightIdx)
    let displayMode = Row("Display Mode", "Windowed, borderless fullscreen over the monitor, or exclusive fullscreen",
                          ["Windowed", "Borderless", "Fullscreen"],
                          displayModes.firstIndex(of: stringSetting("displayMode", "borderless")) ?? 1, defaultIndex: 1)
    let msaa = Row("MSAA", "Smooths polygon edges; a count the GPU lacks falls back to its highest",
                   samples.map { $0 == 1 ? "Off" : "\($0)x" }, samples.lastIndex(where: { $0 <= intSetting("msaa", 8) }) ?? 0,
                   defaultIndex: samples.count - 1)
    let smaa = Row("SMAA", "Smooths edges with SMAA Ultra after MSAA", ["Off", "On"], boolSetting("smaa", true) ? 1 : 0, defaultIndex: 1)
    let sharpen = Row("Sharpening", "Sharpens the picture with AMD FidelityFX CAS after anti-aliasing",
                      ["Off", "Low", "Medium", "High"], sharpens.firstIndex(of: stringSetting("sharpen", "off")) ?? 0, defaultIndex: 0)
    let ao = Row("Ambient Occlusion", "Darkens creases and contact areas; off leaves the picture as the game drew it",
                 ["Off", "On"], boolSetting("ambientOcclusion", false) ? 1 : 0, defaultIndex: 0)
    let lighting = Row("Lighting", "Lights characters and stages per pixel; changes the original look",
                       ["Original", "Per-pixel"], stringSetting("lighting", "original") == "per-pixel" ? 1 : 0, defaultIndex: 0)
    let screen = Row("Screen", "Widescreen widens the game's own camera; its 16:9 menus keep their shape", screens,
                     screens.firstIndex(of: screenSetting()) ?? 3, defaultIndex: 1)
    let surround = Row("Output", "5.1 plays the game's own surround mix", ["Stereo", "5.1"], boolSetting("surround", false) ? 1 : 0, defaultIndex: 0)
    let hitVoices: Row = {
        let on = boolSetting("hitVoices", true)
        let vol = stringSetting("hitVoiceVolume", "normal")
        let idx = !on ? 0 : vol == "quiet" ? 1 : vol == "loud" ? 3 : 2
        return Row("Hit Voices", "Imported DOA4 hit grunts and KO voices; offline only", ["Off", "Quiet", "Normal", "Loud"], idx, defaultIndex: 2)
    }()
    let intro = Row("Intro Movies", "Skip goes straight to the title screen at boot", ["Play", "Skip"],
                    boolSetting("skipIntro", false) ? 1 : 0, defaultIndex: 0)
    let playRow = Row("Start Game", "Saves these settings and starts the game (F5 or Cmd+Return from any page)", ["Start"], 0)
    let chooseGame = Row("Disc 2 ISO", "", ["Choose"], 0)
    let buildRow = Row("Build", "Builds the game from your Disc 2 ISO; takes about 10 minutes", ["Build"], 0)
    let updateRow = Row("Update", updaterAvailable ? "Choose Check to look for a newer release"
                        : "Updates are for the release ZIP; this is a source checkout", ["Check"], 0)
    let checkAtStart = Row("Check At Start", "Looks for a newer release when the launcher opens", ["Off", "On"],
                           boolSetting("checkUpdates", true) ? 1 : 0, defaultIndex: 1)
    let unlock = Row("Unlocks", "Earn offers only what the profile has earned; Everything is never saved to it",
                     ["Everything", "Earn"], boolSetting("unlockAll", true) ? 0 : 1, defaultIndex: 0)
    let freeCamera = Row("Free Camera", "In game, F1 or a right-stick click flies the camera", ["Off", "On"],
                         boolSetting("freeCamera", false) ? 1 : 0, defaultIndex: 0)
    let cpuCostumes = Row("CPU Costumes", "Random dresses CPU opponents in any unlocked costume; offline only", ["Default", "Random"],
                          boolSetting("randomCpuCostumes", false) ? 1 : 0, defaultIndex: 0)
    let dedication = Row("Dedication", "Shows a memorial card before the staff roll", ["Show", "Hide"],
                         boolSetting("dedicationCard", true) ? 0 : 1, defaultIndex: 0)
    let textureDump = Row("Texture Dump", "Writes each texture once to textures/dumps for editing; can stutter while it writes",
                          ["Off", "PNG", "DDS"], dumps.firstIndex(of: stringSetting("textureDump", "off")) ?? 0, defaultIndex: 0)

    func makeDefaultsRow() -> Row {
        let r = Row("Defaults", "Restores the defaults on this page", ["Reset"], 0)
        r.action = { [weak self] in self?.resetCurrentPage() }
        return r
    }

    lazy var pages: [Page] = [
        Page(name: "GAME", info: "Starts the game, or builds it from your own Disc 2 ISO", rows: [playRow, chooseGame, buildRow]),
        Page(name: "VIDEO", info: "Sets resolution, display mode, anti-aliasing, sharpening, occlusion, lighting and screen shape",
             rows: [resolution, displayMode, msaa, smaa, sharpen, ao, lighting, screen, makeDefaultsRow()]),
        Page(name: "AUDIO", info: "Chooses stereo or 5.1 surround output and imported DOA4 hit voices",
             rows: [surround, hitVoices, makeDefaultsRow()]),
        Page(name: "GAMEPLAY", info: "Chooses intro movies, unlocks, CPU costumes, free camera, dedication card and texture dumping",
             rows: [intro, unlock, cpuCostumes, freeCamera, dedication, textureDump, makeDefaultsRow()]),
        Page(name: "UPDATE", info: updaterAvailable ? "Checks GitHub for a newer release and installs it"
             : "Updates are for the release ZIP; this is a source checkout", rows: [updateRow, checkAtStart, makeDefaultsRow()]),
    ]

    var tab = LauncherView.gamePage, row = isBuilt() ? 0 : 1, scroll = 0, inPage = true
    var hoverTab = -1, hoverArrowRow = -1, hoverArrowDir = 0
    var hoverCancel = false
    var usingHandCursor = false
    var resetArmedPage = -1
    var resetArmedUntil = Date.distantPast
    var notice: String?
    var taskProgress: String?
    var cancelRect: NSRect = .zero

    var buildProcess: Process?
    var buildTimer: Timer?
    var buildStart = Date()
    var stopDeadline = Date.distantPast
    var pending: String?
    var updating = false, installing = false
    var tabs: [NSRect] = []
    var built = isBuilt()
    var onPlay: () -> Void = {}

    // Native GameController polling (active only while the app is focused).
    var padTimer: Timer?
    var padHeld: UInt32 = 0
    var padDirX = 0, padDirY = 0
    var padRepeat = Date.distantFuture
    var gamepadMode = false
    var playstationPad = false

    let background = ["private/launcher-background.png", "private/launcher-background.jpg", "tools/launcher-background.jpg"]
        .lazy.compactMap { NSImage(contentsOf: root.appendingPathComponent($0)) }.first

    let menuFont = font("HelveticaNeue-BoldItalic", 18)
    let tabFont = font("HelveticaNeue-BoldItalic", 14), infoFont = font("HelveticaNeue-Italic", 14), smallFont = font("HelveticaNeue-Bold", 12)
    let ultimateFont = font("HelveticaNeue-BoldItalic", 21)
    let logoFont = font("Arial-Black", 30), bigFont = font("Arial-Black", 54)

    override var isFlipped: Bool { true }
    override var acceptsFirstResponder: Bool { true }

    override init(frame: NSRect) {
        super.init(frame: frame)
        updateRow.action = { [weak self] in self?.update(quiet: false) }
        playRow.action = { [weak self] in self?.startGame() }
        chooseGame.action = { [weak self] in self?.chooseGameDisc() }
        buildRow.action = { [weak self] in self?.toggleBuild() }
        showGame()
        registerForDraggedTypes([.fileURL])
        addTrackingArea(NSTrackingArea(rect: .zero, options: [.mouseMoved, .mouseEnteredAndExited, .activeInKeyWindow, .inVisibleRect], owner: self, userInfo: nil))
        padTimer = Timer.scheduledTimer(withTimeInterval: 1.0 / 60.0, repeats: true) { [weak self] _ in self?.pollGamepads() }
    }
    required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }

    var rows: [Row] { pages[tab].rows }
    var hasTaskBar: Bool { buildProcess != nil || installing }
    var listBottom: CGFloat { hasTaskBar ? LauncherView.taskBarY - 6 : LauncherView.infoDividerY - 6 }
    var visibleRows: Int { max(1, Int((listBottom - LauncherView.listY) / LauncherView.rowH)) }

    func clampScroll() {
        let vis = visibleRows
        let maxScroll = max(0, rows.count - vis)
        if row < scroll { scroll = row }
        else if row >= scroll + vis { scroll = row - vis + 1 }
        scroll = min(max(scroll, 0), maxScroll)
    }

    var chosen: [String: Any] {
        var chosen: [String: Any] = [
            "height": heights[resolution.index],
            "displayMode": displayModes[displayMode.index],
            "msaa": samples[msaa.index],
            "smaa": smaa.index == 1,
            "sharpen": sharpens[sharpen.index],
            "ambientOcclusion": ao.index == 1,
            "lighting": lighting.index == 1 ? "per-pixel" : "original",
            "widescreen": screen.index != 0,
            "screen": screen.index == 3 ? ultrawideShape() : screens[screen.index],
            "skipIntro": intro.index == 1,
            "surround": surround.index == 1,
            "hitVoices": hitVoices.index != 0,
            "checkUpdates": checkAtStart.index == 1,
            "unlockAll": unlock.index == 0,
            "freeCamera": freeCamera.index == 1,
            "randomCpuCostumes": cpuCostumes.index == 1,
            "dedicationCard": dedication.index == 0,
            "textureDump": dumps[textureDump.index],
        ]
        // Turning Hit Voices off preserves the previously chosen volume (matching pc_settings_store.cpp).
        if hitVoices.index != 0 {
            chosen["hitVoiceVolume"] = hitVoices.index == 1 ? "quiet" : hitVoices.index == 3 ? "loud" : "normal"
        }
        if !gameSource.isEmpty { chosen["game_source"] = gameSource }
        return chosen
    }

    func showGame() {
        chooseGame.info = gameSource.isEmpty ? "No Disc 2 chosen; choose its .iso/.xiso, or drop it here"
            : "Disc: " + (gameSource as NSString).lastPathComponent
    }

    func clearTransient() {
        notice = nil
        if Date() >= resetArmedUntil { resetArmedPage = -1 }
    }

    func chooseGameDisc() {
        if buildProcess != nil || installing { notice = "Wait for the current task to finish"; return }
        let panel = NSOpenPanel()
        panel.message = "Choose your Dead or Alive Ultimate Disc 2 image (.iso or .xiso)"
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.allowsMultipleSelection = false
        if #available(macOS 11.0, *) {
            var types: [UTType] = []
            if let iso = UTType(filenameExtension: "iso") { types.append(iso) }
            if let xiso = UTType(filenameExtension: "xiso") { types.append(xiso) }
            if !types.isEmpty { panel.allowedContentTypes = types }
        } else {
            panel.allowedFileTypes = ["iso", "xiso"]
        }
        guard panel.runModal() == .OK, let url = panel.url else { return }
        useGame(url.path)
    }

    func useGame(_ path: String) {
        guard buildProcess == nil else { notice = "Wait for the build to finish"; return }
        guard !installing else { notice = "Wait for the update to finish"; return }
        var isDirectory: ObjCBool = false
        guard FileManager.default.fileExists(atPath: path, isDirectory: &isDirectory), !isDirectory.boolValue,
              isIsoExtension(path) else {
            notice = "Choose your Disc 2 .iso or .xiso image"
            tab = LauncherView.gamePage
            inPage = true
            row = 1
            scroll = 0
            return
        }
        gameSource = path
        settings["game_source"] = path
        showGame()
        tab = LauncherView.gamePage
        inPage = true
        row = 2
        scroll = 0
        notice = "Disc: " + (path as NSString).lastPathComponent + ". Choose Build to start"
    }

    override func draggingEntered(_ sender: NSDraggingInfo) -> NSDragOperation { .copy }
    override func performDragOperation(_ sender: NSDraggingInfo) -> Bool {
        let urls = sender.draggingPasteboard.readObjects(forClasses: [NSURL.self],
                                                         options: [.urlReadingFileURLsOnly: true]) as? [URL]
        guard let url = urls?.first else { return false }
        useGame(url.path)
        needsDisplay = true
        return true
    }

    func toggleBuild() {
        if buildProcess != nil { cancelBuild(); return }
        startBuild()
    }

    func cancelBuild() {
        guard buildProcess != nil else { return }
        stopBuild()
        buildTimer?.invalidate()
        buildTimer = nil
        buildProcess = nil
        buildRow.names = ["Build"]
        taskProgress = nil
        stopDeadline = .distantPast
        notice = "Build cancelled"
        needsDisplay = true
    }

    func startBuild() {
        guard buildProcess == nil else { return }
        if installing { notice = "Wait for the update to finish"; return }
        if gameSource.isEmpty { notice = "Choose your Disc 2 ISO first"; return }
        let manager = FileManager.default
        try? manager.createDirectory(at: buildLogURL.deletingLastPathComponent(), withIntermediateDirectories: true)
        manager.createFile(atPath: buildLogURL.path, contents: nil)
        guard let log = try? FileHandle(forWritingTo: buildLogURL) else { notice = "Cannot write private/build.log"; return }
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/bin/bash")
        process.arguments = [root.appendingPathComponent("build_game.sh").path, gameSource]
        process.currentDirectoryURL = root
        var environment = ProcessInfo.processInfo.environment
        environment["PYTHONUNBUFFERED"] = "1"
        environment["PYTHONIOENCODING"] = "utf-8"
        process.environment = environment
        process.standardOutput = log
        process.standardError = log
        process.standardInput = FileHandle.nullDevice
        process.terminationHandler = { [weak self] finished in
            let status = finished.terminationStatus, exited = finished.terminationReason == .exit
            DispatchQueue.main.async { self?.buildFinished(status: status, exited: exited) }
        }
        do { try process.run() } catch { notice = "Cannot start the build: \(error.localizedDescription)"; return }
        buildProcess = process
        stopDeadline = .distantPast
        buildStart = Date()
        buildRow.names = ["Cancel"]
        taskProgress = "Building 00:00  \u{00B7}  Starting..."
        notice = nil
        buildTimer = Timer.scheduledTimer(withTimeInterval: 0.5, repeats: true) { [weak self] _ in
            guard let self = self, self.buildProcess != nil else { return }
            let seconds = Int(Date().timeIntervalSince(self.buildStart))
            let tail = self.logTail()
            self.taskProgress = String(format: "Building %02d:%02d", seconds / 60, seconds % 60) + (tail.isEmpty ? "" : "  \u{00B7}  " + tail)
            self.needsDisplay = true
        }
    }

    func logTail() -> String {
        guard let handle = try? FileHandle(forReadingFrom: buildLogURL) else { return "" }
        defer { try? handle.close() }
        let size = (try? handle.seekToEnd()) ?? 0
        try? handle.seek(toOffset: size > 4096 ? size - 4096 : 0)
        let data = (try? handle.readToEnd()) ?? Data()
        return String(decoding: data, as: UTF8.self).split(whereSeparator: \.isNewline).last
            .map { $0.trimmingCharacters(in: .whitespaces) } ?? ""
    }

    func buildFinished(status: Int32, exited: Bool) {
        // Ignore late termination callback if cancelBuild already cleared buildProcess.
        guard buildProcess != nil else { return }
        buildTimer?.invalidate()
        buildTimer = nil
        buildProcess = nil
        buildRow.names = ["Build"]
        taskProgress = nil
        built = isBuilt()
        showGame()
        if exited && status == 0 {
            notice = "Build complete. Choose Start Game (or press F5) to play"
            if tab == LauncherView.gamePage { inPage = true; row = 0; scroll = 0 }
        } else {
            let tail = logTail()
            let base = tail.hasPrefix("Build failed") ? tail : "Build failed: " + tail
            notice = base + " (see private/build.log)"
            if tab == LauncherView.gamePage { inPage = true; row = 2; scroll = 0 }
        }
        needsDisplay = true
    }

    func stopBuild() {
        guard let process = buildProcess, process.isRunning else { return }
        let tree = Process()
        tree.executableURL = URL(fileURLWithPath: "/bin/sh")
        tree.arguments = ["-c", "kill_tree() { for c in $(pgrep -P $1); do kill_tree $c; done; kill -TERM $1; }; kill_tree $0",
                          String(process.processIdentifier)]
        try? tree.run()
        tree.waitUntilExit()
        process.waitUntilExit()
    }

    func exitBlocked() -> Bool {
        if waitForInstall() { return true }
        guard buildProcess != nil else { return false }
        if Date() < stopDeadline { stopBuild(); return false }
        stopDeadline = Date().addingTimeInterval(4)
        notice = "A build is running. Quit again (or click Cancel) to stop it"
        needsDisplay = true
        return true
    }

    func update(quiet: Bool) {
        if updating { return }
        if !updaterAvailable {
            if !quiet { notice = "Updates are for the release ZIP; this is a source checkout" }
            return
        }
        if pending != nil && buildProcess != nil { notice = "Wait for the build to finish"; return }
        installing = pending != nil
        updating = true
        updateRow.names = ["Working"]
        if installing { taskProgress = "Downloading update \(pending ?? "")..." }
        if !quiet { notice = installing ? "Downloading \(pending ?? "")" : "Checking for updates" }
        runUpdate(installing ? "install" : "check") { [weak self] ok, output in
            guard let self = self else { return }
            let installed = self.installing
            self.updating = false
            self.installing = false
            if self.buildProcess == nil { self.taskProgress = nil }
            if ok && installed {
                self.pending = nil
                let msg = output.isEmpty ? "You have the latest version"
                    : "Updated to \(output). Reopen the launcher; the game builds again when it starts"
                self.updateRow.info = msg
                self.notice = msg
            } else if ok {
                self.pending = output.isEmpty ? nil : output
                let msg = self.pending.map { "Version \($0) is available. Choose Install" } ?? "You have the latest version"
                self.updateRow.info = msg
                if !quiet { self.notice = msg }
            } else if !quiet {
                self.notice = output
            }
            self.updateRow.names = [self.pending == nil ? "Check" : "Install"]
            self.needsDisplay = true
        }
    }

    func resetCurrentPage() {
        let now = Date()
        if resetArmedPage == tab && now < resetArmedUntil {
            for r in rows where r.action == nil { r.index = r.defaultIndex }
            resetArmedPage = -1
            notice = "Defaults restored on \(pages[tab].name)"
        } else {
            resetArmedPage = tab
            resetArmedUntil = now.addingTimeInterval(4)
            notice = "Press Reset again to restore defaults on \(pages[tab].name)"
        }
    }

    func change(_ delta: Int) {
        let r = rows[row]
        guard r.action == nil else { return }
        r.index = wrapIndex(r.index + delta, r.names.count)
    }

    func waitForInstall() -> Bool {
        guard installing else { return false }
        tab = LauncherView.updatePage
        inPage = true
        row = 0
        scroll = 0
        notice = "Wait for the update to finish"
        needsDisplay = true
        return true
    }

    func startGame() {
        if waitForInstall() { return }
        if buildProcess != nil {
            tab = LauncherView.gamePage; inPage = true; row = 2; scroll = 0
            notice = "Wait for the build to finish"
            return
        }
        if !built {
            tab = LauncherView.gamePage; inPage = true; row = gameSource.isEmpty ? 1 : 2; scroll = 0
            notice = "Build the game first"
            return
        }
        onPlay()
    }

    func switchPage(_ delta: Int) {
        tab = wrapIndex(tab + delta, pages.count)
        row = 0
        scroll = 0
        resetArmedPage = -1
    }

    func accept() {
        if !inPage {
            inPage = true
            row = 0
            clampScroll()
        } else if let action = rows[row].action {
            action()
        } else {
            change(1)
        }
    }

    func back(canClose: Bool) {
        if inPage { inPage = false }
        else if canClose { NSApp.terminate(nil) }
    }

    func pollGamepads() {
        var buttons: UInt32 = 0
        var ps = false
        for controller in GCController.controllers() {
            if controller.productCategory.lowercased().contains("dual") || controller.productCategory.lowercased().contains("playstation") {
                ps = true
            }
            guard let pad = controller.extendedGamepad else { continue }
            if pad.dpad.up.isPressed || pad.leftThumbstick.yAxis.value > 0.5 { buttons |= 0x1 }
            if pad.dpad.down.isPressed || pad.leftThumbstick.yAxis.value < -0.5 { buttons |= 0x2 }
            if pad.dpad.left.isPressed || pad.leftThumbstick.xAxis.value < -0.5 { buttons |= 0x4 }
            if pad.dpad.right.isPressed || pad.leftThumbstick.xAxis.value > 0.5 { buttons |= 0x8 }
            if pad.buttonMenu.isPressed { buttons |= 0x10 }
            if pad.leftShoulder.isPressed { buttons |= 0x100 }
            if pad.rightShoulder.isPressed { buttons |= 0x200 }
            if pad.buttonA.isPressed { buttons |= 0x1000 }
            if pad.buttonB.isPressed { buttons |= 0x2000 }
        }
        if ps != playstationPad { playstationPad = ps; if gamepadMode { needsDisplay = true } }
        guard NSApp.isActive else {
            padHeld = buttons
            padDirX = 0; padDirY = 0
            return
        }
        let pressed = buttons & ~padHeld
        padHeld = buttons

        var dirty = false
        func onPad() { gamepadMode = true; clearTransient(); dirty = true }
        if (pressed & 0x1000) != 0 { onPad(); accept() }
        if (pressed & 0x10) != 0 { onPad(); startGame() }
        if (pressed & 0x2000) != 0 { onPad(); back(canClose: true) }
        if (pressed & 0x100) != 0 { onPad(); switchPage(-1) }
        if (pressed & 0x200) != 0 { onPad(); switchPage(1) }

        let dx = ((buttons & 0x8) != 0 ? 1 : 0) - ((buttons & 0x4) != 0 ? 1 : 0)
        var dy = ((buttons & 0x2) != 0 ? 1 : 0) - ((buttons & 0x1) != 0 ? 1 : 0)
        if dx != 0 { dy = 0 }
        let now = Date()
        if dx != padDirX || dy != padDirY {
            padDirX = dx; padDirY = dy
            padRepeat = now.addingTimeInterval(0.35)
            if dx != 0 || dy != 0 {
                onPad()
                applyDirection(dx, dy)
            }
        } else if (dx != 0 || dy != 0) && now >= padRepeat {
            padRepeat = now.addingTimeInterval(0.12)
            onPad()
            applyDirection(dx, dy)
        }
        if dirty { needsDisplay = true }
    }

    func applyDirection(_ dx: Int, _ dy: Int) {
        if !inPage {
            if dx != 0 { switchPage(dx) }
            else if dy > 0 { accept() }
        } else if dx != 0 {
            change(dx)
        } else if dy < 0 && row == 0 {
            inPage = false
        } else {
            row = wrapIndex(row + dy, rows.count)
            clampScroll()
        }
    }

    override func keyDown(with event: NSEvent) {
        gamepadMode = false
        clearTransient()
        let mods = event.modifierFlags
        let noMod = !mods.contains(.command) && !mods.contains(.control) && !mods.contains(.option)
        // F5 (96) or Cmd/Ctrl+Return starts the game from any page.
        if event.keyCode == 96 || ((event.keyCode == 36 || event.keyCode == 76) && (mods.contains(.command) || mods.contains(.control))) {
            startGame(); needsDisplay = true; return
        }
        // Tab / Shift+Tab switches pages.
        if event.keyCode == 48 && noMod {
            switchPage(mods.contains(.shift) ? -1 : 1); needsDisplay = true; return
        }
        switch event.keyCode {
        case 123: applyDirection(-1, 0) // Left
        case 0 where noMod: applyDirection(-1, 0) // A
        case 124: applyDirection(1, 0) // Right
        case 2 where noMod: applyDirection(1, 0) // D
        case 126: applyDirection(0, -1) // Up
        case 13 where noMod: applyDirection(0, -1) // W
        case 125: applyDirection(0, 1) // Down
        case 1 where noMod: applyDirection(0, 1) // S
        case 12 where noMod, 116: switchPage(-1) // Q, PageUp
        case 14 where noMod, 121: switchPage(1) // E, PageDown
        case 36, 76, 49: accept() // Return, Enter, Space
        case 53: back(canClose: true) // Esc
        case 51: back(canClose: false) // Backspace never quits the window
        default: super.keyDown(with: event); return
        }
        needsDisplay = true
    }

    func hitTab(_ p: NSPoint) -> Int { tabs.firstIndex { $0.contains(p) } ?? -1 }
    func hitRow(_ p: NSPoint) -> Int {
        guard p.x >= LauncherView.inset - 6, p.x < LauncherView.panelW - LauncherView.inset - 6,
              p.y >= LauncherView.listY, p.y < listBottom else { return -1 }
        let i = scroll + Int((p.y - LauncherView.listY) / LauncherView.rowH)
        return i >= 0 && i < rows.count ? i : -1
    }
    func hitArrowDir(_ rowIdx: Int, _ x: CGFloat) -> Int {
        guard rowIdx >= 0, rowIdx < rows.count, rows[rowIdx].action == nil else { return 0 }
        if x >= LauncherView.arrowLeftX && x < LauncherView.arrowLeftX + LauncherView.arrowHitW { return -1 }
        if x >= LauncherView.arrowRightX && x < LauncherView.arrowRightX + LauncherView.arrowHitW { return 1 }
        return 0
    }

    func setHandCursor(_ hand: Bool) {
        guard hand != usingHandCursor else { return }
        usingHandCursor = hand
        (hand ? NSCursor.pointingHand : NSCursor.arrow).set()
    }

    override func mouseMoved(with event: NSEvent) {
        let p = convert(event.locationInWindow, from: nil)
        let m = hitTab(p), i = hitRow(p)
        let dir = hitArrowDir(i, p.x)
        let overCancel = !cancelRect.isEmpty && cancelRect.contains(p)
        setHandCursor(m >= 0 || i >= 0 || overCancel)
        var dirty = false
        // Hovering a tab highlights it without stealing the active page.
        if m != hoverTab { hoverTab = m; dirty = true }
        if overCancel != hoverCancel { hoverCancel = overCancel; dirty = true }
        if i != hoverArrowRow || dir != hoverArrowDir { hoverArrowRow = i; hoverArrowDir = dir; dirty = true }
        if i >= 0 && (i != row || !inPage) { row = i; inPage = true; dirty = true }
        if dirty { needsDisplay = true }
    }

    override func mouseExited(with event: NSEvent) {
        if hoverTab >= 0 || hoverArrowRow >= 0 || hoverCancel {
            hoverTab = -1; hoverArrowRow = -1; hoverArrowDir = 0; hoverCancel = false
            needsDisplay = true
        }
        setHandCursor(false)
    }

    override func scrollWheel(with event: NSEvent) {
        guard rows.count > visibleRows else { return }
        let maxScroll = rows.count - visibleRows
        let step = event.scrollingDeltaY > 0 ? -1 : event.scrollingDeltaY < 0 ? 1 : 0
        if step != 0 {
            let next = min(max(scroll + step, 0), maxScroll)
            if next != scroll { scroll = next; needsDisplay = true }
        }
    }

    override func mouseDown(with event: NSEvent) {
        gamepadMode = false
        clearTransient()
        let p = convert(event.locationInWindow, from: nil)
        defer { needsDisplay = true }
        if !cancelRect.isEmpty && cancelRect.contains(p) { cancelBuild(); return }
        let m = hitTab(p)
        if m >= 0 {
            if m != tab { tab = m; row = 0; scroll = 0; resetArmedPage = -1 }
            inPage = true
            return
        }
        let i = hitRow(p)
        guard i >= 0 else { return }
        inPage = true
        row = i
        let r = rows[i]
        if let action = r.action { action() }
        else {
            let dir = hitArrowDir(i, p.x)
            change(dir != 0 ? dir : 1)
        }
    }

    // Right-click never closes the launcher.
    override func rightMouseDown(with event: NSEvent) {}

    func text(_ s: String, _ f: NSFont, _ color: NSColor, _ rect: NSRect, _ align: NSTextAlignment = .left,
              shadow: Bool = false, oblique: CGFloat = 0) {
        let style = NSMutableParagraphStyle()
        style.alignment = align
        style.lineBreakMode = .byTruncatingTail
        var attributes: [NSAttributedString.Key: Any] = [.font: f, .foregroundColor: color, .paragraphStyle: style, .obliqueness: oblique]
        if shadow {
            let drop = NSShadow()
            drop.shadowColor = rgb(30, 22, 18, 220)
            drop.shadowOffset = NSSize(width: 2, height: -2)
            attributes[.shadow] = drop
        }
        let string = NSAttributedString(string: s, attributes: attributes)
        let height = min(rect.height, string.boundingRect(with: rect.size, options: [.usesLineFragmentOrigin]).height)
        string.draw(in: NSRect(x: rect.minX, y: rect.minY + (rect.height - height) / 2, width: rect.width, height: height))
    }

    func arrow(_ x: CGFloat, _ y: CGFloat, _ dx: CGFloat, _ dy: CGFloat, _ color: NSColor) {
        let path = NSBezierPath()
        path.move(to: NSPoint(x: x + 7 * dx, y: y + 7 * dy))
        path.line(to: NSPoint(x: x - 5 * dy, y: y - 5 * dx))
        path.line(to: NSPoint(x: x + 5 * dy, y: y + 5 * dx))
        path.close()
        color.setFill()
        path.fill()
    }

    func width(_ s: String, _ f: NSFont) -> CGFloat { NSAttributedString(string: s, attributes: [.font: f]).size().width }

    override func draw(_ dirtyRect: NSRect) {
        let w = bounds.width, h = bounds.height, side = LauncherView.side, topH = LauncherView.topH
        let panelW = LauncherView.panelW, inset = LauncherView.inset, rowH = LauncherView.rowH
        let tabY = LauncherView.tabY, tabH = LauncherView.tabH
        let sand = rgb(241, 197, 143), dark = rgb(42, 29, 21), muted = rgb(191, 178, 165), chrome = rgb(226, 228, 228)
        rgb(74, 60, 51).setFill()
        bounds.fill()
        background?.draw(in: bounds, from: .zero, operation: .copy, fraction: 1, respectFlipped: true, hints: nil)

        rgb(13, 10, 9).setFill()
        NSRect(x: 0, y: 0, width: w, height: topH).fill()
        let fadeStops: [CGFloat] = [0, 0.26, 1]
        NSGradient(colors: [rgb(13, 10, 9, 0), rgb(13, 10, 9, 230), rgb(13, 10, 9)], atLocations: fadeStops, colorSpace: .sRGB)?
            .draw(in: NSRect(x: 0, y: LauncherView.fadeY, width: w, height: h - LauncherView.fadeY), angle: 90)

        // Adaptive right-side prompts (Keyboard vs Xbox/PlayStation pad).
        let prompts: [(String, String)] = gamepadMode
            ? (playstationPad ? [("O", "BACK"), ("X", "SELECT"), ("", "CHANGE"), ("L1/R1", "PAGE")]
                              : [("B", "BACK"), ("A", "SELECT"), ("", "CHANGE"), ("LB/RB", "PAGE")])
            : [("Esc", "BACK"), ("Return", "SELECT"), ("", "CHANGE"), ("Q/E", "PAGE")]
        var x = w - side
        for (key, label) in prompts {
            x -= width(label, smallFont)
            text(label, smallFont, muted, NSRect(x: x, y: 0, width: width(label, smallFont) + 4, height: topH))
            let pillW: CGFloat = key.isEmpty ? 26 : width(key, smallFont) + 14
            x -= pillW + 6
            let pill = NSRect(x: x, y: topH / 2 - 10, width: pillW, height: 20)
            rgb(242, 227, 207).setFill()
            NSBezierPath(roundedRect: pill, xRadius: 10, yRadius: 10).fill()
            if key.isEmpty { arrow(x + 11, topH / 2, -1, 0, dark); arrow(x + 15, topH / 2, 1, 0, dark) }
            else { text(key, smallFont, dark, pill, .center) }
            x -= 18
        }

        // Left status text bounded strictly left of prompts so it never overlaps.
        let fullLeft = (pending != nil ? "" : "DEAD OR ALIVE 2 ULTIMATE  \u{00B7}  ") + (built ? "READY TO PLAY" : "NOT BUILT YET")
            + (pending != nil ? "  \u{00B7}  UPDATE AVAILABLE" : "")
        let shortLeft = "DOA2U  \u{00B7}  " + (built ? "READY TO PLAY" : "NOT BUILT YET") + (pending != nil ? "  \u{00B7}  UPDATE" : "")
        let leftAvail = max(80, x - side)
        let leftText = width(fullLeft, smallFont) <= leftAvail ? fullLeft : shortLeft
        text(leftText, smallFont, muted, NSRect(x: side, y: 0, width: leftAvail, height: topH))

        // Logo in the sky at the right, as in launcher.cs.
        let logoRight = w - 44, two = width("2", bigFont)
        text("2", bigFont, chrome, NSRect(x: 0, y: 60, width: logoRight, height: 74), .right, shadow: true, oblique: 0.2)
        text("DEAD OR ALIVE", logoFont, chrome, NSRect(x: 0, y: 78, width: logoRight - two - 8, height: 46), .right, shadow: true, oblique: 0.2)
        text("ULTIMATE", ultimateFont, chrome, NSRect(x: 0, y: 124, width: logoRight - 4, height: 30), .right, shadow: true)

        // The settings panel: tabs, scrollable rows, optional task strip, then info.
        rgb(13, 10, 9, 195).setFill()
        NSRect(x: 0, y: topH, width: panelW, height: h - topH).fill(using: .sourceOver)
        let tabW = (panelW - 2 * inset) / CGFloat(pages.count)
        tabs = pages.enumerated().map { m, p in
            let rect = NSRect(x: inset + CGFloat(m) * tabW, y: tabY, width: tabW, height: tabH)
            if m == tab && !inPage {
                rgb(232, 191, 138, 80).setFill()
                rect.fill(using: .sourceOver)
                sand.setStroke()
                let border = NSBezierPath(rect: rect.insetBy(dx: 0.5, dy: 0.5))
                border.lineWidth = 1.5
                border.stroke()
            } else if m == hoverTab && m != tab {
                rgb(232, 191, 138, 35).setFill()
                rect.fill(using: .sourceOver)
            }
            let tc: NSColor = m == tab ? (inPage ? rgb(255, 243, 228) : .white)
                : (m == hoverTab ? rgb(232, 222, 212) : rgb(169, 156, 144))
            text(p.name, tabFont, tc, rect, .center)
            if m == tab {
                let tw = width(p.name, tabFont)
                NSGradient(starting: rgb(247, 220, 181), ending: rgb(201, 138, 85))?
                    .draw(in: NSRect(x: rect.midX - tw / 2, y: tabY + tabH, width: tw, height: 3), angle: 0)
            }
            return rect
        }
        rgb(255, 255, 255, 36).setFill()
        NSRect(x: inset, y: LauncherView.listY - 6, width: panelW - 2 * inset, height: 1).fill(using: .sourceOver)

        // Scrollable rows with fixed stationary < and > hit zones.
        let page = pages[tab]
        clampScroll()
        let vis = visibleRows
        let endRow = min(page.rows.count, scroll + vis)
        for i in scroll..<endRow {
            let r = page.rows[i]
            let y = LauncherView.listY + CGFloat(i - scroll) * rowH, mid = y + rowH / 2
            let selected = inPage && i == row
            if selected {
                rgb(232, 191, 138, 48).setFill()
                NSRect(x: inset - 6, y: y, width: panelW - 2 * inset + 6, height: rowH).fill(using: .sourceOver)
            }
            text(r.label.uppercased(), tabFont, selected ? .white : rgb(198, 182, 166),
                 NSRect(x: inset, y: y, width: LauncherView.arrowLeftX - inset - 8, height: rowH))
            if r.action != nil {
                var verb = r.names[r.index].uppercased()
                if r.label == "Defaults" && resetArmedPage == tab && Date() < resetArmedUntil { verb = "CONFIRM" }
                let cancelStyle = r === buildRow && buildProcess != nil
                let pillW = max(72, width(verb, smallFont) + 22)
                let pill = NSRect(x: LauncherView.valueRight - pillW, y: mid - 11, width: pillW, height: 22)
                let bg = cancelStyle ? rgb(210, 82, 72, selected ? 255 : 190) : (selected ? sand : rgb(241, 197, 143, 40))
                bg.setFill()
                NSBezierPath(roundedRect: pill, xRadius: 11, yRadius: 11).fill()
                text(verb, smallFont, cancelStyle ? .white : (selected ? dark : sand), pill, .center)
            } else {
                let value = r.names[r.index].uppercased()
                let leftHot = hoverArrowRow == i && hoverArrowDir < 0
                let rightHot = hoverArrowRow == i && hoverArrowDir > 0
                if leftHot { rgb(241, 197, 143, 45).setFill(); NSRect(x: LauncherView.arrowLeftX, y: y + 4, width: LauncherView.arrowHitW, height: rowH - 8).fill(using: .sourceOver) }
                if rightHot { rgb(241, 197, 143, 45).setFill(); NSRect(x: LauncherView.arrowRightX, y: y + 4, width: LauncherView.arrowHitW, height: rowH - 8).fill(using: .sourceOver) }
                let baseArrow = selected ? sand : rgb(241, 197, 143, 130)
                arrow(LauncherView.arrowLeftX + LauncherView.arrowHitW / 2 + 2, mid, -1, 0, leftHot ? .white : baseArrow)
                arrow(LauncherView.arrowRightX + LauncherView.arrowHitW / 2 - 2, mid, 1, 0, rightHot ? .white : baseArrow)
                let valRect = NSRect(x: LauncherView.arrowLeftX + LauncherView.arrowHitW, y: y,
                                     width: LauncherView.arrowRightX - (LauncherView.arrowLeftX + LauncherView.arrowHitW), height: rowH)
                text(value, menuFont, selected ? .white : rgb(232, 222, 212), valRect, .center)
            }
        }

        // Scrollbar whenever the current page has more rows than fit.
        if page.rows.count > vis {
            let trackX = panelW - inset - 2
            let trackH = CGFloat(vis) * rowH
            let thumbH = max(20, trackH * CGFloat(vis) / CGFloat(page.rows.count))
            let thumbY = LauncherView.listY + (trackH - thumbH) * CGFloat(scroll) / CGFloat(max(1, page.rows.count - vis))
            rgb(255, 255, 255, 28).setFill()
            NSRect(x: trackX, y: LauncherView.listY, width: 3, height: trackH).fill(using: .sourceOver)
            rgb(241, 197, 143, 180).setFill()
            NSRect(x: trackX, y: thumbY, width: 3, height: thumbH).fill(using: .sourceOver)
        }

        // Dedicated task strip so row help descriptions remain visible during builds.
        cancelRect = .zero
        if hasTaskBar {
            rgb(232, 191, 138, 32).setFill()
            NSRect(x: inset, y: LauncherView.taskBarY, width: panelW - 2 * inset, height: LauncherView.taskBarH).fill(using: .sourceOver)
            var textRight = panelW - inset - 8
            if buildProcess != nil {
                cancelRect = NSRect(x: panelW - inset - 66, y: LauncherView.taskBarY + 2, width: 62, height: LauncherView.taskBarH - 4)
                (hoverCancel ? rgb(224, 96, 86) : rgb(186, 68, 60)).setFill()
                NSBezierPath(roundedRect: cancelRect, xRadius: 10, yRadius: 10).fill()
                text("CANCEL", smallFont, .white, cancelRect, .center)
                textRight = cancelRect.minX - 6
            }
            text(taskProgress ?? "Working...", smallFont, sand,
                 NSRect(x: inset + 8, y: LauncherView.taskBarY, width: max(40, textRight - (inset + 8)), height: LauncherView.taskBarH))
        }

        // Separator line + focused row's/page's information, or transient notice (up to two lines).
        rgb(255, 255, 255, 36).setFill()
        NSRect(x: inset, y: LauncherView.infoDividerY, width: panelW - 2 * inset, height: 1).fill(using: .sourceOver)
        let style = NSMutableParagraphStyle()
        style.lineBreakMode = .byWordWrapping
        NSAttributedString(string: notice ?? (inPage ? rows[row].info : page.info),
                           attributes: [.font: infoFont, .foregroundColor: rgb(216, 202, 188), .paragraphStyle: style])
            .draw(with: NSRect(x: inset, y: LauncherView.infoY, width: panelW - 2 * inset, height: 36),
                  options: [.usesLineFragmentOrigin, .truncatesLastVisibleLine])
    }
}

final class Letterbox: NSView {
    override func draw(_ dirtyRect: NSRect) {
        NSColor.black.setFill()
        bounds.fill()
    }

    override func resizeSubviews(withOldSize oldSize: NSSize) {
        guard let scene = subviews.first else { return }
        let s = min(bounds.width / 960, bounds.height / 540)
        scene.frame = NSRect(x: (bounds.width - 960 * s) / 2, y: (bounds.height - 540 * s) / 2,
                             width: 960 * s, height: 540 * s)
        scene.setBoundsSize(NSSize(width: 960, height: 540))
    }
}

final class Launcher: NSObject, NSApplicationDelegate, NSWindowDelegate {
    let window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 960, height: 540),
                          styleMask: [.titled, .closable, .miniaturizable, .resizable],
                          backing: .buffered, defer: false)
    let view = LauncherView(frame: NSRect(x: 0, y: 0, width: 960, height: 540))
    var launched = false

    func applicationDidFinishLaunching(_ notification: Notification) {
        view.onPlay = { [unowned self] in self.play() }
        if updaterAvailable && view.checkAtStart.index == 1 { view.update(quiet: true) }
        window.title = "Dead or Alive 2 Ultimate"
        if let icon = NSImage(contentsOf: root.appendingPathComponent("private/launcher-icon.png")) {
            NSApp.applicationIconImage = icon
        }
        window.delegate = self
        let letterbox = Letterbox(frame: view.frame)
        letterbox.addSubview(view)
        window.contentView = letterbox
        window.contentAspectRatio = view.frame.size
        window.acceptsMouseMovedEvents = true
        window.makeFirstResponder(view)
        window.center()
        window.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
    }

    func play() {
        guard settingsReadable else {
            launched = true
            NSApp.terminate(nil)
            return
        }
        do {
            try FileManager.default.createDirectory(
                at: settingsURL.deletingLastPathComponent(), withIntermediateDirectories: true)
            settings.merge(view.chosen) { $1 }
            let data = try JSONSerialization.data(
                withJSONObject: settings, options: [.prettyPrinted, .sortedKeys])
            try data.write(to: settingsURL, options: .atomic)
        } catch {
            NSAlert(error: error).runModal()
            return
        }
        launched = true
        NSApp.terminate(nil)
    }

    // Settings hold after a plain quit too, so the game plays with them later.
    func keepSettings() {
        guard !launched, settingsReadable else { return }
        var kept = view.chosen
        if view.screen.index == screens.firstIndex(of: screenSetting()) ?? 3, let saved = settings["screen"] {
            kept["screen"] = saved
        }
        settings.merge(kept) { $1 }
        try? FileManager.default.createDirectory(at: settingsURL.deletingLastPathComponent(), withIntermediateDirectories: true)
        try? JSONSerialization.data(withJSONObject: settings, options: [.prettyPrinted, .sortedKeys]).write(to: settingsURL, options: .atomic)
    }

    func windowShouldClose(_ sender: NSWindow) -> Bool { !view.exitBlocked() }

    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        view.exitBlocked() ? .terminateCancel : .terminateNow
    }

    func windowWillClose(_ notification: Notification) {
        keepSettings()
        if !launched { exit(1) }
    }

    func applicationWillTerminate(_ notification: Notification) {
        keepSettings()
        exit(launched ? 0 : 1)
    }
}

let app = NSApplication.shared
app.setActivationPolicy(.regular)
let launcher = Launcher()
app.delegate = launcher
app.run()
exit(launcher.launched ? 0 : 1)
