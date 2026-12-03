// SPDX-License-Identifier: GPL-3.0-or-later
// Windows launcher, built twice by tools/package_test.py with the C# compiler
// every Windows ships (.NET Framework 4):
//   Launcher.exe builds the game from your Disc 2 ISO, picks resolution,
//     display mode, anti-aliasing, SMAA, sharpening, ambient occlusion,
//     lighting, widescreen, the renderer (Direct3D 11, Vulkan or Direct3D 12),
//     VRR, the intro skip, 5.1 surround, the free camera and texture dumping,
//     remembers them in private\launcher.json, then plays.
//   DOA2U.exe (PLAY_ONLY) plays with the saved settings.
// Adapted from committed DOA3 tools/launcher.cs at 6c782d5: its Horizon Bar menu
// over the generated castle-bridge backdrop (tools/launcher-background.jpg); no retail art is used.
// The build and the game run through tools\build_game.py and tools\run_game.py,
// so the saved settings and the build receipt are checked in one place.
// Keep to C# 5: the in-box compiler knows nothing newer.
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Drawing.Text;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.RegularExpressions;
using System.Web.Script.Serialization;
using System.Windows.Forms;

static class Game
{
    public const string Title = "Dead or Alive 2 Ultimate";
    public const string PythonMessage = "Install Python 3.12 or newer from https://www.python.org/downloads/windows/ and tick Add python.exe to PATH.";
    public static readonly string Root = AppDomain.CurrentDomain.BaseDirectory.TrimEnd('\\');
    public static readonly string Runner = Path.Combine(Root, @"build\recomp-program-mingw\recomp_program_runner.exe");
    public static string Private(string name) { return Path.Combine(Root, "private", name); }
    // The Jukebox's albums and names.txt files, beside mods\; older builds kept them in private\jukebox.
    public static string Jukebox()
    {
        string folder = Path.Combine(Root, "jukebox"), old = Private("jukebox");
        try { if (!Directory.Exists(folder) && Directory.Exists(old)) Directory.Move(old, folder); } catch (Exception) { }
        return folder;
    }
    // Players paste logs into public issues, so their home folder and user name become ~.
    static readonly Regex PrivatePath = PrivatePattern(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), Environment.UserName);
    static readonly string BundledPython = Path.Combine(Root, @"tools\python\python.exe");
    static string[] python;
    static bool pythonFound;

    // Mirrors private_pattern in tools/extract_iso.py.
    static Regex PrivatePattern(string home, string user)
    {
        home = (home ?? "").TrimEnd('\\', '/');
        var names = new List<string>();
        if (home.Length > 0 && !home.EndsWith(":")) names.Add(string.Join(@"[\\/]", home.Split('\\', '/').Select(Regex.Escape)));
        foreach (string name in new[] { home.Split('\\', '/').Last(), user })
            if (!string.IsNullOrEmpty(name)) names.Add(@"(?<=[\\/])" + Regex.Escape(name));
        return names.Count == 0 ? null : new Regex("(?:" + string.Join("|", names) + @")(?![\w.-])", RegexOptions.IgnoreCase);
    }

    public static string RedactPrivate(string text) { return PrivatePath == null ? text : PrivatePath.Replace(text, "~"); }

    // Loads private\launcher.json. Sets readable=false if the file exists but cannot be read or parsed,
    // so a later save never overwrites a shared file it could not understand.
    public static Dictionary<string, object> LoadSettings(out bool readable)
    {
        string path = Private("launcher.json");
        if (!File.Exists(path)) { readable = true; return new Dictionary<string, object>(); }
        try
        {
            string raw = File.ReadAllText(path, Encoding.UTF8);
            if (string.IsNullOrWhiteSpace(raw)) { readable = true; return new Dictionary<string, object>(); }
            var parsed = new JavaScriptSerializer().Deserialize<Dictionary<string, object>>(raw);
            if (parsed == null) { readable = false; return new Dictionary<string, object>(); }
            readable = true;
            return parsed;
        }
        catch (Exception)
        {
            readable = false;
            return new Dictionary<string, object>();
        }
    }

    public static Dictionary<string, object> LoadSettings()
    {
        bool ignored;
        return LoadSettings(out ignored);
    }

    // Writes private\launcher.json atomically (temp file + replace/move) without a UTF-8 BOM.
    public static void SaveSettings(Dictionary<string, object> settings)
    {
        string dir = Path.Combine(Root, "private");
        Directory.CreateDirectory(dir);
        string path = Private("launcher.json");
        string temp = path + ".tmp." + Guid.NewGuid().ToString("N");
        string json = new JavaScriptSerializer().Serialize(settings);
        try
        {
            using (var file = new FileStream(temp, FileMode.CreateNew, FileAccess.Write, FileShare.None))
            {
                byte[] bytes = new UTF8Encoding(false).GetBytes(json);
                file.Write(bytes, 0, bytes.Length);
                file.Flush(true);
            }
            if (File.Exists(path)) File.Replace(temp, path, null);
            else File.Move(temp, path);
        }
        finally
        {
            try { if (File.Exists(temp)) File.Delete(temp); } catch (Exception) { }
        }
    }

    public static int Int(Dictionary<string, object> s, string key, int fallback)
    {
        object v;
        try { return s.TryGetValue(key, out v) && v != null ? Convert.ToInt32(v, CultureInfo.InvariantCulture) : fallback; }
        catch (Exception) { return fallback; }
    }

    public static bool Bool(Dictionary<string, object> s, string key, bool fallback)
    {
        object v;
        return s.TryGetValue(key, out v) && v is bool ? (bool)v : fallback;
    }

    public static string Str(Dictionary<string, object> s, string key, string fallback)
    {
        object v;
        return s.TryGetValue(key, out v) && v is string ? (string)v : fallback;
    }

    // "4:3", "16:9", "16:10", "32:9" or a 21:9 "W:H"; settings saved before
    // 16:10 hold only a widescreen flag.
    public static string ScreenShape(Dictionary<string, object> s)
    {
        return Str(s, "screen", Bool(s, "widescreen", true) ? "16:9" : "4:3");
    }

    // The primary screen's own shape when it is a 21:9 display (wider than 16:9,
    // narrower than 3:1, so not 32:9), else 21:9 as 2560x1080 (64:27).
    public static string UltrawideShape()
    {
        var bounds = Screen.PrimaryScreen.Bounds;
        return bounds.Width * 9 > bounds.Height * 16 && bounds.Width < bounds.Height * 3 ? bounds.Width + ":" + bounds.Height : "64:27";
    }

    public static bool IsIso(string path)
    {
        return !string.IsNullOrEmpty(path) && File.Exists(path)
            && (path.EndsWith(".iso", StringComparison.OrdinalIgnoreCase) || path.EndsWith(".xiso", StringComparison.OrdinalIgnoreCase));
    }

    // Quotes a single command-line argument safely for Windows CreateProcess / Python argv parsing.
    public static string QuoteArg(string arg)
    {
        if (string.IsNullOrEmpty(arg)) return "\"\"";
        var sb = new StringBuilder();
        sb.Append('"');
        int backslashes = 0;
        for (int i = 0; i < arg.Length; i++)
        {
            char c = arg[i];
            if (c == '\\') { backslashes++; }
            else if (c == '"') { sb.Append('\\', backslashes * 2 + 1); sb.Append('"'); backslashes = 0; }
            else { if (backslashes > 0) { sb.Append('\\', backslashes); backslashes = 0; } sb.Append(c); }
        }
        if (backslashes > 0) sb.Append('\\', backslashes * 2);
        sb.Append('"');
        return sb.ToString();
    }

    // The release ZIP's bundled Python, else Python 3.12 or newer through the py launcher or PATH; null if there is none.
    public static string[] Python
    {
        get
        {
            if (pythonFound) return python;
            pythonFound = true;
            if (File.Exists(BundledPython)) return python = new[] { BundledPython };
            foreach (var candidate in new[] { new[] { "py", "-3" }, new[] { "python" } })
            {
                string prefix = candidate.Length > 1 ? string.Join(" ", candidate.Skip(1)) + " " : "";
                string args = prefix + "-c \"import sys; sys.exit(sys.version_info < (3, 12))\"";
                try
                {
                    using (var check = Process.Start(new ProcessStartInfo(candidate[0], args) { UseShellExecute = false, CreateNoWindow = true }))
                        if (check.WaitForExit(30000) && check.ExitCode == 0) return python = candidate;
                }
                catch (Win32Exception) { }
            }
            return null;
        }
    }

    // Starts a tool with Python in a hidden console and passes each output line to onLine on a worker thread.
    public static Process StartPython(string script, string arguments, Action<string> onLine)
    {
        string prefix = Python.Length > 1 ? string.Join(" ", Python.Skip(1)) + " " : "";
        string fullArgs = prefix + "-u " + QuoteArg(Path.Combine(Root, script)) + (string.IsNullOrEmpty(arguments) ? "" : " " + arguments);
        var start = new ProcessStartInfo(Python[0], fullArgs)
        {
            UseShellExecute = false,
            CreateNoWindow = true,
            WorkingDirectory = Root,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            StandardOutputEncoding = Encoding.UTF8,
            StandardErrorEncoding = Encoding.UTF8
        };
        start.EnvironmentVariables["PYTHONUTF8"] = "1";
        if (Python[0] == BundledPython)
        {
            // An installed Python's settings or user packages must not redirect the bundled one.
            start.EnvironmentVariables.Remove("PYTHONHOME");
            start.EnvironmentVariables.Remove("PYTHONPATH");
            start.EnvironmentVariables["PYTHONNOUSERSITE"] = "1";
        }
        var process = new Process { StartInfo = start };
        process.OutputDataReceived += delegate (object sender, DataReceivedEventArgs e) { if (e.Data != null) onLine(RedactPrivate(e.Data)); };
        process.ErrorDataReceived += delegate (object sender, DataReceivedEventArgs e) { if (e.Data != null) onLine(RedactPrivate(e.Data)); };
        process.Start();
        process.BeginOutputReadLine();
        process.BeginErrorReadLine();
        return process;
    }

    [DllImport("user32.dll")] static extern bool AllowSetForegroundWindow(int processId);

    // Plays with the saved settings and waits for the game to exit; returns why it failed, or null.
    public static string Play()
    {
        if (!File.Exists(Runner)) return "The game is not built yet. Build it in Launcher.exe first.";
        if (Python == null) return PythonMessage;
        string logs = Private("play-logs");
        Directory.CreateDirectory(logs);
        string log = Path.Combine(logs, "launcher-" + DateTime.Now.ToString("yyyyMMdd-HHmmss", CultureInfo.InvariantCulture) + ".log");
        int code;
        // The launcher holds the foreground, so let the game's window take it: an
        // unfocused game window gets no pad input from Windows (seen on a GPD Win 5).
        try { AllowSetForegroundWindow(-1); } catch (EntryPointNotFoundException) { }
        using (var writer = new StreamWriter(log, false, new UTF8Encoding(false)))
        {
            var sync = new object();
            using (Process game = StartPython(@"tools\run_game.py", "--play --saved", line => { lock (sync) writer.WriteLine(line); }))
            {
                game.WaitForExit();
                code = game.ExitCode;
            }
        }
        if (code == 0) return null;
        string[] lines = File.ReadAllLines(log);
        return "The game stopped with exit code " + code + ".\n\n" + string.Join("\n", lines.Skip(Math.Max(0, lines.Length - 20)))
            + "\n\nFull log: " + RedactPrivate(log);
    }
}

// Xbox controllers through XInput (fallback when SDL3.dll is absent).
static class Pad
{
    [StructLayout(LayoutKind.Sequential)]
    struct State { public uint Packet; public ushort Buttons; public byte LT, RT; public short LX, LY, RX, RY; }
    [DllImport("xinput1_4.dll")] static extern int XInputGetState(int user, out State state);
    // Buttons of every connected controller, with the left stick folded into the D-pad bits.
    public static int Buttons()
    {
        int all = 0;
        for (int i = 0; i < 4; i++)
        {
            State s;
            if (XInputGetState(i, out s) != 0) continue;
            int b = s.Buttons;
            if (s.LY > 16000) b |= 0x1;
            if (s.LY < -16000) b |= 0x2;
            if (s.LX < -16000) b |= 0x4;
            if (s.LX > 16000) b |= 0x8;
            all |= b;
        }
        return all;
    }
}

