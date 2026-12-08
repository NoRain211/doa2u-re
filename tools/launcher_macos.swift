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
let fpsValues = [60, 120, 180, 240]

var settings: [String: Any] = [:]
var settingsReadable = true
if FileManager.default.fileExists(atPath: settingsURL.path) {
    if let data = try? Data(contentsOf: settingsURL) {
        if let text = String(data: data, encoding: .utf8) {
            let trimmed = text.trimmingCharacters(in: .whitespacesAndNewlines)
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
    var section: String?
    var isToggle: Bool
    var action: (() -> Void)?
    init(_ label: String, _ info: String, _ names: [String], _ index: Int, defaultIndex: Int = 0,
         isToggle: Bool = false, section: String? = nil) {
        self.label = label; self.info = info; self.names = names
        self.index = max(0, index); self.defaultIndex = max(0, defaultIndex)
        self.isToggle = isToggle; self.section = section
    }
}

struct Page { let name: String; let info: String; let rows: [Row]; let hasDefaults: Bool }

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
    static let w: CGFloat = 960, h: CGFloat = 540, topH: CGFloat = 38, railW: CGFloat = 208
    static let contentX: CGFloat = railW + 28, contentRight: CGFloat = w - 28, contentW: CGFloat = contentRight - contentX
    static let headerY: CGFloat = topH + 14, listTopY: CGFloat = topH + 62
    static let gameHeroH: CGFloat = 196, gameListTopY: CGFloat = topH + 14 + gameHeroH + 16
    static let footerY: CGFloat = h - 52, footerH: CGFloat = 52
    static let taskBarH: CGFloat = 30, taskBarY: CGFloat = footerY - taskBarH - 8
    static let rowH: CGFloat = 32, rowGap: CGFloat = 2, gameRowH: CGFloat = 42, sectionH: CGFloat = 22, sectionGap: CGFloat = 8
    static let gamePage = 0, videoPage = 1, updatePage = 4
    static let discordUrl = "https://discord.gg/56TGGxZnE3"

    static let defaultHeightIdx = heights.lastIndex(where: { $0 <= screenHeight }) ?? 0

    let resolution = Row("Resolution", "Sets the render height; width follows the chosen aspect ratio",
                         heights.map { "\($0)p" }, heights.lastIndex(where: { $0 <= intSetting("height", screenHeight) }) ?? 0,
                         defaultIndex: LauncherView.defaultHeightIdx, section: "Display")
    let displayMode = Row("Display Mode", "Windowed, borderless fullscreen over the monitor, or exclusive fullscreen",
                          ["Windowed", "Borderless", "Fullscreen"],
                          displayModes.firstIndex(of: stringSetting("displayMode", "borderless")) ?? 1, defaultIndex: 1)
    let screen = Row("Aspect Ratio", "Widescreen widens the game's camera; 16:9 menus keep their original proportions", screens,
                     screens.firstIndex(of: screenSetting()) ?? 3, defaultIndex: 1)
    let fps = Row("Frame Rate", "120-240 fps interpolates smoothly; 60 keeps original pacing, netplay-safe",
                  fpsValues.map { "\($0) fps" }, fpsValues.firstIndex(of: intSetting("fps", 60)) ?? 0, defaultIndex: 0)
    let msaa = Row("MSAA", "Smooths polygon edges; falls back to the GPU's highest supported sample count",
                   samples.map { $0 == 1 ? "Off" : "\($0)x" }, samples.lastIndex(where: { $0 <= intSetting("msaa", 8) }) ?? 0,
                   defaultIndex: samples.count - 1, section: "Image Quality")
    let smaa = Row("SMAA", "Applies SMAA Ultra post-process anti-aliasing after MSAA", ["Off", "On"],
                   boolSetting("smaa", true) ? 1 : 0, defaultIndex: 1, isToggle: true)
    let sharpen = Row("Sharpening", "Sharpens the picture with AMD FidelityFX CAS after anti-aliasing",
                      ["Off", "Low", "Medium", "High"], sharpens.firstIndex(of: stringSetting("sharpen", "off")) ?? 0, defaultIndex: 0)
    let ao = Row("Ambient Occlusion", "Darkens creases and contact areas; Off leaves the picture as originally rendered",
                 ["Off", "On"], boolSetting("ambientOcclusion", false) ? 1 : 0, defaultIndex: 0, isToggle: true)
    let lighting = Row("Lighting", "Per-pixel smooths fighter and stage lighting; Original is Xbox vertex lighting",
                       ["Original", "Per-pixel"], stringSetting("lighting", "original") == "per-pixel" ? 1 : 0, defaultIndex: 0)
    let surround = Row("Output", "5.1 plays the game's native surround mix", ["Stereo", "5.1"],
                       boolSetting("surround", false) ? 1 : 0, defaultIndex: 0, section: "Sound")
    let hitVoices: Row = {
        let on = boolSetting("hitVoices", true)
        let vol = stringSetting("hitVoiceVolume", "normal")
        let idx = !on ? 0 : vol == "quiet" ? 1 : vol == "loud" ? 3 : 2
        return Row("Hit Voices", "Imported DOA4 hit grunts and KO voices in offline fights",
                   ["Off", "Quiet", "Normal", "Loud"], idx, defaultIndex: 2, section: "DOA4 Hit Voices")
    }()
    let intro = Row("Intro Movies", "Skip jumps straight to the title screen at boot", ["Play", "Skip"],
                    boolSetting("skipIntro", false) ? 1 : 0, defaultIndex: 0, section: "Experience")
    let playRow = Row("Start Game", "Saves your settings and launches the game (F5 or Cmd+Return from any page)", ["Launch"], 0)
    let chooseGame = Row("Disc 2 ISO", "", ["Choose ISO"], 0)
    let buildRow = Row("Build Game", "Builds the game from your Disc 2 ISO (~10 minutes)", ["Build"], 0)
    let updateRow = Row("Release Check", updaterAvailable ? "Choose Check to look for a newer release"
                        : "Updates are for the release ZIP; this is a source checkout", ["Check"], 0, section: "Release Updates")
    let checkAtStart = Row("Check at Startup", "Looks for a newer release automatically when the launcher opens", ["Off", "On"],
                           boolSetting("checkUpdates", true) ? 1 : 0, defaultIndex: 1, isToggle: true)
    let unlock = Row("Unlocks", "Earn offers only profile-earned items; Everything never overwrites your save",
                     ["Everything", "Earn"], boolSetting("unlockAll", true) ? 0 : 1, defaultIndex: 0)
    let freeCamera = Row("Free Camera", "Press F1 or click the right stick to fly the camera and take screenshots", ["Off", "On"],
                         boolSetting("freeCamera", false) ? 1 : 0, defaultIndex: 0, isToggle: true, section: "Tools")
    let cpuCostumes = Row("CPU Costumes", "Random dresses CPU opponents in any unlocked costume; offline only", ["Default", "Random"],
                          boolSetting("randomCpuCostumes", false) ? 1 : 0, defaultIndex: 0)
    let dedication = Row("Dedication Card", "Tomonobu Itagaki memorial card before the Story Mode credits", ["Show", "Hide"],
                         boolSetting("dedicationCard", true) ? 0 : 1, defaultIndex: 0)
    let textureDump = Row("Texture Dump", "Writes each texture once to textures/dumps for editing; may stutter while writing",
                          ["Off", "PNG", "DDS"], dumps.firstIndex(of: stringSetting("textureDump", "off")) ?? 0, defaultIndex: 0)
    let keyboardPort = Row("Keyboard Player", "Which player port the keyboard controls when a controller is also plugged in",
                           ["P1", "P2", "P3", "P4"], { let port = intSetting("keyboardPort", 0); return (0...3).contains(port) ? port : 0 }(),
                           defaultIndex: 0, section: "Controls")

    lazy var pages: [Page] = [
        Page(name: "Game", info: "Starts the game, or builds it from your own Disc 2 ISO",
             rows: [playRow, chooseGame, buildRow], hasDefaults: false),
        Page(name: "Video", info: "Display, frame rate, anti-aliasing, post-processing, and aspect ratio settings",
             rows: [resolution, displayMode, screen, fps, msaa, smaa, sharpen, ao, lighting], hasDefaults: true),
        Page(name: "Audio", info: "Surround output and imported DOA4 hit voice volume",
             rows: [surround, hitVoices], hasDefaults: true),
        Page(name: "Gameplay", info: "Boot behavior, unlocks, costumes, free camera, texture dumping, and keyboard port",
             rows: [intro, unlock, cpuCostumes, dedication, freeCamera, textureDump, keyboardPort], hasDefaults: true),
        Page(name: "Updates", info: updaterAvailable ? "Checks GitHub for a newer release and installs it"
             : "Updates are for the release ZIP; this is a source checkout",
             rows: [updateRow, checkAtStart], hasDefaults: true),
    ]

    var tab = LauncherView.gamePage, row = isBuilt() ? 0 : 1, inPage = true
    var scrollPx: CGFloat = 0, maxScrollPx: CGFloat = 0
    var hoverTab = -1, hoverRow = -1, hoverSeg = -1
    var hoverCancel = false, hoverPlay = false, hoverReset = false, hoverDiscord = false
    var usingHandCursor = false
    var resetArmedPage = -1
    var resetArmedUntil = Date.distantPast
    var notice: String?
    var taskProgress: String?
    var cancelRect: NSRect = .zero
    var playRect: NSRect = .zero
    var resetRect: NSRect = .zero
    var discordRect: NSRect = .zero
    var rowRects: [NSRect] = []
    var segRects: [[NSRect]] = []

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

    let titleFont = NSFont.systemFont(ofSize: 20, weight: .bold)
    let sectionFont = NSFont.systemFont(ofSize: 11.5, weight: .semibold)
    let navFont = NSFont.systemFont(ofSize: 13.5, weight: .semibold)
    let rowFont = NSFont.systemFont(ofSize: 13.5, weight: .regular)
    let rowBoldFont = NSFont.systemFont(ofSize: 13.5, weight: .semibold)
    let ctrlFont = NSFont.systemFont(ofSize: 12, weight: .semibold)
    let metaFont = NSFont.systemFont(ofSize: 12, weight: .regular)
    let ctaFont = NSFont.systemFont(ofSize: 14, weight: .bold)
    let smallFont = NSFont.systemFont(ofSize: 11, weight: .semibold)
    let ultimateFont = font("HelveticaNeue-BoldItalic", 17)
    let logoFont = font("Arial-Black", 24), bigFont = font("Arial-Black", 44)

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
    var listStartY: CGFloat { tab == LauncherView.gamePage ? LauncherView.gameListTopY : LauncherView.listTopY }
    var listBottom: CGFloat { hasTaskBar ? LauncherView.taskBarY - 6 : LauncherView.footerY - 8 }
    var currentRowH: CGFloat { tab == LauncherView.gamePage ? LauncherView.gameRowH : LauncherView.rowH }

    func computeRowLayout() -> ([CGFloat], CGFloat) {
        var yTops: [CGFloat] = []
        yTops.reserveCapacity(rows.count)
        var y: CGFloat = 0
        let rh = currentRowH
        for (i, r) in rows.enumerated() {
            if r.section != nil {
                if i > 0 { y += LauncherView.sectionGap }
                y += LauncherView.sectionH
            }
            yTops.append(y)
            y += rh + LauncherView.rowGap
        }
        return (yTops, y)
    }

    func clampScroll() {
        guard !rows.isEmpty else { row = 0; scrollPx = 0; maxScrollPx = 0; return }
        row = min(max(row, 0), rows.count - 1)
        let (yTops, totalH) = computeRowLayout()
        let viewH = max(40, listBottom - listStartY)
        maxScrollPx = max(0, totalH - viewH)
        var rowTop = yTops[row]
        if rows[row].section != nil { rowTop = max(0, rowTop - LauncherView.sectionH) }
        let rowBot = yTops[row] + currentRowH
        if rowTop < scrollPx { scrollPx = rowTop }
        else if rowBot > scrollPx + viewH { scrollPx = rowBot - viewH }
        scrollPx = min(max(scrollPx, 0), maxScrollPx)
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
            "fps": fpsValues[fps.index],
            "skipIntro": intro.index == 1,
            "surround": surround.index == 1,
            "hitVoices": hitVoices.index != 0,
            "checkUpdates": checkAtStart.index == 1,
            "unlockAll": unlock.index == 0,
            "freeCamera": freeCamera.index == 1,
            "randomCpuCostumes": cpuCostumes.index == 1,
            "dedicationCard": dedication.index == 0,
            "textureDump": dumps[textureDump.index],
            "keyboardPort": keyboardPort.index,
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
            scrollPx = 0
            return
        }
        gameSource = path
        settings["game_source"] = path
        showGame()
        tab = LauncherView.gamePage
        inPage = true
        row = 2
        scrollPx = 0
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
            notice = "Build complete. Choose Play (or press F5) to start"
            if tab == LauncherView.gamePage { inPage = true; row = 0; scrollPx = 0 }
        } else {
            let tail = logTail()
            let base = tail.hasPrefix("Build failed") ? tail : "Build failed: " + tail
            notice = base + " (see private/build.log)"
            if tab == LauncherView.gamePage { inPage = true; row = 2; scrollPx = 0 }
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
        guard pages[tab].hasDefaults else { return }
        let now = Date()
        if resetArmedPage == tab && now < resetArmedUntil {
            for r in rows where r.action == nil { r.index = r.defaultIndex }
            resetArmedPage = -1
            notice = "Defaults restored on \(pages[tab].name)"
        } else {
            resetArmedPage = tab
            resetArmedUntil = now.addingTimeInterval(4)
            notice = "Click Confirm Reset? again to restore defaults on \(pages[tab].name)"
        }
    }

    @discardableResult
    func change(_ delta: Int) -> Bool {
        let r = rows[row]
        guard r.action == nil else { return false }
        r.index = wrapIndex(r.index + delta, r.names.count)
        return true
    }

    func waitForInstall() -> Bool {
        guard installing else { return false }
        tab = LauncherView.updatePage
        inPage = true
        row = 0
        scrollPx = 0
        notice = "Wait for the update to finish"
        needsDisplay = true
        return true
    }

    func startGame() {
        if waitForInstall() { return }
        if buildProcess != nil {
            tab = LauncherView.gamePage; inPage = true; row = 2; scrollPx = 0
            notice = "Wait for the build to finish"
            return
        }
        if !built {
            tab = LauncherView.gamePage; inPage = true; row = gameSource.isEmpty ? 1 : 2; scrollPx = 0
            notice = "Build the game first"
            return
        }
        onPlay()
    }

    func pressPrimaryCta() {
        if waitForInstall() { return }
        if buildProcess != nil { notice = "Wait for the build to finish"; return }
        if built { startGame(); return }
        if !gameSource.isEmpty { tab = LauncherView.gamePage; inPage = true; row = 2; scrollPx = 0; startBuild(); return }
        tab = LauncherView.gamePage; inPage = true; row = 1; scrollPx = 0
        chooseGameDisc()
    }

    func switchPage(_ delta: Int) {
        tab = wrapIndex(tab + delta, pages.count)
        row = 0
        scrollPx = 0
        hoverRow = -1
        hoverSeg = -1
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
            if dy != 0 { switchPage(dy) }
            else if dx > 0 { accept() }
        } else if dx != 0 {
            if !change(dx) && dx < 0 { inPage = false }
        } else if dy != 0 {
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
        guard p.y >= listStartY, p.y < listBottom else { return -1 }
        for (i, rect) in rowRects.enumerated() where !rect.isEmpty && rect.contains(p) { return i }
        return -1
    }
    func hitSeg(_ rowIdx: Int, _ p: NSPoint) -> Int {
        guard rowIdx >= 0, rowIdx < segRects.count else { return -1 }
        for (s, rect) in segRects[rowIdx].enumerated() where rect.contains(p) { return s }
        return -1
    }

    func setHandCursor(_ hand: Bool) {
        guard hand != usingHandCursor else { return }
        usingHandCursor = hand
        (hand ? NSCursor.pointingHand : NSCursor.arrow).set()
    }

    override func mouseMoved(with event: NSEvent) {
        let p = convert(event.locationInWindow, from: nil)
        let m = hitTab(p), i = hitRow(p), s = hitSeg(i, p)
        let overCancel = !cancelRect.isEmpty && cancelRect.contains(p)
        let overPlay = !playRect.isEmpty && playRect.contains(p)
        let overReset = !resetRect.isEmpty && resetRect.contains(p)
        let overDiscord = !discordRect.isEmpty && discordRect.contains(p)
        setHandCursor(m >= 0 || i >= 0 || overCancel || overPlay || overReset || overDiscord)
        var dirty = false
        if m != hoverTab { hoverTab = m; dirty = true }
        if overCancel != hoverCancel { hoverCancel = overCancel; dirty = true }
        if overPlay != hoverPlay { hoverPlay = overPlay; dirty = true }
        if overReset != hoverReset { hoverReset = overReset; dirty = true }
        if overDiscord != hoverDiscord { hoverDiscord = overDiscord; dirty = true }
        if i != hoverRow || s != hoverSeg { hoverRow = i; hoverSeg = s; dirty = true }
        if i >= 0 && (i != row || !inPage) { row = i; inPage = true; dirty = true }
        if dirty { needsDisplay = true }
    }

    override func mouseExited(with event: NSEvent) {
        if hoverTab >= 0 || hoverRow >= 0 || hoverCancel || hoverPlay || hoverReset || hoverDiscord {
            hoverTab = -1; hoverRow = -1; hoverSeg = -1
            hoverCancel = false; hoverPlay = false; hoverReset = false; hoverDiscord = false
            needsDisplay = true
        }
        setHandCursor(false)
    }

    override func scrollWheel(with event: NSEvent) {
        guard maxScrollPx > 0.5 else { return }
        let delta: CGFloat = event.hasPreciseScrollingDeltas ? -event.scrollingDeltaY : (event.scrollingDeltaY > 0 ? -48 : event.scrollingDeltaY < 0 ? 48 : 0)
        if delta != 0 {
            let next = min(max(scrollPx + delta, 0), maxScrollPx)
            if abs(next - scrollPx) > 0.5 { scrollPx = next; needsDisplay = true }
        }
    }

    override func mouseDown(with event: NSEvent) {
        gamepadMode = false
        clearTransient()
        let p = convert(event.locationInWindow, from: nil)
        defer { needsDisplay = true }
        if !discordRect.isEmpty && discordRect.contains(p) {
            if let url = URL(string: LauncherView.discordUrl) { NSWorkspace.shared.open(url) }
            return
        }
        if !playRect.isEmpty && playRect.contains(p) { pressPrimaryCta(); return }
        if !resetRect.isEmpty && resetRect.contains(p) { resetCurrentPage(); return }
        if !cancelRect.isEmpty && cancelRect.contains(p) { cancelBuild(); return }
        let m = hitTab(p)
        if m >= 0 {
            if m != tab { tab = m; row = 0; scrollPx = 0; hoverRow = -1; hoverSeg = -1; resetArmedPage = -1 }
            inPage = true
            return
        }
        let i = hitRow(p)
        guard i >= 0, i < rows.count else { return }
        inPage = true
        row = i
        let r = rows[i]
        if let action = r.action { action() }
        else if r.isToggle { change(1) }
        else {
            let seg = hitSeg(i, p)
            if seg >= 0 && seg < r.names.count { r.index = seg }
            else { change(1) }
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
            drop.shadowColor = rgb(20, 14, 10, 230)
            drop.shadowOffset = NSSize(width: 2, height: -2)
            attributes[.shadow] = drop
        }
        let string = NSAttributedString(string: s, attributes: attributes)
        let height = min(rect.height, string.boundingRect(with: rect.size, options: [.usesLineFragmentOrigin]).height)
        string.draw(in: NSRect(x: rect.minX, y: rect.minY + (rect.height - height) / 2, width: rect.width, height: height))
    }

    func width(_ s: String, _ f: NSFont) -> CGFloat { NSAttributedString(string: s, attributes: [.font: f]).size().width }

    func rowDetail(_ r: Row) -> String? {
        if r === chooseGame { return gameSource.isEmpty ? "No ISO selected" : (gameSource as NSString).lastPathComponent }
        if r === buildRow { return built ? "Built and ready" : "Not built yet" }
        if r === updateRow {
            if let p = pending { return "v\(p) available" }
            return updaterAvailable ? "Up to date" : "Source checkout"
        }
        return nil
    }

    func rowVerb(_ r: Row) -> String {
        if r === buildRow { return buildProcess != nil ? "Cancel" : (built ? "Rebuild" : "Build") }
        return r.names.first ?? "Open"
    }

    override func draw(_ dirtyRect: NSRect) {
        let w = LauncherView.w, h = LauncherView.h, topH = LauncherView.topH, railW = LauncherView.railW
        let contentX = LauncherView.contentX, contentRight = LauncherView.contentRight, contentW = LauncherView.contentW
        let headerY = LauncherView.headerY, footerY = LauncherView.footerY, footerH = LauncherView.footerH
        let gold = rgb(229, 181, 123), goldHover = rgb(240, 198, 145)
        let ink = rgb(243, 236, 228), inkSoft = rgb(206, 196, 187), muted = rgb(158, 147, 137), darkInk = rgb(26, 19, 13)
        let readyDot = rgb(107, 203, 139), danger = rgb(201, 77, 69), dangerHover = rgb(222, 95, 86), chrome = rgb(226, 228, 228)
        let hairline = rgb(255, 255, 255, 18)

        // Obsidian base + softened atmospheric backdrop across right workspace.
        rgb(16, 13, 12).setFill()
        bounds.fill()
        background?.draw(in: bounds, from: .zero, operation: .sourceOver, fraction: 1, respectFlipped: true, hints: nil)
        NSGradient(starting: rgb(16, 13, 12, 236), ending: rgb(16, 13, 12, 212))?
            .draw(in: NSRect(x: railW, y: topH, width: w - railW, height: h - topH), angle: 0)

        // Left navigation rail.
        rgb(18, 15, 14, 248).setFill()
        NSRect(x: 0, y: topH, width: railW, height: h - topH).fill(using: .sourceOver)
        hairline.setFill()
        NSRect(x: railW, y: topH, width: 1, height: h - topH).fill(using: .sourceOver)

        // Slim top status bar.
        rgb(14, 12, 11, 248).setFill()
        NSRect(x: 0, y: 0, width: w, height: topH).fill(using: .sourceOver)
        hairline.setFill()
        NSRect(x: 0, y: topH, width: w, height: 1).fill(using: .sourceOver)

        let brand = "DEAD OR ALIVE 2 ULTIMATE"
        let brandW = width(brand, smallFont)
        text(brand, smallFont, inkSoft, NSRect(x: 18, y: 0, width: brandW + 4, height: topH))
        let dotX = 18 + brandW + 14
        (pending != nil ? gold : (built ? readyDot : gold)).setFill()
        NSBezierPath(ovalIn: NSRect(x: dotX, y: topH / 2 - 3.5, width: 7, height: 7)).fill()
        let statusLabel = pending != nil ? "Update available" : (built ? "Ready to play" : "Not built yet")
        text(statusLabel, metaFont, muted, NSRect(x: dotX + 12, y: 0, width: 220, height: topH))

        // Left navigation items.
        var ny = topH + 16
        tabs = pages.enumerated().map { m, p in
            let nr = NSRect(x: 12, y: ny, width: railW - 24, height: 38)
            let active = m == tab, hovered = m == hoverTab
            let path = NSBezierPath(roundedRect: nr, xRadius: 7, yRadius: 7)
            if active {
                (inPage ? rgb(229, 181, 123, 28) : rgb(229, 181, 123, 52)).setFill()
                path.fill()
                (inPage ? rgb(229, 181, 123, 75) : gold).setStroke()
                path.lineWidth = 1.25
                path.stroke()
            } else if hovered {
                rgb(255, 255, 255, 14).setFill()
                path.fill()
            }
            text(p.name, active ? navFont : rowFont, active || hovered ? ink : inkSoft,
                 NSRect(x: nr.minX + 14, y: nr.minY, width: nr.width - 36, height: nr.height))
            if active || (m == LauncherView.updatePage && pending != nil) {
                gold.setFill()
                NSBezierPath(ovalIn: NSRect(x: nr.maxX - 18, y: nr.midY - 3, width: 6, height: 6)).fill()
            }
            ny += 42
            return nr
        }

        // Bottom pinned primary Play CTA + quiet Discord link.
        hairline.setFill()
        NSRect(x: 16, y: h - 118, width: railW - 32, height: 1).fill(using: .sourceOver)
        playRect = NSRect(x: 14, y: h - 104, width: railW - 28, height: 42)
        let canPlay = built && buildProcess == nil && !installing
        let primaryGold = canPlay || (!built && !gameSource.isEmpty && buildProcess == nil)
        let playPath = NSBezierPath(roundedRect: playRect, xRadius: 8, yRadius: 8)
        (primaryGold ? (hoverPlay ? goldHover : gold) : (hoverPlay ? rgb(255, 255, 255, 28) : rgb(255, 255, 255, 16))).setFill()
        playPath.fill()
        if !primaryGold { rgb(255, 255, 255, 36).setStroke(); playPath.lineWidth = 1; playPath.stroke() }
        let ctaLabel = buildProcess != nil ? "Working..." : (built ? "Play" : (gameSource.isEmpty ? "Choose ISO" : "Build Game"))
        text(ctaLabel, ctaFont, primaryGold ? darkInk : ink, playRect, .center)
        if canPlay {
            text(gamepadMode ? "START" : "F5", smallFont, rgb(26, 19, 13, 150),
                 NSRect(x: playRect.minX, y: playRect.minY, width: playRect.width - 12, height: playRect.height), .right)
        }

        discordRect = NSRect(x: 14, y: h - 50, width: railW - 28, height: 32)
        if hoverDiscord {
            rgb(88, 101, 242, 48).setFill()
            NSBezierPath(roundedRect: discordRect, xRadius: 6, yRadius: 6).fill()
        }
        text("Join Discord", metaFont, hoverDiscord ? ink : muted,
             NSRect(x: discordRect.minX + 14, y: discordRect.minY, width: discordRect.width - 20, height: discordRect.height))

        // Right workspace header or Game hero banner.
        let page = pages[tab]
        resetRect = .zero
        if tab == LauncherView.gamePage {
            let hero = NSRect(x: contentX, y: headerY, width: contentW, height: LauncherView.gameHeroH)
            let heroPath = NSBezierPath(roundedRect: hero, xRadius: 10, yRadius: 10)
            NSGraphicsContext.saveGraphicsState()
            heroPath.addClip()
            if let bg = background {
                let sz = bg.size
                let src = NSRect(x: sz.width * 0.25, y: sz.height * 0.45, width: sz.width * 0.75, height: sz.height * 0.50)
                bg.draw(in: hero, from: src, operation: .sourceOver, fraction: 1, respectFlipped: true, hints: nil)
            }
            NSGradient(colors: [rgb(14, 11, 10, 20), rgb(14, 11, 10, 90), rgb(14, 11, 10, 238)],
                       atLocations: [0, 0.55, 1], colorSpace: .sRGB)?.draw(in: hero, angle: 90)
            let logoRight = hero.maxX - 22, two = width("2", bigFont)
            text("2", bigFont, chrome, NSRect(x: hero.minX, y: hero.minY + 14, width: logoRight - hero.minX, height: 58), .right, shadow: true, oblique: 0.2)
            text("DEAD OR ALIVE", logoFont, chrome, NSRect(x: hero.minX, y: hero.minY + 28, width: logoRight - hero.minX - two - 6, height: 36), .right, shadow: true, oblique: 0.2)
            text("ULTIMATE", ultimateFont, chrome, NSRect(x: hero.minX, y: hero.minY + 66, width: logoRight - hero.minX - 4, height: 24), .right, shadow: true)
            let heroTitle = built ? "Ready to Fight" : "Build Required"
            let summary = "\(resolution.names[resolution.index])  \u{00B7}  \(displayMode.names[displayMode.index])  \u{00B7}  \(screen.names[screen.index])  \u{00B7}  \(surround.names[surround.index])"
            text(heroTitle, titleFont, ink, NSRect(x: hero.minX + 20, y: hero.maxY - 56, width: hero.width - 40, height: 26))
            text(built ? summary : chooseGame.info, metaFont, inkSoft, NSRect(x: hero.minX + 20, y: hero.maxY - 28, width: hero.width - 40, height: 20))
            NSGraphicsContext.restoreGraphicsState()
            rgb(255, 255, 255, 28).setStroke()
            heroPath.lineWidth = 1
            heroPath.stroke()
        } else {
            let headTextW = page.hasDefaults ? contentW - 140 : contentW
            text(page.name, titleFont, ink, NSRect(x: contentX, y: headerY - 2, width: headTextW, height: 26))
            text(page.info, metaFont, muted, NSRect(x: contentX, y: headerY + 25, width: headTextW, height: 18))
            if page.hasDefaults {
                let armed = resetArmedPage == tab && Date() < resetArmedUntil
                let resetLabel = armed ? "Confirm Reset?" : "Reset Defaults"
                let rw = width(resetLabel, ctrlFont) + 24
                resetRect = NSRect(x: contentRight - rw, y: headerY + 4, width: rw, height: 28)
                let rp = NSBezierPath(roundedRect: resetRect, xRadius: 6, yRadius: 6)
                (armed ? rgb(229, 181, 123, 56) : (hoverReset ? rgb(255, 255, 255, 24) : rgb(255, 255, 255, 12))).setFill()
                rp.fill()
                (armed ? gold : (hoverReset ? rgb(255, 255, 255, 50) : rgb(255, 255, 255, 24))).setStroke()
                rp.lineWidth = 1
                rp.stroke()
                text(resetLabel, ctrlFont, armed ? gold : (hoverReset ? ink : inkSoft), resetRect, .center)
            }
            hairline.setFill()
            NSRect(x: contentX, y: LauncherView.listTopY - 8, width: contentW, height: 1).fill(using: .sourceOver)
        }

        // Scrollable grouped rows list.
        clampScroll()
        let (yTops, totalH) = computeRowLayout()
        let listTop = listStartY, listBot = listBottom, rh = currentRowH
        let hasScroll = maxScrollPx > 1
        let listRight = hasScroll ? contentRight - 14 : contentRight
        rowRects = Array(repeating: .zero, count: rows.count)
        segRects = Array(repeating: [], count: rows.count)

        NSGraphicsContext.saveGraphicsState()
        NSBezierPath(rect: NSRect(x: contentX - 2, y: listTop, width: contentW + 4, height: max(1, listBot - listTop))).addClip()
        for (i, r) in rows.enumerated() {
            let ry = listTop + yTops[i] - scrollPx
            if let sec = r.section {
                let sy = ry - LauncherView.sectionH
                if sy + LauncherView.sectionH >= listTop && sy <= listBot {
                    let sw = width(sec, sectionFont)
                    text(sec, sectionFont, muted, NSRect(x: contentX + 2, y: sy, width: sw + 6, height: LauncherView.sectionH))
                    hairline.setFill()
                    NSRect(x: contentX + sw + 14, y: sy + LauncherView.sectionH / 2 + 1, width: max(0, listRight - (contentX + sw + 14)), height: 1).fill(using: .sourceOver)
                }
            }
            if ry + rh < listTop || ry > listBot { continue }

            let rr = NSRect(x: contentX, y: ry, width: listRight - contentX, height: rh)
            rowRects[i] = rr
            let selected = inPage && i == row, hovered = i == hoverRow
            if selected || hovered {
                let rp = NSBezierPath(roundedRect: rr, xRadius: 6, yRadius: 6)
                (selected ? rgb(229, 181, 123, 24) : rgb(255, 255, 255, 11)).setFill()
                rp.fill()
                if selected { rgb(229, 181, 123, 72).setStroke(); rp.lineWidth = 1; rp.stroke() }
            }

            text(r.label, selected ? rowBoldFont : rowFont, selected ? ink : inkSoft,
                 NSRect(x: rr.minX + 12, y: rr.minY, width: 210, height: rr.height))

            if r.action != nil {
                let verb = rowVerb(r)
                let bw = max(88, width(verb, ctrlFont) + 26)
                let btn = NSRect(x: rr.maxX - bw - 8, y: rr.minY + (rr.height - 26) / 2, width: bw, height: 26)
                segRects[i] = [btn]
                let cancelStyle = r === buildRow && buildProcess != nil
                let fill = cancelStyle ? (hovered ? dangerHover : danger)
                    : (hovered ? rgb(229, 181, 123, 44) : (selected ? rgb(255, 255, 255, 26) : rgb(255, 255, 255, 16)))
                let borderCol = cancelStyle ? danger : (hovered ? rgb(229, 181, 123, 150) : rgb(255, 255, 255, 34))
                let bp = NSBezierPath(roundedRect: btn, xRadius: 6, yRadius: 6)
                fill.setFill(); bp.fill()
                borderCol.setStroke(); bp.lineWidth = 1; bp.stroke()
                text(verb, ctrlFont, cancelStyle ? .white : ink, btn, .center)
                if let detail = rowDetail(r) {
                    text(detail, metaFont, muted, NSRect(x: rr.minX + 190, y: rr.minY, width: max(20, btn.minX - (rr.minX + 204)), height: rr.height), .right)
                }
            } else if r.isToggle {
                let on = r.index == 1
                let track = NSRect(x: rr.maxX - 52, y: rr.minY + (rr.height - 22) / 2, width: 42, height: 22)
                segRects[i] = [track]
                text(on ? "On" : "Off", metaFont, on ? gold : muted, NSRect(x: track.minX - 46, y: rr.minY, width: 38, height: rr.height), .right)
                let tp = NSBezierPath(roundedRect: track, xRadius: 11, yRadius: 11)
                (on ? gold : rgb(255, 255, 255, 20)).setFill(); tp.fill()
                (on ? gold : rgb(255, 255, 255, 42)).setStroke(); tp.lineWidth = 1; tp.stroke()
                let kx = on ? track.maxX - 19 : track.minX + 3
                (on ? darkInk : ink).setFill()
                NSBezierPath(ovalIn: NSRect(x: kx, y: track.minY + 3, width: 16, height: 16)).fill()
            } else {
                let sws = r.names.map { max(46, width($0, ctrlFont) + 20) }
                let totalSegW = sws.reduce(0, +)
                let trayH: CGFloat = 26, trayX = rr.maxX - totalSegW - 8, trayY = rr.minY + (rr.height - trayH) / 2
                let tray = NSRect(x: trayX, y: trayY, width: totalSegW, height: trayH)
                let trayPath = NSBezierPath(roundedRect: tray, xRadius: 6, yRadius: 6)
                rgb(255, 255, 255, 11).setFill(); trayPath.fill()
                var segs: [NSRect] = []
                var sx = trayX
                for (s, name) in r.names.enumerated() {
                    let sr = NSRect(x: sx, y: trayY, width: sws[s], height: trayH)
                    segs.append(sr)
                    let active = s == r.index, segHot = hovered && hoverSeg == s
                    if active {
                        (selected || segHot ? goldHover : gold).setFill()
                        NSBezierPath(roundedRect: sr.insetBy(dx: 1.5, dy: 1.5), xRadius: 4.5, yRadius: 4.5).fill()
                    } else if segHot {
                        rgb(255, 255, 255, 22).setFill()
                        NSBezierPath(roundedRect: sr.insetBy(dx: 1.5, dy: 1.5), xRadius: 4.5, yRadius: 4.5).fill()
                    }
                    text(name, ctrlFont, active ? darkInk : (segHot ? ink : inkSoft), sr, .center)
                    sx += sws[s]
                }
                rgb(255, 255, 255, 24).setStroke(); trayPath.lineWidth = 1; trayPath.stroke()
                segRects[i] = segs
            }
        }
        NSGraphicsContext.restoreGraphicsState()

        if hasScroll {
            let trackX = contentRight - 5, viewH = max(40, listBot - listTop)
            let thumbH = max(28, viewH * viewH / max(viewH, totalH))
            let thumbY = listTop + (viewH - thumbH) * (scrollPx / maxScrollPx)
            rgb(255, 255, 255, 20).setFill()
            NSBezierPath(roundedRect: NSRect(x: trackX, y: listTop, width: 4, height: viewH), xRadius: 2, yRadius: 2).fill()
            rgb(229, 181, 123, 150).setFill()
            NSBezierPath(roundedRect: NSRect(x: trackX, y: thumbY, width: 4, height: thumbH), xRadius: 2, yRadius: 2).fill()
        }

        // Dedicated task progress strip above the footer during builds/updates.
        cancelRect = .zero
        if hasTaskBar {
            let strip = NSRect(x: contentX, y: LauncherView.taskBarY, width: contentW, height: LauncherView.taskBarH)
            let sp = NSBezierPath(roundedRect: strip, xRadius: 6, yRadius: 6)
            rgb(229, 181, 123, 28).setFill(); sp.fill()
            rgb(229, 181, 123, 85).setStroke(); sp.lineWidth = 1; sp.stroke()
            var textRight = strip.maxX - 10
            if buildProcess != nil {
                let cw = max(68, width("Cancel", ctrlFont) + 22)
                cancelRect = NSRect(x: strip.maxX - cw - 4, y: strip.minY + 3, width: cw, height: strip.height - 6)
                (hoverCancel ? dangerHover : danger).setFill()
                NSBezierPath(roundedRect: cancelRect, xRadius: 5, yRadius: 5).fill()
                text("Cancel", ctrlFont, .white, cancelRect, .center)
                textRight = cancelRect.minX - 8
            }
            text(taskProgress ?? "Working...", ctrlFont, gold,
                 NSRect(x: strip.minX + 12, y: strip.minY, width: max(40, textRight - (strip.minX + 12)), height: strip.height))
        }

        // Calm footer: description of hovered/selected row on the left, subtle hints on the right.
        rgb(14, 12, 11, 238).setFill()
        NSRect(x: railW + 1, y: footerY, width: w - railW - 1, height: footerH).fill(using: .sourceOver)
        hairline.setFill()
        NSRect(x: railW + 1, y: footerY, width: w - railW - 1, height: 1).fill(using: .sourceOver)

        let infoRow = hoverRow >= 0 && hoverRow < rows.count ? hoverRow : row
        let info = notice ?? (inPage && infoRow >= 0 && infoRow < rows.count ? rows[infoRow].info : page.info)
        let hint = gamepadMode
            ? (playstationPad ? "L1/R1 Tab  \u{00B7}  D-Pad Adjust  \u{00B7}  Start Play" : "LB/RB Tab  \u{00B7}  D-Pad Adjust  \u{00B7}  Start Play")
            : "Q/E Tab  \u{00B7}  Arrows Adjust  \u{00B7}  F5 Play"
        let hintW = width(hint, smallFont) + 8
        text(hint, smallFont, muted, NSRect(x: contentRight - hintW, y: footerY, width: hintW, height: footerH), .right)
        let style = NSMutableParagraphStyle()
        style.lineBreakMode = .byWordWrapping
        let infoRect = NSRect(x: contentX, y: footerY + 10, width: max(120, contentRight - hintW - contentX - 18), height: footerH - 14)
        NSAttributedString(string: info, attributes: [.font: metaFont, .foregroundColor: notice != nil ? gold : inkSoft, .paragraphStyle: style])
            .draw(with: infoRect, options: [.usesLineFragmentOrigin, .truncatesLastVisibleLine])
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
            let alert = NSAlert()
            alert.alertStyle = .warning
            alert.messageText = "Cannot save settings"
            alert.informativeText = "private/launcher.json could not be read. Fix or remove it before launching so your settings are not lost."
            alert.runModal()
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