// Gamepads (Xbox, PlayStation, Switch, etc.) through SDL3.dll beside the launcher.
// Reads buttons/axes directly so PlayStation controllers work natively without an XInput wrapper.
static class SdlPad
{
    // SDL_INIT_GAMEPAD, and SDL_GamepadType's PS3, PS4 and PS5 values (SDL_gamepad.h).
    const uint InitGamepad = 0x2000;
    const int TypePs3 = 4, TypePs4 = 5, TypePs5 = 6;
    // SDL_GamepadButton enum values (SDL_gamepad.h).
    const int BtnSouth = 0, BtnEast = 1, BtnBack = 4, BtnStart = 6;
    const int BtnLeftShoulder = 9, BtnRightShoulder = 10;
    const int BtnDpadUp = 11, BtnDpadDown = 12, BtnDpadLeft = 13, BtnDpadRight = 14;
    // SDL_GamepadAxis enum values.
    const int AxisLeftX = 0, AxisLeftY = 1;

    [DllImport("SDL3.dll", CallingConvention = CallingConvention.Cdecl)]
    [return: MarshalAs(UnmanagedType.I1)]
    static extern bool SDL_Init(uint flags);
    [DllImport("SDL3.dll", CallingConvention = CallingConvention.Cdecl)]
    static extern IntPtr SDL_GetGamepads(out int count);
    [DllImport("SDL3.dll", CallingConvention = CallingConvention.Cdecl)]
    static extern int SDL_GetGamepadTypeForID(int instanceId);
    [DllImport("SDL3.dll", CallingConvention = CallingConvention.Cdecl)]
    static extern IntPtr SDL_OpenGamepad(int instanceId);
    [DllImport("SDL3.dll", CallingConvention = CallingConvention.Cdecl)]
    static extern void SDL_CloseGamepad(IntPtr gamepad);
    [DllImport("SDL3.dll", CallingConvention = CallingConvention.Cdecl)]
    [return: MarshalAs(UnmanagedType.I1)]
    static extern bool SDL_GetGamepadButton(IntPtr gamepad, int button);
    [DllImport("SDL3.dll", CallingConvention = CallingConvention.Cdecl)]
    static extern short SDL_GetGamepadAxis(IntPtr gamepad, int axis);
    [DllImport("SDL3.dll", CallingConvention = CallingConvention.Cdecl)]
    static extern void SDL_free(IntPtr memory);
    [DllImport("SDL3.dll", CallingConvention = CallingConvention.Cdecl)]
    static extern void SDL_UpdateGamepads();
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern IntPtr LoadLibraryEx(string path, IntPtr file, uint flags);

    // LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32: SDL3.dll and what it imports come
    // from this launcher's folder and System32, never the current directory or PATH.
    static readonly bool Loaded = LoadLibraryEx(Path.Combine(AppDomain.CurrentDomain.BaseDirectory, "SDL3.dll"),
        IntPtr.Zero, 0x00000100 | 0x00000800) != IntPtr.Zero;
    static bool started, broken;
    static readonly Dictionary<int, IntPtr> OpenPads = new Dictionary<int, IntPtr>();

    static bool EnsureStarted()
    {
        if (!Loaded || broken) return false;
        if (!started)
        {
            try { started = SDL_Init(InitGamepad); }
            catch (DllNotFoundException) { broken = true; return false; }
            catch (EntryPointNotFoundException) { broken = true; return false; }
        }
        return started;
    }

    // Polls SDL3 gamepads, keeping open handles synced with hotplugged/removed devices.
    // Returns button bitmask using XInput bit positions, plus whether any PlayStation pad is present.
    public static bool Poll(out int buttons, out bool playstation)
    {
        buttons = 0;
        playstation = false;
        if (!EnsureStarted()) return false;
        try
        {
            SDL_UpdateGamepads();
            int count;
            IntPtr ids = SDL_GetGamepads(out count);
            var current = new HashSet<int>();
            if (ids != IntPtr.Zero)
            {
                try
                {
                    for (int i = 0; i < count; i++)
                    {
                        int id = Marshal.ReadInt32(ids, i * sizeof(int));
                        current.Add(id);
                        int type = SDL_GetGamepadTypeForID(id);
                        if (type == TypePs3 || type == TypePs4 || type == TypePs5) playstation = true;
                        if (!OpenPads.ContainsKey(id))
                        {
                            IntPtr handle = SDL_OpenGamepad(id);
                            if (handle != IntPtr.Zero) OpenPads[id] = handle;
                        }
                    }
                }
                finally { SDL_free(ids); }
            }
            var removed = OpenPads.Keys.Where(k => !current.Contains(k)).ToList();
            foreach (int id in removed) { SDL_CloseGamepad(OpenPads[id]); OpenPads.Remove(id); }
            foreach (IntPtr pad in OpenPads.Values)
            {
                int b = 0;
                short lx = SDL_GetGamepadAxis(pad, AxisLeftX);
                short ly = SDL_GetGamepadAxis(pad, AxisLeftY);
                if (SDL_GetGamepadButton(pad, BtnDpadUp) || ly < -16000) b |= 0x1;
                if (SDL_GetGamepadButton(pad, BtnDpadDown) || ly > 16000) b |= 0x2;
                if (SDL_GetGamepadButton(pad, BtnDpadLeft) || lx < -16000) b |= 0x4;
                if (SDL_GetGamepadButton(pad, BtnDpadRight) || lx > 16000) b |= 0x8;
                if (SDL_GetGamepadButton(pad, BtnStart)) b |= 0x10;
                if (SDL_GetGamepadButton(pad, BtnBack)) b |= 0x20;
                if (SDL_GetGamepadButton(pad, BtnLeftShoulder)) b |= 0x100;
                if (SDL_GetGamepadButton(pad, BtnRightShoulder)) b |= 0x200;
                if (SDL_GetGamepadButton(pad, BtnSouth)) b |= 0x1000;
                if (SDL_GetGamepadButton(pad, BtnEast)) b |= 0x2000;
                buttons |= b;
            }
            return true;
        }
        catch (DllNotFoundException) { broken = true; return false; }
        catch (EntryPointNotFoundException) { broken = true; return false; }
    }

    public static void Shutdown()
    {
        if (!started || broken) return;
        try
        {
            foreach (IntPtr pad in OpenPads.Values) SDL_CloseGamepad(pad);
            OpenPads.Clear();
        }
        catch (Exception) { }
    }
}

// Updates the install from the newest GitHub release ZIP through tools\update.py, which the other launchers share.
// The ZIP's VERSION file says what is installed; a source checkout has none and is never updated.
static class Updater
{
    public static readonly bool Available = File.Exists(Path.Combine(Game.Root, "VERSION"));

    // Runs update.py check or install; returns the version it printed (null when current) or throws with its message.
    public static string Run(string command)
    {
        if (Game.Python == null) throw new IOException(Game.PythonMessage);
        var lines = new List<string>();
        using (Process update = Game.StartPython(@"tools\update.py", command, line => { lock (lines) lines.Add(line); }))
        {
            update.WaitForExit();
            lock (lines)
            {
                if (update.ExitCode != 0) throw new IOException(lines.LastOrDefault() ?? "update.py failed");
                return lines.FirstOrDefault();
            }
        }
    }
}

class Row
{
    public string Label, Info, Action;
    public string[] Names;
    public int Index, Default;
}

class Page
{
    public string Name, Info;
    public Row[] Rows;
}

class LauncherForm : Form
{
    static readonly int[] Heights = { 480, 720, 1080, 1440, 2160 };
    static readonly int[] Samples = { 1, 2, 4, 8 };
    static readonly string[] Screens = { "4:3", "16:9", "16:10", "21:9", "32:9" };
    static readonly string[] Sharpens = { "off", "low", "medium", "high" };
    static readonly string[] Dumps = { "off", "png", "dds" };
    static readonly string[] DisplayModes = { "windowed", "borderless", "fullscreen" };
    const int GamePage = 0, VideoPage = 1, AudioPage = 2, GameplayPage = 3, JukeboxPage = 4, UpdatePage = 5;
    const string DiscordUrl = "https://discord.gg/56TGGxZnE3";
    // The Discord mark in a 24-unit box: one outline of cubic Bezier segments, the eyes cut out below.
    static readonly float[] DiscordOutline = {
        20.32f, 4.37f, 18.8f, 3.66f, 17.15f, 3.14f, 15.43f, 2.85f, 15.2f, 3.2f, 14.97f, 3.7f, 14.74f, 4.14f,
        12.9f, 3.86f, 11.06f, 3.86f, 9.25f, 4.14f, 9.08f, 3.75f, 8.84f, 3.27f, 8.63f, 2.89f,
        6.9f, 3.18f, 5.26f, 3.7f, 3.67f, 4.4f, 0.53f, 9.05f, -0.32f, 13.58f, 0.1f, 18.06f,
        2.18f, 19.62f, 4.17f, 20.53f, 6.12f, 21.14f, 6.6f, 20.5f, 7.05f, 19.83f, 7.43f, 19.12f,
        6.78f, 18.87f, 6.15f, 18.57f, 5.55f, 18.23f, 5.68f, 18.1f, 5.82f, 17.9f, 5.95f, 17.7f,
        9.88f, 19.5f, 14.13f, 19.5f, 18.01f, 17.7f, 18.13f, 17.9f, 18.26f, 18.1f, 18.45f, 18.23f,
        17.85f, 18.57f, 17.22f, 18.87f, 16.58f, 19.12f, 16.94f, 19.82f, 17.35f, 20.48f, 17.8f, 21.12f,
        19.76f, 20.51f, 21.75f, 19.6f, 23.8f, 18.09f, 24.3f, 12.9f, 22.96f, 8.4f, 20.32f, 4.37f };
    // Horizon Bar layout on a 960x540 logical scene (scaled smoothly to DPI / fullscreen):
    // top letterbox bar, left panel with tabs, scrollable row list, optional task banner, and info box.
    const int W = 960, H = 540, TopH = 44, Side = 30, FadeY = 334;
    const int PanelW = 480, Inset = 20, TabY = TopH + 10, TabH = 26, ListY = TabY + TabH + 12, RowH = 34;
    const int InfoDividerY = H - 64, InfoY = H - 56, TaskBarY = InfoDividerY - 28, TaskBarH = 24;
    // Fixed right-aligned value control zone so < and > targets never jump as values change.
    const float ValueRight = PanelW - Inset - 14, ValueZoneW = 186, ArrowHitW = 28;
    const float ArrowLeftX = ValueRight - ValueZoneW, ArrowRightX = ValueRight - ArrowHitW;

    readonly Row resolution, displayModeRow, msaa, smaa, sharpen, ao, lighting, screen, renderer, vrr, surround, voiceSetting, intro, unlock, cpuCostumes, freeCamera, dedication, textureDump, chooseGame, updateRow, checkAtStart;
    readonly Page[] pages;
    // The menu cursor picks a page, the row cursor a row on it; focus is on that row, or on the tabs when not inPage.
    int menu, row, scroll;
    bool inPage = true;
    int hoverTab = -1, hoverArrowRow = -1, hoverArrowDir = 0; // -1 left, +1 right
    bool hoverCancel;
    // Two-press confirmation for Reset Defaults so a single misclick never wipes settings.
    int resetArmedPage = -1;
    DateTime resetArmedUntil = DateTime.MinValue;
    // Transient notice (errors, completion) shown in the info box until the next input;
    // taskProgress is shown in its own strip so setting descriptions stay readable during builds.
    string notice, taskProgress;
    string gameSource;
    readonly Dictionary<string, object> baseSettings;
    readonly bool settingsReadable;
    readonly string savedShape; // a saved 21:9 "W:H", or null
    bool built = File.Exists(Game.Runner);
    Process build, detectProcess;
    string task = "build"; // "build", soundtrack "import", or "voices"
    bool detecting;
    Row importRow;
    // A DOA4 disc imported for its music then gives its hit voices too, in one go.
    string voicesNext;
    // The newer version a check found, and whether a check or install is running on its thread.
    // Build, play and exit wait for an install, which replaces the tools and launchers.
    string pending;
    bool updating, installing;
    DateTime buildStart;
    readonly List<string> buildLines = new List<string>();
    readonly string buildLog = Game.Private("build.log");
    readonly Timer timer = new Timer { Interval = 500 };
    readonly Timer padTimer = new Timer { Interval = 16 };
    int padHeld, padDirX, padDirY;
    DateTime padRepeat = DateTime.MaxValue;
    // Prompts adapt dynamically to the most recent input device (keyboard/mouse vs Xbox/PlayStation pad).
    bool gamepadMode, playstationPad;
    // The prompts' art from assets\glyphs\playstation beside the launcher, as the game and the
    // SDL launcher use it; a missing file keeps that prompt spelled out.
    readonly Image crossGlyph = Glyph("playstation_button_color_cross");
    readonly Image circleGlyph = Glyph("playstation_button_color_circle");
    readonly Image l1Glyph = Glyph("playstation_trigger_l1");
    readonly Image r1Glyph = Glyph("playstation_trigger_r1");
    Point? drag;
    RectangleF[] tabs;
    RectangleF discord, cancelBtn;
    // Caption pills at the right of the top bar: minimize, fullscreen, close.
    RectangleF[] caps;
    int hoverCap = -1;
    // Fullscreen fills the screen with the fixed scene scaled up, centred on black.
    bool fullscreen;
    Rectangle restoreBounds;
    readonly Timer animTimer = new Timer { Interval = 16 };
    DateTime animStart;
    float sceneScale = 1, animFrom, animTo;
    bool animMax;
    const int AnimMs = 200;

    [DllImport("user32.dll")]
    static extern bool SetWindowPos(IntPtr window, IntPtr after, int x, int y, int width, int height, uint flags);
    // SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS | SWP_NOOWNERZORDER.
    void MoveWindowNoCopy(Rectangle r)
    {
        SetWindowPos(Handle, IntPtr.Zero, r.X, r.Y, r.Width, r.Height, 0x0004 | 0x0010 | 0x0100 | 0x0200);
    }

    readonly Bitmap background = new Bitmap(W, H);
    readonly Bitmap animFrame = new Bitmap(W, H);
    readonly Font itemFont = new Font("Arial", 15, FontStyle.Bold | FontStyle.Italic, GraphicsUnit.Pixel);
    readonly Font menuFont = new Font("Arial", 18, FontStyle.Bold | FontStyle.Italic, GraphicsUnit.Pixel);
    readonly Font tabFont = new Font("Arial", 14, FontStyle.Bold | FontStyle.Italic, GraphicsUnit.Pixel);
    readonly Font infoFont = new Font("Arial", 14, FontStyle.Italic, GraphicsUnit.Pixel);
    readonly Font smallFont = new Font("Arial", 12, FontStyle.Bold, GraphicsUnit.Pixel);
    readonly Font logoFont = new Font("Arial Black", 30, FontStyle.Italic, GraphicsUnit.Pixel);
    readonly Font bigFont = new Font("Arial Black", 54, FontStyle.Italic, GraphicsUnit.Pixel);
    readonly Font ultimateFont = new Font("Arial", 21, FontStyle.Bold | FontStyle.Italic, GraphicsUnit.Pixel);
    readonly Font badgeFont = new Font("Verdana", 11, FontStyle.Bold, GraphicsUnit.Pixel);
    readonly StringFormat typographic = new StringFormat(StringFormat.GenericTypographic) { FormatFlags = StringFormatFlags.MeasureTrailingSpaces | StringFormatFlags.NoClip };
    readonly StringFormat far = new StringFormat { Alignment = StringAlignment.Far, LineAlignment = StringAlignment.Center };
    readonly StringFormat near = new StringFormat { Alignment = StringAlignment.Near, LineAlignment = StringAlignment.Center };
    readonly StringFormat center = new StringFormat { Alignment = StringAlignment.Center, LineAlignment = StringAlignment.Center };
    readonly StringFormat wrap = new StringFormat { Trimming = StringTrimming.EllipsisWord, FormatFlags = StringFormatFlags.LineLimit };

    static int Nearest(int h) { return Math.Max(0, Heights.Count(x => x <= h) - 1); }
    // One prompt glyph, read at run time so the art never enters the exe; null when it is missing.
    static Image Glyph(string name)
    {
        try
        {
            // GDI+ reads a stream-backed image lazily, so copy it before the file closes.
            using (FileStream file = File.OpenRead(Path.Combine(Game.Root, "assets", "glyphs", "playstation", name + ".png")))
            using (Image image = Image.FromStream(file))
                return new Bitmap(image);
        }
        catch (Exception) { return null; }
    }
    static Row Choice(string label, string info, string[] names, bool second, int fallback)
    {
        return new Row { Label = label, Info = info, Names = names, Index = second ? 1 : 0, Default = fallback };
    }

    public LauncherForm(string disc)
    {
        baseSettings = Game.LoadSettings(out settingsReadable);
        var settings = baseSettings;
        int screenHeight = Screen.PrimaryScreen.Bounds.Height;
        resolution = new Row { Label = "Resolution", Info = "Sets the render height; the width follows the screen shape",
            Names = Heights.Select(h => h + "p").ToArray(), Index = Nearest(Game.Int(settings, "height", screenHeight)), Default = Nearest(screenHeight) };
        string savedDisplay = Game.Str(settings, "displayMode", "borderless");
        displayModeRow = new Row { Label = "Display Mode", Info = "Windowed, borderless fullscreen over the monitor, or exclusive fullscreen",
            Names = new[] { "Windowed", "Borderless", "Fullscreen" }, Default = 1,
            Index = savedDisplay == "windowed" ? 0 : savedDisplay == "fullscreen" ? 2 : 1 };
        // Most GPUs stop at 8x, so an older 16x or 32x shows as 8x.
        int savedSamples = Game.Int(settings, "msaa", 8);
        msaa = new Row { Label = "MSAA", Info = "Smooths polygon edges; a count the GPU lacks falls back to its highest",
            Names = new[] { "Off", "2x", "4x", "8x" }, Index = Math.Max(0, Array.FindLastIndex(Samples, s => s <= savedSamples)), Default = Samples.Length - 1 };
        smaa = Choice("SMAA", "Smooths edges with SMAA Ultra after MSAA", new[] { "Off", "On" }, Game.Bool(settings, "smaa", true), 1);
        sharpen = new Row { Label = "Sharpening", Info = "Sharpens the picture with AMD FidelityFX CAS after anti-aliasing",
            Names = new[] { "Off", "Low", "Medium", "High" }, Default = 0,
            Index = Math.Max(0, Array.IndexOf(Sharpens, Game.Str(settings, "sharpen", "off"))) };
        ao = Choice("Ambient Occlusion", "Darkens creases and contact areas; off leaves the picture as the game drew it", new[] { "Off", "On" }, Game.Bool(settings, "ambientOcclusion", false), 0);
        lighting = Choice("Lighting", "Lights characters and stages per pixel; changes the original look", new[] { "Original", "Per-pixel" },
            Game.Str(settings, "lighting", "original") == "per-pixel", 0);
        int savedScreen = Array.IndexOf(Screens, Game.ScreenShape(settings)); // -1: a 21:9 "W:H"
        screen = new Row { Label = "Screen", Info = "Widescreen widens the game's own camera; its 16:9 menus keep their shape",
            Names = Screens, Index = savedScreen >= 0 ? savedScreen : 3, Default = 1 };
        savedShape = savedScreen >= 0 ? null : Game.ScreenShape(settings);
        renderer = new Row { Label = "Renderer", Info = "Vulkan and D3D 12 render through SDL_GPU; Vulkan can run smoother on some GPUs, such as AMD handhelds",
            Names = new[] { "D3D 11", "Vulkan", "D3D 12" }, Default = 0,
            Index = !Game.Bool(settings, "vulkan", false) ? 0 : Game.Bool(settings, "d3d12", false) ? 2 : 1 };
        vrr = Choice("VRR", "For G-SYNC and FreeSync displays; a fixed-refresh display tears", new[] { "Off", "On" }, Game.Bool(settings, "vrr", false), 0);
        surround = Choice("Output", "5.1 plays the game's own surround mix", new[] { "Stereo", "5.1" }, Game.Bool(settings, "surround", false), 0);
        intro = Choice("Intro Movies", "Skip goes straight to the title screen at boot", new[] { "Play", "Skip" }, Game.Bool(settings, "skipIntro", false), 0);
        unlock = Choice("Unlocks", "Earn offers only what the profile has earned; Everything is never saved to it", new[] { "Everything", "Earn" }, !Game.Bool(settings, "unlockAll", true), 0);
        freeCamera = Choice("Free Camera", "In game, F1 or a right-stick click flies the camera", new[] { "Off", "On" }, Game.Bool(settings, "freeCamera", false), 0);
        cpuCostumes = Choice("CPU Costumes", "Random dresses CPU opponents in any unlocked costume; offline only", new[] { "Default", "Random" }, Game.Bool(settings, "randomCpuCostumes", false), 0);
        dedication = Choice("Dedication", "Shows a memorial card before the staff roll", new[] { "Show", "Hide" }, !Game.Bool(settings, "dedicationCard", true), 0);
        textureDump = new Row { Label = "Texture Dump", Info = "Writes each texture once to textures/dumps for editing; can stutter while it writes",
            Names = new[] { "Off", "PNG", "DDS" }, Default = 0,
            Index = Math.Max(0, Array.IndexOf(Dumps, Game.Str(settings, "textureDump", "off"))) };
        gameSource = Game.Str(settings, "game_source", null);
        bool hitVoices = Game.Bool(settings, "hitVoices", true);
        string hitVoiceVolume = Game.Str(settings, "hitVoiceVolume", "normal");
        voiceSetting = new Row { Label = "Hit Voices", Info = "Imported DOA4 hit grunts and KO voices; offline only",
            Names = new[] { "Off", "Quiet", "Normal", "Loud" }, Default = 2,
            Index = !hitVoices ? 0 : hitVoiceVolume == "quiet" ? 1 : hitVoiceVolume == "loud" ? 3 : 2 };
        chooseGame = new Row { Label = "Disc 2 ISO", Info = SourceName(), Action = "game" };
        updateRow = new Row { Label = "Update", Info = UpdateStatus(), Action = "update" };
        checkAtStart = Choice("Check At Start", "Looks for a newer release when the launcher opens", new[] { "Off", "On" }, Game.Bool(settings, "checkUpdates", true), 1);
        var buildRow = new Row { Label = "Build", Info = "Lifts and compiles the game from your ISO; takes about 10 minutes", Action = "build" };
        importRow = new Row { Label = "Import Disc", Info = "Choose or drop your Dead or Alive 3, 4 or Xtreme Beach Volleyball ISO to add its music; DOA4 adds the hit voices too", Action = "import" };
        pages = new[] {
            new Page { Name = "GAME", Info = BuildStatus(), Rows = new[] { new Row { Label = "Start Game", Info = "Saves these settings and starts the game (F5 or Start from any page)", Action = "play" }, chooseGame, buildRow } },
            new Page { Name = "VIDEO", Info = "Sets resolution, display mode, anti-aliasing, sharpening, occlusion, lighting, screen shape, renderer and VRR",
                Rows = PageRows(resolution, displayModeRow, msaa, smaa, sharpen, ao, lighting, screen, renderer, vrr) },
            new Page { Name = "AUDIO", Info = "Choose the output, import DOA4 hit voices from your ISO, or edit your clips",
                Rows = PageRows(surround, voiceSetting,
                    new Row { Label = "Import DOA4 Voices", Info = "Choose your Dead or Alive 4 ISO; your existing clip selections are kept", Action = "voices" },
                    new Row { Label = "Edit Voices", Info = "Pick each fighter's hit and KO clips and tune how often they play", Action = "voice-editor" }) },
            new Page { Name = "GAMEPLAY", Info = "Chooses intro movies, unlocks, CPU costumes, free camera, dedication card and texture dumping",
                Rows = PageRows(intro, unlock, cpuCostumes, freeCamera, dedication, textureDump) },
            new Page { Name = "JUKEBOX", Info = JukeboxStatus(), Rows = new[] { importRow, new Row { Label = "Edit Tracks", Info = "Opens the Jukebox Editor: hear, rename and assign every track", Action = "names" } } },
            new Page { Name = "UPDATE", Info = UpdateStatus(), Rows = PageRows(updateRow, checkAtStart) },
        };
        row = built ? 0 : 1;

        Text = Game.Title;
        // The exe's own icon, when the build embedded private\launcher-icon.ico, also marks the window and taskbar.
        // .NET Framework refuses a network-share path; the window then keeps the default icon.
        try { Icon = Icon.ExtractAssociatedIcon(Application.ExecutablePath); }
        catch (ArgumentException) { }
        FormBorderStyle = FormBorderStyle.None;
        StartPosition = FormStartPosition.CenterScreen;
        KeyPreview = true;
        BackColor = Color.Black;
        Size initial = InitialWindowSize();
        ClientSize = initial;
        UpdateSceneScale();
        DoubleBuffered = true;
        AllowDrop = true;
        DrawBackground();
        timer.Tick += delegate { BuildTick(); };
        padTimer.Tick += delegate { PadTick(); };
        animTimer.Tick += delegate { AnimTick(); };
        // Buttons already down at start (the press that opened the launcher) wait for a release.
        padHeld = ReadPadButtons();
        padTimer.Start();
        if (disc != null) UseDisc(disc, true);
    }

    static Size InitialWindowSize()
    {
        float dpiScale = 1f;
        try
        {
            using (Graphics g = Graphics.FromHwnd(IntPtr.Zero))
                dpiScale = Math.Max(1f, Math.Min(3f, g.DpiX / 96f));
        }
        catch (Exception) { }
        Rectangle work = Screen.PrimaryScreen.WorkingArea;
        float maxScale = Math.Min((work.Width * 0.92f) / W, (work.Height * 0.92f) / H);
        float s = Math.Max(1f, Math.Min(dpiScale, maxScale));
        return new Size((int)Math.Round(W * s), (int)Math.Round(H * s));
    }

    void UpdateSceneScale()
    {
        sceneScale = Math.Max(0.25f, Math.Min(ClientSize.Width / (float)W, ClientSize.Height / (float)H));
    }

    protected override void Dispose(bool disposing)
    {
        if (disposing)
        {
            SdlPad.Shutdown();
            timer.Dispose(); padTimer.Dispose(); animTimer.Dispose();
            background.Dispose(); animFrame.Dispose();
            if (crossGlyph != null) crossGlyph.Dispose();
            if (circleGlyph != null) circleGlyph.Dispose();
            if (l1Glyph != null) l1Glyph.Dispose();
            if (r1Glyph != null) r1Glyph.Dispose();
            itemFont.Dispose(); menuFont.Dispose(); tabFont.Dispose(); infoFont.Dispose();
            smallFont.Dispose(); logoFont.Dispose(); bigFont.Dispose(); ultimateFont.Dispose(); badgeFont.Dispose();
            typographic.Dispose(); far.Dispose(); near.Dispose(); center.Dispose(); wrap.Dispose();
        }
        base.Dispose(disposing);
    }

    static Row[] PageRows(params Row[] rows)
    {
        return rows.Concat(new[] { new Row { Label = "Defaults", Info = "Restores the defaults on this page", Action = "default" } }).ToArray();
    }

    bool HasTaskBar { get { return build != null || detecting || installing; } }
    int ListBottom { get { return HasTaskBar ? TaskBarY - 6 : InfoDividerY - 6; } }
    int VisibleRows { get { return Math.Max(1, (ListBottom - ListY) / RowH); } }

    void ClampScroll()
    {
        int maxScroll = Math.Max(0, Rows.Length - VisibleRows);
        if (row < scroll) scroll = row;
        else if (row >= scroll + VisibleRows) scroll = row - VisibleRows + 1;
        scroll = Clamp(scroll, maxScroll);
    }

    string SourceName()
    {
        return Game.IsIso(gameSource) ? "Disc: " + Path.GetFileName(gameSource) : "Choose or drop your Dead or Alive Ultimate Disc 2 ISO";
    }
    string BuildStatus()
    {
        return built ? (Updater.Available ? "Built. Updates build again when the game starts" : "Built. Source checkouts rebuild manually") : "Not built yet: choose or drop your Disc 2 ISO";
    }

    // The albums tools\import_soundtrack.py has put in jukebox\ for the game's Jukebox.
    static string JukeboxStatus()
    {
        var albums = new[] { "doa3", "doa4", "doaxbv" }.Where(a => File.Exists(Path.Combine(Game.Jukebox(), a, "tracks.txt")))
            .Select(a => a == "doaxbv" ? "DOAX" : a.ToUpperInvariant()).ToArray();
        return albums.Length > 0 ? "In the Jukebox: DOA2U, " + string.Join(", ", albums) + ". Import another disc to add it"
            : "The Jukebox plays DOA2U's music; import your own DOA3, DOA4 or DOAX disc to add its soundtrack";
    }

    string UpdateStatus()
    {
        return !Updater.Available ? "Updates are for the release ZIP; this is a source checkout"
            : pending != null ? "Version " + pending + " is available. Choose Install"
            : "Choose Check to look for a newer release";
    }

    protected override void OnShown(EventArgs e)
    {
        base.OnShown(e);
        if (Updater.Available && checkAtStart.Index == 1) Update(true);
    }

    // Checks for a newer release, or installs the one found, on a worker thread. A quiet check shows nothing unless it finds one.
    void Update(bool quiet)
    {
        if (updating) return;
        // A quiet start-up check only reads, so it may run beside a build started from a dropped ISO.
        if ((build != null || detecting) && !quiet) { notice = "Wait for the current task to finish"; return; }
        if (!Updater.Available) { notice = UpdateStatus(); return; }
        bool install = pending != null;
        if (!quiet) notice = install ? "Downloading " + pending : "Checking for updates";
        if (install) taskProgress = "Downloading update " + pending + "...";
        updating = true;
        installing = install;
        new System.Threading.Thread(delegate ()
        {
            string version = null, error = null;
            try { version = Updater.Run(install ? "install" : "check"); }
            catch (Exception e) { error = e.Message; }
            if (!IsDisposed && IsHandleCreated)
                try { BeginInvoke(new Action(() => FinishUpdate(install, version, quiet ? null : error, quiet))); } catch (InvalidOperationException) { }
        }) { IsBackground = true }.Start();
    }

    void FinishUpdate(bool installed, string version, string error, bool quiet)
    {
        updating = installing = false;
        if (build == null && !detecting) taskProgress = null;
        // An install prints nothing when the release it found is no longer newer.
        if (error == null) pending = installed ? null : version;
        updateRow.Info = pages[UpdatePage].Info = UpdateStatus();
        if (error == null && installed && version != null)
        {
            MessageBox.Show(this, "Updated to " + version + ". The launcher restarts; the game builds again when it starts, which takes a few minutes.", Game.Title);
            Process.Start(Application.ExecutablePath);
            Close();
            return;
        }
        if (error != null) notice = error;
        else if (!quiet) notice = pending != null ? UpdateStatus() : "You have the latest version";
        Invalidate();
    }

    // Merges owned keys into the original loaded dictionary so keys owned by in-game PC SETTINGS
    // or other tools (lifeBarColour, fightHud, window, etc.) are never lost on save.
    public Dictionary<string, object> Settings()
    {
        return BuildSettings(true);
    }

    Dictionary<string, object> BuildSettings(bool forPlay)
    {
        var merged = new Dictionary<string, object>(baseSettings);
        merged["height"] = Heights[resolution.Index];
        merged["displayMode"] = DisplayModes[displayModeRow.Index];
        merged["msaa"] = Samples[msaa.Index];
        merged["smaa"] = smaa.Index == 1;
        merged["sharpen"] = Sharpens[sharpen.Index];
        merged["ambientOcclusion"] = ao.Index == 1;
        merged["lighting"] = lighting.Index == 1 ? "per-pixel" : "original";
        merged["widescreen"] = screen.Index != 0;
        merged["screen"] = screen.Index == 3 ? (!forPlay && savedShape != null ? savedShape : Game.UltrawideShape()) : Screens[screen.Index];
        merged["vulkan"] = renderer.Index != 0;
        merged["d3d12"] = renderer.Index == 2;
        merged["vrr"] = vrr.Index == 1;
        merged["skipIntro"] = intro.Index == 1;
        merged["surround"] = surround.Index == 1;
        merged["unlockAll"] = unlock.Index == 0;
        merged["freeCamera"] = freeCamera.Index == 1;
        merged["randomCpuCostumes"] = cpuCostumes.Index == 1;
        merged["dedicationCard"] = dedication.Index == 0;
        merged["textureDump"] = Dumps[textureDump.Index];
        merged["checkUpdates"] = checkAtStart.Index == 1;
        if (!string.IsNullOrEmpty(gameSource)) merged["game_source"] = gameSource;
        merged["hitVoices"] = voiceSetting.Index != 0;
        // Turning Hit Voices off preserves the previously chosen volume (matching pc_settings_store.cpp).
        if (voiceSetting.Index != 0)
            merged["hitVoiceVolume"] = voiceSetting.Index == 1 ? "quiet" : voiceSetting.Index == 3 ? "loud" : "normal";
        return merged;
    }

    void TrySaveSettings(bool forPlay)
    {
        if (!settingsReadable) return;
        try { Game.SaveSettings(BuildSettings(forPlay)); }
        catch (IOException) { }
        catch (UnauthorizedAccessException) { }
    }

    static Color Rgb(int r, int g, int b, int a = 255) { return Color.FromArgb(a, r, g, b); }
    string Verb(string action)
    {
        if (action == "build") return build != null && task == "build" ? "CANCEL" : "BUILD";
        if (action == "default") return resetArmedPage == menu && DateTime.UtcNow < resetArmedUntil ? "CONFIRM" : "RESET";
        if (action == "play") return "START";
        if (action == "update") return updating ? "WORKING" : pending != null ? "INSTALL" : "CHECK";
        if (action == "names" || action == "voice-editor") return "EDIT";
        return "CHOOSE";
    }

    // The generated backdrop (tools/launcher-background.jpg, embedded by package_test.py) between letterbox bars.
    // A private\launcher-background.png or .jpg replaces it; it is read at run time so private art never enters the exe.
    void DrawBackground()
    {
        string own = new[] { "launcher-background.png", "launcher-background.jpg" }.Select(Game.Private).FirstOrDefault(File.Exists);
        using (var bg = Graphics.FromImage(background))
        using (var stream = own != null ? File.OpenRead(own) : typeof(LauncherForm).Assembly.GetManifestResourceStream("launcher-background.jpg"))
        {
            bg.InterpolationMode = InterpolationMode.HighQualityBicubic;
            if (stream != null) using (var image = Image.FromStream(stream)) bg.DrawImage(image, 0, 0, W, H);
            else bg.Clear(Rgb(74, 60, 51));
            using (var barBrush = new SolidBrush(Rgb(13, 10, 9)))
                bg.FillRectangle(barBrush, 0, 0, W, TopH);
            using (var fade = new LinearGradientBrush(new Rectangle(0, FadeY - 1, W, H - FadeY + 2), Color.Black, Color.Black, 90f))
            {
                fade.InterpolationColors = new ColorBlend { Colors = new[] { Rgb(13, 10, 9, 0), Rgb(13, 10, 9, 230), Rgb(13, 10, 9) }, Positions = new[] { 0f, .26f, 1f } };
                bg.FillRectangle(fade, 0, FadeY, W, H - FadeY);
            }
            using (var panelBrush = new SolidBrush(Rgb(13, 10, 9, 200)))
                bg.FillRectangle(panelBrush, 0, TopH, PanelW, H - TopH);
        }
    }

    // Brushed silver, as on the title logo. Caller disposes the returned brush.
    static LinearGradientBrush Chrome(float y, float h)
    {
        var brush = new LinearGradientBrush(new RectangleF(0, y, 10, h), Color.White, Color.Gray, 90f);
        brush.InterpolationColors = new ColorBlend {
            Colors = new[] { Rgb(251, 251, 249), Rgb(212, 215, 216), Rgb(138, 143, 146), Rgb(201, 204, 204), Rgb(240, 240, 238) },
            Positions = new[] { 0f, .38f, .52f, .7f, 1f } };
        return brush;
    }

    static void Shadowed(Graphics g, string text, Font font, Brush brush, RectangleF rect, StringFormat format, int d)
    {
        using (var shadow = new SolidBrush(Rgb(30, 22, 18, 220)))
            g.DrawString(text, font, shadow, new RectangleF(rect.X + d, rect.Y + d, rect.Width, rect.Height), format);
        g.DrawString(text, font, brush, rect, format);
    }

    // A triangle pointing along dx, dy from its base centred on x, y.
    static void Arrow(Graphics g, float x, float y, int dx, int dy, Color color)
    {
        using (var brush = new SolidBrush(color))
            g.FillPolygon(brush, new[] { new PointF(x + 7 * dx, y + 7 * dy), new PointF(x - 5 * dy, y - 5 * dx), new PointF(x + 5 * dy, y + 5 * dx) });
    }

    static GraphicsPath Pill(float x, float y, float w, float h)
    {
        var path = new GraphicsPath();
        path.AddArc(x, y, h, h, 90, 180);
        path.AddArc(x + w - h, y, h, h, 270, 180);
        path.CloseFigure();
        return path;
    }

    static GraphicsPath DiscordLogo(float x, float y, float size)
    {
        var points = new PointF[DiscordOutline.Length / 2];
        for (int i = 0; i < points.Length; i++) points[i] = new PointF(DiscordOutline[2 * i], DiscordOutline[2 * i + 1]);
        var path = new GraphicsPath(FillMode.Alternate);
        path.AddBeziers(points);
        path.CloseFigure();
        path.AddEllipse(5.86f, 10.49f, 4.32f, 4.84f);
        path.AddEllipse(13.83f, 10.49f, 4.32f, 4.84f);
        using (var m = new Matrix(size / 24, 0, 0, size / 24, x, y))
            path.Transform(m);
        return path;
    }

    // A Discord badge (shields.io for-the-badge style, as in the README), right-aligned at right and centred on cy.
    RectangleF DrawDiscordBadge(Graphics g, float right, float cy)
    {
        const string label = "DISCORD";
        const float h = 28, pad = 10, logo = 16, gap = 7, spacing = 1.2f;
        float[] advance = label.Select(c => g.MeasureString(c.ToString(), badgeFont, PointF.Empty, typographic).Width + spacing).ToArray();
        var rect = new RectangleF(right - (pad + logo + gap + advance.Sum() - spacing + pad), cy - h / 2, 0, h);
        rect.Width = right - rect.X;
        using (var bg = new SolidBrush(Rgb(88, 101, 242)))
            g.FillRectangle(bg, rect);
        using (var logoPath = DiscordLogo(rect.X + pad, cy - logo / 2, logo))
            g.FillPath(Brushes.White, logoPath);
        float x = rect.X + pad + logo + gap, y = cy - badgeFont.GetHeight(g) / 2;
        for (int i = 0; i < label.Length; i++) { g.DrawString(label[i].ToString(), badgeFont, Brushes.White, x, y, typographic); x += advance[i]; }
        return rect;
    }

    void OpenDiscord()
    {
        try { Process.Start(DiscordUrl); }
        catch (Win32Exception) { notice = "No browser opened; visit " + DiscordUrl; }
    }

    protected override void OnPaint(PaintEventArgs e)
    {
        Graphics g = e.Graphics;
        g.SmoothingMode = SmoothingMode.AntiAlias;
        g.TextRenderingHint = TextRenderingHint.AntiAlias;
        // Plain Bilinear upscaling is a slow GDI+ path (~250ms a frame at 2.7x); this one is not.
        g.InterpolationMode = InterpolationMode.HighQualityBilinear;
        if (animTimer.Enabled)
        {
            g.DrawImage(animFrame, (ClientSize.Width - W * sceneScale) / 2f, (ClientSize.Height - H * sceneScale) / 2f, W * sceneScale, H * sceneScale);
            return;
        }
        if (ClientSize.Width != W || ClientSize.Height != H)
        {
            g.TranslateTransform((ClientSize.Width - W * sceneScale) / 2f, (ClientSize.Height - H * sceneScale) / 2f);
            g.ScaleTransform(sceneScale, sceneScale);
        }
        PaintScene(g, true);
    }

    void PaintScene(Graphics g, bool updateHitBoxes)
    {
        g.DrawImage(background, 0, 0);
        Color sand = Rgb(241, 197, 143), dark = Rgb(42, 29, 21), muted = Rgb(191, 178, 165);
        Color pillFill = Rgb(242, 227, 207);

        using (var mutedBrush = new SolidBrush(muted))
        using (var darkBrush = new SolidBrush(dark))
        using (var sandBrush = new SolidBrush(sand))
        using (var pillBrush = new SolidBrush(pillFill))
        using (var divider = new Pen(Rgb(255, 255, 255, 36)))
        {
            // Caption pills at the right of the top bar: minimize, fullscreen/restore, close.
            var newCaps = new RectangleF[3];
            float cx = W - Side;
            for (int c = 2; c >= 0; c--)
            {
                cx -= 22;
                if (c < 2) cx -= 6;
                newCaps[c] = new RectangleF(cx, TopH / 2 - 10, 22, 20);
                using (var capPath = Pill(cx, TopH / 2 - 10, 22, 20))
                    g.FillPath(hoverCap == c ? sandBrush : pillBrush, capPath);
                using (var pen = new Pen(dark, 2f) { StartCap = LineCap.Round, EndCap = LineCap.Round })
                {
                    float px = cx + 11, py = TopH / 2f;
                    if (c == 0) g.DrawLine(pen, px - 4, py + 4, px + 4, py + 4);
                    else if (c == 2) { g.DrawLine(pen, px - 4, py - 3, px + 4, py + 3); g.DrawLine(pen, px - 4, py + 3, px + 4, py - 3); }
                    else if (!fullscreen)
                    {
                        g.DrawLines(pen, new[] { new PointF(px - 5, py - 2), new PointF(px - 5, py - 5), new PointF(px - 2, py - 5) });
                        g.DrawLines(pen, new[] { new PointF(px + 2, py - 5), new PointF(px + 5, py - 5), new PointF(px + 5, py - 2) });
                        g.DrawLines(pen, new[] { new PointF(px - 5, py + 2), new PointF(px - 5, py + 5), new PointF(px - 2, py + 5) });
                        g.DrawLines(pen, new[] { new PointF(px + 2, py + 5), new PointF(px + 5, py + 5), new PointF(px + 5, py + 2) });
                    }
                    else
                    {
                        // Inward corners indicate exiting fullscreen.
                        g.DrawLines(pen, new[] { new PointF(px - 2, py - 5), new PointF(px - 2, py - 2), new PointF(px - 5, py - 2) });
                        g.DrawLines(pen, new[] { new PointF(px + 5, py - 2), new PointF(px + 2, py - 2), new PointF(px + 2, py - 5) });
                        g.DrawLines(pen, new[] { new PointF(px - 5, py + 2), new PointF(px - 2, py + 2), new PointF(px - 2, py + 5) });
                        g.DrawLines(pen, new[] { new PointF(px + 2, py + 5), new PointF(px + 2, py + 2), new PointF(px + 5, py + 2) });
                    }
                }
            }
            if (updateHitBoxes) caps = newCaps;
            RectangleF newDiscord = DrawDiscordBadge(g, cx - 12, TopH / 2f);
            if (updateHitBoxes) discord = newDiscord;
            float x = newDiscord.X - 16;

            // Adaptive input prompts: keyboard prompts until a controller is used, then Xbox or PlayStation glyphs.
            bool ps = gamepadMode && playstationPad;
            bool shoulders = ps && l1Glyph != null && r1Glyph != null;
            string[] labels = { "BACK", "SELECT", "CHANGE", "PAGE" };
            string[] names = gamepadMode
                ? new[] { ps ? "O" : "B", ps ? "X" : "A", "", ps ? "L1/R1" : "LB/RB" }
                : new[] { "ESC", "ENTER", "", "Q/E" };
            Image[] firstGlyphs = { ps ? circleGlyph : null, ps ? crossGlyph : null, null, shoulders ? l1Glyph : null };
            Image[] secondGlyphs = { null, null, null, shoulders ? r1Glyph : null };
            for (int i = 0; i < labels.Length; i++)
            {
                float textW = g.MeasureString(labels[i], smallFont).Width;
                x -= textW;
                g.DrawString(labels[i], smallFont, mutedBrush, new RectangleF(x, 0, textW + 4, TopH), near);
                x -= 6;
                if (names[i] == "")
                {
                    x -= 26;
                    using (var p = Pill(x, TopH / 2 - 10, 26, 20)) g.FillPath(pillBrush, p);
                    Arrow(g, x + 11, TopH / 2, -1, 0, dark);
                    Arrow(g, x + 15, TopH / 2, 1, 0, dark);
                }
                else if (firstGlyphs[i] != null)
                {
                    float w = secondGlyphs[i] == null ? 26 : 44;
                    x -= w;
                    using (var p = Pill(x, TopH / 2 - 10, w, 20)) g.FillPath(pillBrush, p);
                    g.DrawImage(firstGlyphs[i], x + 5, TopH / 2 - 8, 16, 16);
                    if (secondGlyphs[i] != null) g.DrawImage(secondGlyphs[i], x + 23, TopH / 2 - 8, 16, 16);
                }
                else
                {
                    float w = names[i].Length > 1 ? g.MeasureString(names[i], smallFont).Width + 8 : 20;
                    x -= w;
                    using (var p = Pill(x, TopH / 2 - 10, w, 20)) g.FillPath(pillBrush, p);
                    g.DrawString(names[i], smallFont, darkBrush, new RectangleF(x, TopH / 2 - 10, w, 20), center);
                }
                x -= 14;
            }

            // Left status text bounded strictly left of the prompts so it can never collide.
            string fullLeft = (pending != null ? "" : "DEAD OR ALIVE 2 ULTIMATE  \u00B7  ") + (built ? "READY TO PLAY" : "NOT BUILT YET") + (pending != null ? "  \u00B7  UPDATE AVAILABLE" : "");
            string shortLeft = "DOA2U  \u00B7  " + (built ? "READY TO PLAY" : "NOT BUILT YET") + (pending != null ? "  \u00B7  UPDATE" : "");
            float leftAvail = Math.Max(80, x - Side);
            string leftText = g.MeasureString(fullLeft, smallFont).Width <= leftAvail ? fullLeft : shortLeft;
            g.DrawString(leftText, smallFont, mutedBrush, new RectangleF(Side, 0, leftAvail, TopH), near);

            // Logo in the sky right of the moon, sized to stay clear of it.
            float right = W - 44, two = g.MeasureString("2", bigFont).Width;
            using (var c2 = Chrome(60, 72)) Shadowed(g, "2", bigFont, c2, new RectangleF(0, 60, right, 74), far, 3);
            using (var c1 = Chrome(78, 44)) Shadowed(g, "DEAD OR ALIVE", logoFont, c1, new RectangleF(0, 78, right - two + 4, 46), far, 3);
            using (var c3 = Chrome(124, 30)) Shadowed(g, "ULTIMATE", ultimateFont, c3, new RectangleF(0, 124, right - 4, 30), far, 2);

            // The left panel: page tabs spread across it, the current one underlined in sunset gold and lit while focused.
            var newTabs = new RectangleF[pages.Length];
            Font tabSize = tabFont;
            float[] widths = new float[pages.Length];
            float total = 0, room = PanelW - 2 * Inset;
            for (int size = 14; ; size--)
            {
                total = 0;
                for (int m = 0; m < pages.Length; m++) total += widths[m] = g.MeasureString(pages[m].Name, tabSize).Width;
                if (total + 12 * (pages.Length - 1) <= room || size <= 10) break;
                if (tabSize != tabFont) tabSize.Dispose();
                tabSize = new Font("Arial", size - 1, FontStyle.Bold | FontStyle.Italic, GraphicsUnit.Pixel);
            }
            float gap = pages.Length > 1 ? (room - total) / (pages.Length - 1) : 0;
            float tx = Inset;
            for (int m = 0; m < pages.Length; m++)
            {
                float w = widths[m];
                newTabs[m] = new RectangleF(tx - 4, TabY, w + 8, TabH);
                if (m == menu && !inPage)
                {
                    using (var focusFill = new SolidBrush(Rgb(232, 191, 138, 85)))
                    using (var focusPen = new Pen(sand, 1.5f))
                    {
                        g.FillRectangle(focusFill, tx - 6, TabY, w + 12, TabH + 2);
                        g.DrawRectangle(focusPen, tx - 6, TabY, w + 12, TabH + 2);
                    }
                }
                else if (m == hoverTab && m != menu)
                {
                    using (var hoverFill = new SolidBrush(Rgb(232, 191, 138, 35)))
                        g.FillRectangle(hoverFill, tx - 4, TabY, w + 8, TabH);
                }
                Color tc = m == menu ? (inPage ? Rgb(255, 243, 228) : Color.White) : (m == hoverTab ? Rgb(232, 222, 212) : Rgb(169, 156, 144));
                using (var tb = new SolidBrush(tc))
                    g.DrawString(pages[m].Name, tabSize, tb, new RectangleF(tx, TabY, w + 2, TabH), near);
                if (m == menu)
                {
                    using (var under = new LinearGradientBrush(new RectangleF(tx - 1, 0, w + 2, 1), Rgb(247, 220, 181), Rgb(201, 138, 85), 0f))
                        g.FillRectangle(under, tx, TabY + TabH, w, 3);
                }
                tx += w + gap;
            }
            if (updateHitBoxes) tabs = newTabs;
            if (tabSize != tabFont) tabSize.Dispose();
            g.DrawLine(divider, Inset, ListY - 6, PanelW - Inset, ListY - 6);

            // The page's scrollable rows: label on the left, fixed-position < VALUE > or action pill on the right.
            Page page = pages[menu];
            Row[] rows = page.Rows;
            ClampScroll();
            int visible = VisibleRows;
            int endRow = Math.Min(rows.Length, scroll + visible);
            for (int i = scroll; i < endRow; i++)
            {
                Row r = rows[i];
                float y = ListY + (i - scroll) * RowH, cy = y + RowH / 2f;
                bool selected = inPage && i == row;
                if (selected)
                {
                    using (var rowFill = new SolidBrush(Rgb(232, 191, 138, 48)))
                        g.FillRectangle(rowFill, Inset, y, PanelW - 2 * Inset - 6, RowH);
                }
                using (var labelBrush = new SolidBrush(selected ? Color.White : Rgb(198, 182, 166)))
                    g.DrawString(r.Label.ToUpperInvariant(), itemFont, labelBrush, new RectangleF(Inset + 10, y, ArrowLeftX - Inset - 14, RowH), near);
                if (r.Names == null)
                {
                    string verb = Verb(r.Action);
                    float pw = Math.Max(72, g.MeasureString(verb, smallFont).Width + 20);
                    var pill = new RectangleF(ValueRight - pw, cy - 11, pw, 22);
                    bool cancelStyle = r.Action == "build" && build != null && task == "build";
                    using (var p = Pill(pill.X, pill.Y, pill.Width, pill.Height))
                    using (var pFill = new SolidBrush(cancelStyle ? Rgb(210, 82, 72, selected ? 255 : 190) : (selected ? sand : Rgb(241, 197, 143, 40))))
                    using (var pText = new SolidBrush(cancelStyle ? Color.White : (selected ? dark : sand)))
                    {
                        g.FillPath(pFill, p);
                        g.DrawString(verb, smallFont, pText, pill, center);
                    }
                    continue;
                }
                string value = r.Names[r.Index].ToUpperInvariant();
                bool leftHot = hoverArrowRow == i && hoverArrowDir < 0;
                bool rightHot = hoverArrowRow == i && hoverArrowDir > 0;
                Color leftArrowColor = leftHot ? Color.White : (selected ? sand : Rgb(241, 197, 143, 130));
                Color rightArrowColor = rightHot ? Color.White : (selected ? sand : Rgb(241, 197, 143, 130));
                if (leftHot) using (var hb = new SolidBrush(Rgb(241, 197, 143, 45))) g.FillRectangle(hb, ArrowLeftX, y + 4, ArrowHitW, RowH - 8);
                if (rightHot) using (var hb = new SolidBrush(Rgb(241, 197, 143, 45))) g.FillRectangle(hb, ArrowRightX, y + 4, ArrowHitW, RowH - 8);
                Arrow(g, ArrowLeftX + ArrowHitW / 2f + 2, cy, -1, 0, leftArrowColor);
                Arrow(g, ArrowRightX + ArrowHitW / 2f - 2, cy, 1, 0, rightArrowColor);
                var valRect = new RectangleF(ArrowLeftX + ArrowHitW, y, ArrowRightX - (ArrowLeftX + ArrowHitW), RowH);
                using (var vb = new SolidBrush(selected ? Color.White : Rgb(232, 222, 212)))
                    g.DrawString(value, menuFont, vb, valRect, center);
            }

            // Scrollbar track and thumb whenever the page has more rows than fit.
            if (rows.Length > visible)
            {
                float trackX = PanelW - Inset - 2;
                float trackH = visible * RowH;
                float thumbH = Math.Max(20f, trackH * visible / rows.Length);
                float thumbY = ListY + (trackH - thumbH) * scroll / Math.Max(1, rows.Length - visible);
                using (var trackBrush = new SolidBrush(Rgb(255, 255, 255, 28)))
                using (var thumbBrush = new SolidBrush(Rgb(241, 197, 143, 180)))
                {
                    g.FillRectangle(trackBrush, trackX, ListY, 3, trackH);
                    g.FillRectangle(thumbBrush, trackX, thumbY, 3, thumbH);
                }
            }

            // Dedicated task progress strip so row help descriptions remain visible during builds/imports.
            RectangleF newCancelBtn = RectangleF.Empty;
            if (HasTaskBar)
            {
                using (var stripBg = new SolidBrush(Rgb(232, 191, 138, 32)))
                    g.FillRectangle(stripBg, Inset, TaskBarY, PanelW - 2 * Inset, TaskBarH);
                float textRight = PanelW - Inset - 8;
                if (build != null)
                {
                    newCancelBtn = new RectangleF(PanelW - Inset - 66, TaskBarY + 2, 62, TaskBarH - 4);
                    using (var cp = Pill(newCancelBtn.X, newCancelBtn.Y, newCancelBtn.Width, newCancelBtn.Height))
                    using (var cb = new SolidBrush(hoverCancel ? Rgb(224, 96, 86) : Rgb(186, 68, 60)))
                        g.FillPath(cb, cp);
                    g.DrawString("CANCEL", smallFont, Brushes.White, newCancelBtn, center);
                    textRight = newCancelBtn.X - 6;
                }
                string barText = taskProgress ?? (detecting ? "Checking the disc..." : "Working...");
                using (var tb = new SolidBrush(sand))
                    g.DrawString(barText, smallFont, tb, new RectangleF(Inset + 8, TaskBarY, Math.Max(40, textRight - (Inset + 8)), TaskBarH), near);
            }
            if (updateHitBoxes) cancelBtn = newCancelBtn;

            // The focused row's information, the page's while the tabs have focus, or a transient notice: two lines at most.
            string info = notice ?? (inPage ? rows[row].Info : page.Info);
            g.DrawLine(divider, Inset, InfoDividerY, PanelW - Inset, InfoDividerY);
            using (var infoBrush = new SolidBrush(Rgb(216, 202, 188)))
                g.DrawString(info, infoFont, infoBrush, new RectangleF(Inset, InfoY, PanelW - 2 * Inset, 2 * infoFont.GetHeight(g) + 2), wrap);
        }
    }

    void StartBuild()
    {
        if (build != null) { CancelBuild(true); return; }
        if (installing || detecting) { notice = "Wait for the current task to finish"; return; }
        if (!Game.IsIso(gameSource)) { notice = "Choose your Disc 2 ISO first"; return; }
        if (Game.Python == null) { MessageBox.Show(this, Game.PythonMessage, Game.Title); return; }
        TrySaveSettings(false);
        lock (buildLines) buildLines.Clear();
        buildStart = DateTime.Now;
        build = Game.StartPython(@"tools\build_game.py", Game.QuoteArg(gameSource), line => { lock (buildLines) buildLines.Add(line); });
        task = "build";
        taskProgress = "Building 00:00  \u00B7  Starting...";
        notice = null;
        timer.Start();
    }

    void CancelBuild(bool ask)
    {
        if (build == null || build.HasExited) return;
        if (ask && MessageBox.Show(this, task == "build" ? "Stop the build?" : "Stop the import?", Game.Title, MessageBoxButtons.YesNo) != DialogResult.Yes)
            return;
        if (build == null || build.HasExited) return;
        timer.Stop();
        voicesNext = null;
        try
        {
            using (var kill = Process.Start(new ProcessStartInfo("taskkill", "/T /F /PID " + build.Id) { UseShellExecute = false, CreateNoWindow = true }))
                kill.WaitForExit(10000);
        }
        catch (Exception) { }
        try { build.WaitForExit(5000); } catch (Exception) { }
        build.Dispose();
        build = null;
        taskProgress = null;
        notice = task == "build" ? "Build cancelled" : "Import cancelled";
        task = "build";
        Invalidate();
    }

    // A DOA3, DOAXBV or DOA4 disc gives the Jukebox its music; DOA4 then the fighters' hit voices.
    void ImportDisc(string iso, string game = null)
    {
        if (game == null) { DetectDiscAsync(iso, result => ImportDisc(iso, result)); return; }
        if (game != "doa3" && game != "doa4" && game != "doaxbv") { notice = "Choose a Dead or Alive 3, 4 or Xtreme Beach Volleyball disc to import."; return; }
        StartImport(iso, false, game == "doa4");
    }

    // Imports a DOA3, DOAXBV or DOA4 disc's music into jukebox\, as a build runs.
    void StartImport(string iso, bool voices = false, bool thenVoices = false)
    {
        if (build != null) { notice = "Wait for the " + (task != "build" ? "import" : "build") + " to finish"; return; }
        if (installing || detecting) { notice = "Wait for the current task to finish"; return; }
        if (Game.Python == null) { MessageBox.Show(this, Game.PythonMessage, Game.Title); return; }
        // Set only once an import really starts, so a refused one cannot chain voices later.
        if (!voices) voicesNext = thenVoices ? iso : null;
        lock (buildLines) buildLines.Clear();
        buildStart = DateTime.Now;
        build = Game.StartPython(voices ? @"tools\import_doa4_voices.py" : @"tools\import_soundtrack.py",
            Game.QuoteArg(iso), line => { lock (buildLines) buildLines.Add(line); });
        task = voices ? "voices" : "import";
        menu = voices ? AudioPage : JukeboxPage; inPage = true; row = voices ? 2 : 0; ClampScroll();
        taskProgress = voices ? "Importing DOA4 hit voices..." : "Importing soundtrack...";
        notice = null;
        timer.Start();
    }

    // doa2u, doa3, doa4, doaxbv or unknown, from the disc's files.
    string DetectDisc(string iso)
    {
        if (Game.Python == null) return "unknown";
        var lines = new List<string>();
        using (Process detect = Game.StartPython(@"tools\import_soundtrack.py", "--detect " + Game.QuoteArg(iso), line => { lock (lines) lines.Add(line); }))
        {
            detectProcess = detect;
            try
            {
                if (!detect.WaitForExit(60000))
                {
                    try { detect.Kill(); detect.WaitForExit(5000); } catch (Exception) { }
                    return "unknown";
                }
                detect.WaitForExit(); // Wait for both asynchronous output readers to finish.
                if (detect.ExitCode != 0) return "unknown";
            }
            finally { detectProcess = null; }
        }
        lock (lines) return lines.LastOrDefault() ?? "unknown";
    }

    void DetectDiscAsync(string path, Action<string> complete)
    {
        if (detecting || build != null || installing) { notice = "Wait for the current task to finish"; Invalidate(); return; }
        detecting = true;
        taskProgress = "Checking disc: " + Path.GetFileName(path) + "...";
        Invalidate();
        System.Threading.ThreadPool.QueueUserWorkItem(delegate
        {
            string game = "unknown";
            try { game = DetectDisc(path); }
            catch (Exception) { }
            if (IsDisposed || Disposing) return;
            try { BeginInvoke((Action)delegate
            {
                detecting = false;
                if (build == null && !installing) taskProgress = null;
                if (build == null && !installing) complete(game);
                Invalidate();
            }); } catch (InvalidOperationException) { }
        });
    }

    void BuildTick()
    {
        string last;
        lock (buildLines) last = buildLines.LastOrDefault();
        taskProgress = (task != "build" ? "Importing " : "Building ") + (DateTime.Now - buildStart).ToString(@"mm\:ss") + (last != null ? "  \u00B7  " + last.Trim() : "");
        if (build.HasExited) { timer.Stop(); FinishBuild(); }
        Invalidate();
    }

    void FinishBuild()
    {
        // Waits for the redirected output to drain.
        build.WaitForExit();
        int code = build.ExitCode;
        build.Dispose();
        build = null;
        taskProgress = null;
        string[] lines;
        lock (buildLines) lines = buildLines.ToArray();
        if (task != "build")
        {
            bool voices = task == "voices";
            task = "build";
            string importLog = Game.Private(voices ? "voice-import.log" : "import.log");
            try { File.WriteAllLines(importLog, lines); } catch (IOException) { }
            pages[JukeboxPage].Info = JukeboxStatus();
            if (code == 0 && !voices && voicesNext != null) { string iso = voicesNext; voicesNext = null; StartImport(iso, true); return; }
            voicesNext = null;
            if (code == 0 && voices && voiceSetting.Index == 0)
            {
                // The player imported voices to hear them: turn Hit Voices on.
                voiceSetting.Index = voiceSetting.Default;
                TrySaveSettings(false);
            }
            if (code == 0) { notice = voices ? "Voices imported. Choose Edit Voices to customize your clips" : "Imported. Open JUKEBOX in the game's main menu"; return; }
            notice = voices ? @"Voice import failed; see private\voice-import.log" : @"Import failed; see private\import.log";
            MessageBox.Show(this, "The import failed:\n\n" + string.Join("\n", lines.Skip(Math.Max(0, lines.Length - 8))) + "\n\nFull output: " + Game.RedactPrivate(importLog), Game.Title);
            return;
        }
        try { File.WriteAllLines(buildLog, lines); } catch (IOException) { }
        built = File.Exists(Game.Runner);
        pages[GamePage].Info = BuildStatus();
        if (code == 0)
        {
            notice = "Build complete. Choose Start Game (or press F5) to play";
            // Only move the cursor if the player is still on the GAME page; never yank them out of settings.
            if (menu == GamePage) { inPage = true; row = 0; ClampScroll(); }
            return;
        }
        notice = @"Build failed; see private\build.log";
        MessageBox.Show(this, "The build failed:\n\n" + string.Join("\n", lines.Skip(Math.Max(0, lines.Length - 8))) + "\n\nFull output: " + Game.RedactPrivate(buildLog), Game.Title);
    }

    protected override void OnFormClosing(FormClosingEventArgs e)
    {
        base.OnFormClosing(e);
        if (installing) { notice = "Wait for the update to finish"; e.Cancel = true; Invalidate(); return; }
        if (build != null && !build.HasExited)
        {
            if (MessageBox.Show(this, task == "build" ? "Stop the build?" : "Stop the import?", Game.Title, MessageBoxButtons.YesNo) != DialogResult.Yes) { e.Cancel = true; return; }
            CancelBuild(false);
        }
        Process detect = detectProcess;
        if (detect != null)
        {
            try { if (!detect.HasExited) detect.Kill(); } catch (Exception) { }
        }
        // Save once on exit (plain close preserves a saved 21:9 shape; play sizes it to the current monitor).
        TrySaveSettings(Tag as string == "play");
    }

    static int Clamp(int value, int max) { return Math.Min(Math.Max(value, 0), max); }
    static int Wrap(int value, int count) { return count <= 0 ? 0 : (value % count + count) % count; }
    Row[] Rows { get { return pages[menu].Rows; } }

    void ClearTransientState()
    {
        notice = null;
        if (DateTime.UtcNow >= resetArmedUntil) resetArmedPage = -1;
    }

    // Switches page with wrap-around; keeps focus state and resets row/scroll to top.
    void SwitchPage(int delta)
    {
        int m = Wrap(menu + delta, pages.Length);
        if (m != menu) { menu = m; row = 0; scroll = 0; resetArmedPage = -1; }
    }

    void ChangeValue(int delta)
    {
        if (!inPage) return;
        Row r = Rows[row];
        if (r.Names != null && r.Names.Length > 0) r.Index = Wrap(r.Index + delta, r.Names.Length);
    }

    // Start Game, F5, and the pad's START from any page.
    void PlayGame()
    {
        if (installing) notice = "Wait for the update to finish";
        else if (build != null || detecting) notice = "Wait for the current task to finish";
        else if (!built) { menu = GamePage; inPage = true; row = Game.IsIso(gameSource) ? 2 : 1; scroll = 0; notice = "Build the game first"; }
        else { Tag = "play"; Close(); }
    }

    void Accept()
    {
        Page page = pages[menu];
        if (!inPage) { inPage = true; row = 0; ClampScroll(); return; }
        Row r = page.Rows[row];
        // On a setting row, Enter/Space/A cycles the value (toggles Off/On immediately).
        if (r.Names != null) { ChangeValue(1); return; }
        if (r.Action == "default")
        {
            if (resetArmedPage == menu && DateTime.UtcNow < resetArmedUntil)
            {
                foreach (Row each in page.Rows) if (each.Names != null) each.Index = each.Default;
                resetArmedPage = -1;
                notice = "Defaults restored on " + page.Name;
            }
            else
            {
                resetArmedPage = menu;
                resetArmedUntil = DateTime.UtcNow.AddSeconds(4);
                notice = "Press Reset again to restore defaults on " + page.Name;
            }
        }
        else if (r.Action == "play") PlayGame();
        else if (r.Action == "game")
        {
            if (build != null || installing || detecting) { notice = "Wait for the current task to finish"; return; }
            using (var dialog = new OpenFileDialog { Title = "Dead or Alive Ultimate Disc 2 ISO", Filter = "Xbox ISO|*.iso;*.xiso|All files|*.*" })
                if (dialog.ShowDialog(this) == DialogResult.OK) UseDisc(dialog.FileName, false);
        }
        else if (r.Action == "build") StartBuild();
        else if (r.Action == "import")
        {
            if (build != null || installing || detecting) { notice = "Wait for the current task to finish"; return; }
            using (var dialog = new OpenFileDialog { Title = "Dead or Alive 3, Dead or Alive 4 or Xtreme Beach Volleyball ISO", Filter = "Xbox or Xbox 360 ISO|*.iso;*.xiso|All files|*.*" })
                if (dialog.ShowDialog(this) == DialogResult.OK) ImportDisc(dialog.FileName);
        }
        else if (r.Action == "voices")
        {
            if (build != null || installing || detecting) { notice = "Wait for the current task to finish"; return; }
            using (var dialog = new OpenFileDialog { Title = "Import voices from your Dead or Alive 4 ISO", Filter = "Xbox 360 ISO|*.iso;*.xiso|All files|*.*" })
                if (dialog.ShowDialog(this) == DialogResult.OK) StartImport(dialog.FileName, true);
        }
        else if (r.Action == "voice-editor")
        {
            if (build != null || installing || detecting) { notice = "Wait for the current task to finish"; return; }
            string editor = Path.Combine(Game.Root, "VoiceEditor.exe");
            if (!File.Exists(editor)) { notice = "Build the game to get the Voice Editor"; return; }
            try { Process.Start(new ProcessStartInfo(editor) { WorkingDirectory = Game.Root }); }
            catch (Exception error) { notice = "Could not open Voice Editor: " + error.Message; }
        }
        else if (r.Action == "update") Update(false);
        else if (r.Action == "names")
        {
            string folder = Game.Jukebox(), editor = Path.Combine(Game.Root, "JukeboxEditor.exe");
            Directory.CreateDirectory(folder);
            try
            {
                if (File.Exists(editor)) Process.Start(new ProcessStartInfo(editor) { WorkingDirectory = Game.Root });
                else { Process.Start("explorer.exe", Game.QuoteArg(folder)); notice = "Build the game to get the Jukebox Editor; names.txt in each folder names its tracks"; }
            }
            catch (Exception) { notice = "Open " + folder + " to rename tracks"; }
        }
    }

    void Back(bool canClose)
    {
        if (inPage) inPage = false;
        else if (canClose) Close();
    }

    // Up and Down move between rows (Up from row 0 focuses the tab strip); Left and Right change a value or page.
    void Press(Keys key, Keys modifiers, bool fromGamepad)
    {
        if (gamepadMode != fromGamepad) gamepadMode = fromGamepad;
        ClearTransientState();
        bool noMod = (modifiers & (Keys.Control | Keys.Alt)) == 0;
        if (key == Keys.Return && (modifiers & Keys.Alt) != 0) { ToggleFullscreen(); Invalidate(); return; }
        if (key == Keys.Return && (modifiers & Keys.Control) != 0) { PlayGame(); Invalidate(); return; }
        if (key == Keys.Tab && noMod) { SwitchPage((modifiers & Keys.Shift) != 0 ? -1 : 1); Invalidate(); return; }
        if (key == Keys.F11) { ToggleFullscreen(); Invalidate(); return; }
        if (key == Keys.F5) { PlayGame(); Invalidate(); return; }
        switch (key)
        {
            case Keys.Left:
            case Keys.A:
                if (key == Keys.A && !noMod) break;
                if (inPage) ChangeValue(-1); else SwitchPage(-1);
                break;
            case Keys.Right:
            case Keys.D:
                if (key == Keys.D && !noMod) break;
                if (inPage) ChangeValue(1); else SwitchPage(1);
                break;
            case Keys.Q:
            case Keys.PageUp:
                if (key == Keys.Q && !noMod) break;
                SwitchPage(-1);
                break;
            case Keys.E:
            case Keys.PageDown:
                if (key == Keys.E && !noMod) break;
                SwitchPage(1);
                break;
            case Keys.Up:
            case Keys.W:
                if (key == Keys.W && !noMod) break;
                if (inPage) { if (row == 0) inPage = false; else { row--; ClampScroll(); } }
                break;
            case Keys.Down:
            case Keys.S:
                if (key == Keys.S && !noMod) break;
                if (!inPage) { inPage = true; row = 0; ClampScroll(); }
                else { row = Wrap(row + 1, Rows.Length); ClampScroll(); }
                break;
            case Keys.Return:
            case Keys.Space:
                Accept();
                break;
            case Keys.Play:
                PlayGame(); // the pad's START only
                break;
            case Keys.Escape:
                Back(true);
                break;
            case Keys.Back:
                Back(false); // Backspace steps out to tabs but never quits the window unexpectedly
                break;
        }
        Invalidate();
    }

    // A form without controls would otherwise spend the arrow/Tab keys on focus moves.
    protected override bool ProcessDialogKey(Keys keyData) { return false; }
    protected override void OnKeyDown(KeyEventArgs e)
    {
        base.OnKeyDown(e);
        if (e.KeyCode != Keys.Play) Press(e.KeyCode, e.Modifiers, false);
    }

    // Choosing via Disc 2 ISO selects the disc and focuses Build (matching Linux/macOS);
    // dropping an ISO (or passing one on the command line) starts the build right away.
    void UseDisc(string path, bool autoStart)
    {
        if (build != null || installing || detecting) { notice = "Wait for the current task to finish"; return; }
        gameSource = path;
        chooseGame.Info = SourceName();
        menu = GamePage; inPage = true; row = 2; scroll = 0;
        if (autoStart) StartBuild();
        else notice = "Disc selected: " + Path.GetFileName(path) + ". Choose Build to start";
    }

    static string Dropped(DragEventArgs e)
    {
        var files = e.Data.GetData(DataFormats.FileDrop) as string[];
        return files != null && files.Length > 0 && Game.IsIso(files[0]) ? files[0] : null;
    }
    protected override void OnDragEnter(DragEventArgs e) { if (Dropped(e) != null) e.Effect = DragDropEffects.Copy; }
    protected override void OnDragDrop(DragEventArgs e)
    {
        string path = Dropped(e);
        if (path == null) return;
        DetectDiscAsync(path, delegate (string game)
        {
            if (game == "doa3" || game == "doa4" || game == "doaxbv") ImportDisc(path, game);
            // Unknown (no Python, or detection failed) keeps the old behaviour: build it.
            else UseDisc(path, true);
        });
        Activate();
        Invalidate();
    }

    int ReadPadButtons()
    {
        int sdlButtons;
        bool ps;
        if (SdlPad.Poll(out sdlButtons, out ps))
        {
            if (ps != playstationPad) { playstationPad = ps; if (gamepadMode) Invalidate(); }
            return sdlButtons;
        }
        try { return Pad.Buttons(); }
        catch (DllNotFoundException) { return 0; }
    }

    // D-pad or left stick, A/Cross, START plays, B/Circle or BACK, LB/RB or L1/R1 switch pages.
    void PadTick()
    {
        int buttons = ReadPadButtons();
        // Keep padHeld current even while unfocused so returning from a dialog never fires stale edges.
        if (ActiveForm != this)
        {
            padHeld = buttons;
            padDirX = padDirY = 0;
            return;
        }
        int pressed = buttons & ~padHeld;
        padHeld = buttons;

        // Edge-triggered non-directional buttons (processed independently so simultaneous presses are never dropped).
        if ((pressed & 0x1000) != 0) Press(Keys.Return, Keys.None, true);
        if ((pressed & 0x10) != 0) Press(Keys.Play, Keys.None, true);
        if ((pressed & 0x2000) != 0 || (pressed & 0x20) != 0) Press(Keys.Escape, Keys.None, true);
        if ((pressed & 0x100) != 0) Press(Keys.PageUp, Keys.None, true);
        if ((pressed & 0x200) != 0) Press(Keys.PageDown, Keys.None, true);

        // Directions with hold-repeat; diagonals prioritize horizontal (matching launcher_sdl.cpp).
        int dx = ((buttons & 0x8) != 0 ? 1 : 0) - ((buttons & 0x4) != 0 ? 1 : 0);
        int dy = ((buttons & 0x2) != 0 ? 1 : 0) - ((buttons & 0x1) != 0 ? 1 : 0);
        if (dx != 0) dy = 0;
        DateTime now = DateTime.UtcNow;
        if (dx != padDirX || dy != padDirY)
        {
            padDirX = dx; padDirY = dy;
            padRepeat = now.AddMilliseconds(350);
            if (dx != 0) Press(dx < 0 ? Keys.Left : Keys.Right, Keys.None, true);
            else if (dy != 0) Press(dy < 0 ? Keys.Up : Keys.Down, Keys.None, true);
        }
        else if ((dx != 0 || dy != 0) && now >= padRepeat)
        {
            padRepeat = now.AddMilliseconds(120);
            if (dx != 0) Press(dx < 0 ? Keys.Left : Keys.Right, Keys.None, true);
            else Press(dy < 0 ? Keys.Up : Keys.Down, Keys.None, true);
        }
    }

    // Maps any client pixel coordinate back into the 960x540 logical scene.
    PointF LayoutPoint(Point p)
    {
        return new PointF((p.X - (ClientSize.Width - W * sceneScale) / 2f) / sceneScale,
            (p.Y - (ClientSize.Height - H * sceneScale) / 2f) / sceneScale);
    }

    int HitCap(float x, float y)
    {
        if (caps == null) return -1;
        for (int c = 0; c < caps.Length; c++) if (caps[c].Contains(x, y)) return c;
        return -1;
    }

    void PressCap(int c)
    {
        if (c == 0 && animTimer.Enabled) return;
        if (c == 0) WindowState = FormWindowState.Minimized;
        else if (c == 1) ToggleFullscreen();
        else Close();
    }

    // A borderless window covering the whole monitor is fullscreen, taskbar included.
    void ToggleFullscreen()
    {
        if (animTimer.Enabled) return;
        if (!fullscreen)
        {
            fullscreen = true;
            restoreBounds = Bounds;
            Rectangle target = Screen.FromControl(this).Bounds;
            StartZoom(sceneScale, Math.Min(target.Width / (float)W, target.Height / (float)H), true);
            MoveWindowNoCopy(target);
        }
        else
        {
            float restoreScale = Math.Min(restoreBounds.Width / (float)W, restoreBounds.Height / (float)H);
            StartZoom(sceneScale, restoreScale, false);
        }
    }

    void StartZoom(float from, float to, bool enter)
    {
        // Render a clean 1x snapshot into animFrame without mutating fullscreen or hit-test rectangles.
        using (Graphics g = Graphics.FromImage(animFrame))
        {
            g.SmoothingMode = SmoothingMode.AntiAlias;
            g.TextRenderingHint = TextRenderingHint.AntiAlias;
            g.InterpolationMode = InterpolationMode.HighQualityBilinear;
            PaintScene(g, false);
        }
        animFrom = from; animTo = to; animMax = enter; animStart = DateTime.Now;
        animTimer.Start();
    }

    void AnimTick()
    {
        float t = (float)(DateTime.Now - animStart).TotalMilliseconds / AnimMs;
        if (t >= 1)
        {
            animTimer.Stop();
            if (!animMax) { fullscreen = false; MoveWindowNoCopy(restoreBounds); }
            UpdateSceneScale();
        }
        else sceneScale = animFrom + (animTo - animFrom) * (t * t * (3 - 2 * t));
        Invalidate();
    }

    int HitTab(float x, float y)
    {
        if (tabs == null) return -1;
        for (int m = 0; m < tabs.Length; m++) if (tabs[m].Contains(x, y)) return m;
        return -1;
    }

    int HitRow(float x, float y)
    {
        if (y < ListY || y >= ListBottom || x < Inset || x >= PanelW - Inset - 6) return -1;
        int i = scroll + (int)((y - ListY) / RowH);
        return i >= 0 && i < Rows.Length ? i : -1;
    }

    int HitArrowDir(int rowIndex, float x)
    {
        if (rowIndex < 0 || rowIndex >= Rows.Length || Rows[rowIndex].Names == null) return 0;
        if (x >= ArrowLeftX && x < ArrowLeftX + ArrowHitW) return -1;
        if (x >= ArrowRightX && x < ArrowRightX + ArrowHitW) return 1;
        return 0;
    }

    protected override void OnMouseMove(MouseEventArgs e)
    {
        // Borderless window drag on left button only; drop drag if button was released outside.
        if (drag.HasValue)
        {
            if (fullscreen || (e.Button & MouseButtons.Left) == 0) { drag = null; return; }
            Location = new Point(Left + e.X - drag.Value.X, Top + e.Y - drag.Value.Y);
            return;
        }
        PointF p = LayoutPoint(e.Location);
        int cap = HitCap(p.X, p.Y);
        int m = HitTab(p.X, p.Y);
        int i = HitRow(p.X, p.Y);
        int arrowDir = HitArrowDir(i, p.X);
        bool overCancel = !cancelBtn.IsEmpty && cancelBtn.Contains(p);
        bool overDiscord = discord.Contains(p);
        Cursor = (overDiscord || overCancel || cap >= 0 || m >= 0 || i >= 0) ? Cursors.Hand : Cursors.Default;

        bool dirty = false;
        if (cap != hoverCap) { hoverCap = cap; dirty = true; }
        // Hovering a tab highlights it visually without stealing the active page!
        if (m != hoverTab) { hoverTab = m; dirty = true; }
        if (overCancel != hoverCancel) { hoverCancel = overCancel; dirty = true; }
        if (i != hoverArrowRow || arrowDir != hoverArrowDir) { hoverArrowRow = i; hoverArrowDir = arrowDir; dirty = true; }
        if (i >= 0 && (!inPage || i != row)) { inPage = true; row = i; dirty = true; }
        if (dirty) Invalidate();
    }

    protected override void OnMouseDown(MouseEventArgs e)
    {
        if (gamepadMode) { gamepadMode = false; Invalidate(); }
        if (fullscreen || e.Button != MouseButtons.Left) return;
        PointF p = LayoutPoint(e.Location);
        if (p.Y < TopH && !discord.Contains(p) && HitCap(p.X, p.Y) < 0) drag = e.Location;
    }

    protected override void OnMouseUp(MouseEventArgs e) { drag = null; }

    protected override void OnMouseDoubleClick(MouseEventArgs e)
    {
        if (e.Button != MouseButtons.Left) return;
        PointF p = LayoutPoint(e.Location);
        if (p.Y < TopH && !discord.Contains(p) && HitCap(p.X, p.Y) < 0) ToggleFullscreen();
    }

    protected override void OnMouseWheel(MouseEventArgs e)
    {
        base.OnMouseWheel(e);
        if (Rows.Length <= VisibleRows) return;
        int maxScroll = Rows.Length - VisibleRows;
        int next = Clamp(scroll + (e.Delta > 0 ? -1 : 1), maxScroll);
        if (next != scroll) { scroll = next; Invalidate(); }
    }

    protected override void OnMouseLeave(EventArgs e)
    {
        base.OnMouseLeave(e);
        if (hoverCap >= 0 || hoverTab >= 0 || hoverCancel || hoverArrowRow >= 0)
        {
            hoverCap = hoverTab = hoverArrowRow = -1;
            hoverArrowDir = 0;
            hoverCancel = false;
            Invalidate();
        }
    }

    protected override void OnResize(EventArgs e)
    {
        base.OnResize(e);
        if (!animTimer.Enabled) UpdateSceneScale();
        Invalidate();
    }

    protected override void OnMouseClick(MouseEventArgs e)
    {
        if (e.Button != MouseButtons.Left) return; // Right-click never closes the launcher.
        if (gamepadMode) gamepadMode = false;
        ClearTransientState();
        PointF p = LayoutPoint(e.Location);
        if (HitCap(p.X, p.Y) >= 0) { PressCap(HitCap(p.X, p.Y)); return; }
        if (discord.Contains(p)) { OpenDiscord(); Invalidate(); return; }
        if (!cancelBtn.IsEmpty && cancelBtn.Contains(p)) { CancelBuild(true); Invalidate(); return; }
        int m = HitTab(p.X, p.Y);
        if (m >= 0)
        {
            if (m != menu) { menu = m; row = 0; scroll = 0; resetArmedPage = -1; }
            inPage = true;
            Invalidate();
            return;
        }
        int i = HitRow(p.X, p.Y);
        if (i < 0) return;
        inPage = true; row = i;
        if (Rows[i].Action != null) { Accept(); Invalidate(); return; }
        // Clicking < steps back, clicking > steps forward, clicking anywhere else on the row cycles forward (toggles Off/On).
        int dir = HitArrowDir(i, p.X);
        ChangeValue(dir != 0 ? dir : 1);
        Invalidate();
    }
}

static class Program
{
    [DllImport("user32.dll")] static extern bool SetProcessDpiAwarenessContext(IntPtr value);
    [DllImport("user32.dll")] static extern bool SetProcessDPIAware();

    static void EnableDpiAwareness()
    {
        // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 (-4) on Windows 10 1703+, fallback to system DPI aware.
        try { if (SetProcessDpiAwarenessContext(new IntPtr(-4))) return; }
        catch (EntryPointNotFoundException) { }
        catch (DllNotFoundException) { }
        try { SetProcessDPIAware(); }
        catch (EntryPointNotFoundException) { }
        catch (DllNotFoundException) { }
    }

    [STAThread]
    static void Main(string[] args)
    {
        EnableDpiAwareness();
        Application.EnableVisualStyles();
        try
        {
#if PLAY_ONLY
            if (!File.Exists(Game.Runner)) { Process.Start(Path.Combine(Game.Root, "Launcher.exe")); return; }
#else
            using (var form = new LauncherForm(args.Length > 0 && Game.IsIso(args[0]) ? args[0] : null))
            {
                Application.Run(form);
                if (form.Tag as string != "play") return;
            }
#endif
            string error = Game.Play();
            if (error != null) MessageBox.Show(error, Game.Title);
        }
        catch (Exception e) { MessageBox.Show(e.Message, Game.Title); }
    }
}
