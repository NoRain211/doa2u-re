// SPDX-License-Identifier: GPL-3.0-or-later
// Windows launcher, built twice by tools/package_test.py with the C# compiler
// every Windows ships (.NET Framework 4):
//   Launcher.exe builds the game from your Disc 2 ISO, picks resolution,
//     anti-aliasing, SMAA, sharpening, ambient occlusion, lighting, widescreen,
//     the renderer (Direct3D 11, Vulkan or Direct3D 12), VRR, the intro skip,
//     5.1 surround, the free camera and texture dumping, remembers them in
//     private\launcher.json, then plays. An ISO dropped on it, or chosen on
//     the GAME page, starts the build.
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

    public static Dictionary<string, object> LoadSettings()
    {
        try
        {
            return new JavaScriptSerializer().Deserialize<Dictionary<string, object>>(File.ReadAllText(Private("launcher.json")))
                ?? new Dictionary<string, object>();
        }
        catch (Exception) { return new Dictionary<string, object>(); }
    }

    public static void SaveSettings(Dictionary<string, object> settings)
    {
        Directory.CreateDirectory(Path.Combine(Root, "private"));
        // UTF-8 without a byte order mark keeps a non-ASCII disc path intact.
        File.WriteAllText(Private("launcher.json"), new JavaScriptSerializer().Serialize(settings), new UTF8Encoding(false));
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
                string args = string.Join(" ", candidate.Skip(1)) + " -c \"import sys; sys.exit(sys.version_info < (3, 12))\"";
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
        var start = new ProcessStartInfo(Python[0], string.Join(" ", Python.Skip(1)) + " -u \"" + Path.Combine(Root, script) + "\" " + arguments)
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

// Xbox controllers through XInput.
static class Pad
{
    [StructLayout(LayoutKind.Sequential)]
    struct State { public uint Packet; public ushort Buttons; public byte LT, RT; public short LX, LY, RX, RY; }
    [DllImport("xinput1_4.dll")] static extern int XInputGetState(int user, out State state);
    public static bool Connected()
    {
        for (int i = 0; i < 4; i++)
        {
            State s;
            if (XInputGetState(i, out s) == 0) return true;
        }
        return false;
    }
    // Buttons of every connected controller, with the left stick folded into the D-pad bits.
    public static int Buttons()
    {
        int all = 0;
        for (int i = 0; i < 4; i++)
        {
            State s;
            if (XInputGetState(i, out s) != 0) continue;
            int b = s.Buttons;
            if (s.LY > 16000) b |= 1;
            if (s.LY < -16000) b |= 2;
            if (s.LX < -16000) b |= 4;
            if (s.LX > 16000) b |= 8;
            all |= b;
        }
        return all;
    }
}

// PlayStation pads through SDL3, whose DLL the release puts beside this launcher.
static class SdlPad
{
    // SDL_INIT_GAMEPAD, and SDL_GamepadType's PS3, PS4 and PS5 values (SDL_gamepad.h).
    const uint InitGamepad = 0x2000;
    const int TypePs3 = 4, TypePs4 = 5, TypePs5 = 6;
    [DllImport("SDL3.dll", CallingConvention = CallingConvention.Cdecl)]
    [return: MarshalAs(UnmanagedType.I1)]
    static extern bool SDL_Init(uint flags);
    [DllImport("SDL3.dll", CallingConvention = CallingConvention.Cdecl)]
    static extern IntPtr SDL_GetGamepads(out int count);
    [DllImport("SDL3.dll", CallingConvention = CallingConvention.Cdecl)]
    static extern int SDL_GetGamepadTypeForID(int instanceId);
    [DllImport("SDL3.dll", CallingConvention = CallingConvention.Cdecl)]
    static extern void SDL_free(IntPtr memory);
    [DllImport("SDL3.dll", CallingConvention = CallingConvention.Cdecl)]
    static extern void SDL_UpdateGamepads();
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern IntPtr LoadLibraryEx(string path, IntPtr file, uint flags);
    // LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32: SDL3.dll and what it imports come
    // from this launcher's folder and System32, never the current directory or PATH. The imports above
    // then resolve to this module; a missing or wrong-architecture DLL just keeps the Xbox labels.
    static readonly bool Loaded = LoadLibraryEx(Path.Combine(AppDomain.CurrentDomain.BaseDirectory, "SDL3.dll"),
        IntPtr.Zero, 0x00000100 | 0x00000800) != IntPtr.Zero;
    static bool started;
    // True when any connected gamepad is a PlayStation one. A wrapper that maps it for XInput adds a virtual
    // Xbox pad beside it, so "every pad" would miss the usual setup; an Xbox pad next to an idle DualSense
    // shows PlayStation names, which is the cost.
    public static bool PlayStation()
    {
        if (!Loaded) return false;
        if (!started) started = SDL_Init(InitGamepad);
        if (!started) return false;
        SDL_UpdateGamepads(); // no event loop here, so this is what notices hotplugged pads
        int count;
        IntPtr ids = SDL_GetGamepads(out count);
        if (ids == IntPtr.Zero) return false;
        try
        {
            for (int i = 0; i < count; i++)
            {
                int type = SDL_GetGamepadTypeForID(Marshal.ReadInt32(ids, i * sizeof(int)));
                if (type == TypePs3 || type == TypePs4 || type == TypePs5) return true;
            }
            return false;
        }
        finally { SDL_free(ids); }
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
    const int GamePage = 0, AudioPage = 2, JukeboxPage = 4, UpdatePage = 5;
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
    // Horizon Bar layout on a 960x540 window: the top letterbox bar, then a panel on the left with
    // the page tabs, the chosen page's rows and its information text.
    const int W = 960, H = 540, TopH = 44, Side = 30, FadeY = 334;
    const int PanelW = 480, Inset = 20, TabY = TopH + 12, TabH = 26, ListY = TabY + TabH + 18, RowH = 36, InfoY = H - 64;

    readonly Row resolution, msaa, smaa, sharpen, ao, lighting, screen, renderer, vrr, surround, voiceSetting, intro, unlock, cpuCostumes, freeCamera, dedication, textureDump, keyboardPort, chooseGame, updateRow, checkAtStart;
    readonly Page[] pages;
    // The menu cursor picks a page, the row cursor a row on it; focus is on that row, or on the tabs when not inPage.
    int menu, row;
    bool inPage = true;
    // A notice (build progress, a refused action) replaces the information text until the next input.
    string notice;
    string gameSource;
    string lifeBarColour, lifeBarCustom, hitVoiceVolume, koReplay, fightHud, displayMode; bool hitVoices, holdFeedback, frameData, netplayStats, jukeboxToast; // chosen in the game's PC Settings; kept as saved
    readonly string savedShape; // a saved 21:9 "W:H", or null
    bool built = File.Exists(Game.Runner);
    Process build;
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
    readonly Timer padTimer = new Timer { Interval = 50 };
    int padHeld;
    DateTime padRepeat = DateTime.MaxValue;
    // The top bar's prompts show a PlayStation pad's glyphs; SDL is asked at most once a second.
    bool playstationPad;
    DateTime padTypeChecked = DateTime.MinValue;
    // The prompts' art from assets\glyphs\playstation beside the launcher, as the game and the
    // SDL launcher use it; a missing file keeps that prompt spelled out.
    readonly Image crossGlyph = Glyph("playstation_button_color_cross");
    readonly Image circleGlyph = Glyph("playstation_button_color_circle");
    readonly Image l1Glyph = Glyph("playstation_trigger_l1");
    readonly Image r1Glyph = Glyph("playstation_trigger_r1");
    Point? drag;
    RectangleF[] tabs, values;
    RectangleF discord;
    // Caption pills at the right of the top bar: minimize, fullscreen, close.
    RectangleF[] caps;
    int hoverCap = -1;
    // Fullscreen fills the screen with the fixed scene scaled up, centred on black.
    bool fullscreen;
    Rectangle restoreBounds;
    // The window snaps fullscreen at once (without the pixel copy that would
    // park the old frame in the corner) and the scene zooms into place; easing
    // the bounds themselves fights the DWM's resize throttling near full size.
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
    readonly Font menuFont = new Font("Arial", 19, FontStyle.Bold | FontStyle.Italic, GraphicsUnit.Pixel);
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
        var settings = Game.LoadSettings();
        int screenHeight = Screen.PrimaryScreen.Bounds.Height;
        resolution = new Row { Label = "Resolution", Info = "Sets the render resolution. 480p opens in a window",
            Names = Heights.Select(h => h + "p").ToArray(), Index = Nearest(Game.Int(settings, "height", screenHeight)), Default = Nearest(screenHeight) };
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
        int savedKeyboardPort = Game.Int(settings, "keyboardPort", 0);
        keyboardPort = new Row { Label = "Keyboard Player", Info = "Which player port the keyboard controls when a controller is also plugged in",
            Names = new[] { "P1", "P2", "P3", "P4" }, Default = 0,
            Index = savedKeyboardPort >= 0 && savedKeyboardPort < 4 ? savedKeyboardPort : 0 };
        gameSource = Game.Str(settings, "game_source", null);
        lifeBarColour = Game.Str(settings, "lifeBarColour", "default");
        lifeBarCustom = Game.Str(settings, "lifeBarCustom", "FFFFFF");
        hitVoices = Game.Bool(settings, "hitVoices", true);
        hitVoiceVolume = Game.Str(settings, "hitVoiceVolume", "normal");
        voiceSetting = new Row { Label = "Hit Voices", Info = "Imported DOA4 hit grunts and KO voices; offline only",
            Names = new[] { "Off", "Quiet", "Normal", "Loud" }, Default = 2,
            Index = !hitVoices ? 0 : hitVoiceVolume == "quiet" ? 1 : hitVoiceVolume == "loud" ? 3 : 2 };
        koReplay = Game.Str(settings, "koReplay", "dynamic");
        fightHud = Game.Str(settings, "fightHud", Game.Bool(settings, "comboHud", true) ? "both" : "original"); // comboHud came first
        holdFeedback = Game.Bool(settings, "holdFeedback", false);
        displayMode = Game.Str(settings, "displayMode", "borderless"); // the game's PC SETTINGS row
        frameData = Game.Bool(settings, "frameData", false); // the game's PC SETTINGS row, kept as saved
        netplayStats = Game.Bool(settings, "netplayStats", false); // a rollback fight's corner readout, off by default
        jukeboxToast = Game.Bool(settings, "jukeboxToast", true); // the game's PC SETTINGS row, kept as saved
        chooseGame = new Row { Label = "Disc 2 ISO", Info = SourceName(), Action = "game" };
        updateRow = new Row { Label = "Update", Info = UpdateStatus(), Action = "update" };
        checkAtStart = Choice("Check At Start", "Looks for a newer release when the launcher opens", new[] { "Off", "On" }, Game.Bool(settings, "checkUpdates", true), 1);
        var buildRow = new Row { Label = "Build", Info = "Lifts and compiles the game from your ISO; takes about 10 minutes", Action = "build" };
        importRow = new Row { Label = "Import Disc", Info = "Choose or drop your Dead or Alive 3, 4 or Xtreme Beach Volleyball ISO to add its music; DOA4 adds the hit voices too", Action = "import" };
        pages = new[] {
            new Page { Name = "GAME", Info = BuildStatus(), Rows = new[] { new Row { Label = "Start Game", Info = "Saves these settings and starts the game", Action = "play" }, chooseGame, buildRow } },
            new Page { Name = "VIDEO", Info = "Sets resolution, anti-aliasing, sharpening, ambient occlusion, lighting, screen shape, renderer, VRR and the intro movies", Rows = PageRows(resolution, msaa, smaa, sharpen, ao, lighting, screen, renderer, vrr, intro) },
            new Page { Name = "AUDIO", Info = "Choose the output, import DOA4 hit voices from your ISO, or edit your clips",
                Rows = PageRows(surround, voiceSetting,
                    new Row { Label = "Import DOA4 Voices", Info = "Choose your Dead or Alive 4 ISO; your existing clip selections are kept", Action = "voices" },
                    new Row { Label = "Edit Voices", Info = "Pick each fighter's hit and KO clips and tune how often they play", Action = "voice-editor" }) },
            new Page { Name = "GAMEPLAY", Info = "Chooses the unlocks, CPU costumes, free camera, dedication card, texture dumping and keyboard controls",
                Rows = PageRows(unlock, cpuCostumes, freeCamera, dedication, textureDump, keyboardPort,
                    new Row { Label = "Key Bindings", Info = "View and change the keyboard keys bound to each controller button", Action = "key-bindings" }) },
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
        ClientSize = new Size(W, H);
        DoubleBuffered = true;
        AllowDrop = true;
        DrawBackground();
        timer.Tick += delegate { BuildTick(); };
        padTimer.Tick += delegate { PadTick(); };
        animTimer.Tick += delegate { AnimTick(); };
        // Buttons already down at start (the press that opened the launcher) wait for a release.
        try { padHeld = Pad.Buttons(); padTimer.Start(); } catch (DllNotFoundException) { }
        if (disc != null) UseDisc(disc);
    }

    static Row[] PageRows(params Row[] rows)
    {
        return rows.Concat(new[] { new Row { Label = "Defaults", Info = "Restores the defaults on this page", Action = "default" } }).ToArray();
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
        if (build != null && !quiet) { notice = "Wait for the build to finish"; return; }
        if (!Updater.Available) { notice = UpdateStatus(); return; }
        bool install = pending != null;
        if (!quiet) notice = install ? "Downloading " + pending : "Checking for updates";
        updating = true;
        installing = install;
        new System.Threading.Thread(delegate ()
        {
            string version = null, error = null;
            try { version = Updater.Run(install ? "install" : "check"); }
            catch (Exception e) { error = e.Message; }
            if (IsHandleCreated) BeginInvoke(new Action(() => FinishUpdate(install, version, quiet ? null : error, quiet)));
        }) { IsBackground = true }.Start();
    }

    void FinishUpdate(bool installed, string version, string error, bool quiet)
    {
        updating = installing = false;
        // An install prints nothing when the release it found is no longer newer.
        if (error == null) pending = installed ? null : version;
        updateRow.Info = pages[UpdatePage].Info = UpdateStatus();
        if (error == null && installed && version != null)
        {
            MessageBox.Show("Updated to " + version + ". The launcher restarts; the game builds again when it starts, which takes a few minutes.", Game.Title);
            Process.Start(Path.Combine(Game.Root, "Launcher.exe"));
            Close();
            return;
        }
        if (error != null) notice = error;
        else if (!quiet) notice = pending != null ? UpdateStatus() : "You have the latest version";
        Invalidate();
    }

    public Dictionary<string, object> Settings()
    {
        return new Dictionary<string, object> {
            { "height", Heights[resolution.Index] }, { "msaa", Samples[msaa.Index] }, { "smaa", smaa.Index == 1 },
            { "sharpen", Sharpens[sharpen.Index] },
            { "ambientOcclusion", ao.Index == 1 }, { "lighting", lighting.Index == 1 ? "per-pixel" : "original" },
            { "widescreen", screen.Index != 0 }, { "screen", screen.Index == 3 ? Game.UltrawideShape() : Screens[screen.Index] },
            { "vulkan", renderer.Index != 0 }, { "d3d12", renderer.Index == 2 }, { "vrr", vrr.Index == 1 }, { "skipIntro", intro.Index == 1 }, { "surround", surround.Index == 1 }, { "unlockAll", unlock.Index == 0 },
            { "freeCamera", freeCamera.Index == 1 }, { "randomCpuCostumes", cpuCostumes.Index == 1 }, { "dedicationCard", dedication.Index == 0 }, { "textureDump", Dumps[textureDump.Index] },
            { "checkUpdates", checkAtStart.Index == 1 }, { "game_source", gameSource },
            { "lifeBarColour", lifeBarColour }, { "lifeBarCustom", lifeBarCustom }, { "hitVoices", voiceSetting.Index != 0 },
            { "hitVoiceVolume", voiceSetting.Index == 1 ? "quiet" : voiceSetting.Index == 3 ? "loud" : "normal" }, { "koReplay", koReplay }, { "fightHud", fightHud },
            { "holdFeedback", holdFeedback },
            { "displayMode", displayMode }, { "frameData", frameData },
            { "netplayStats", netplayStats }, { "jukeboxToast", jukeboxToast },
            { "keyboardPort", keyboardPort.Index } };
    }

    static Color Rgb(int r, int g, int b, int a = 255) { return Color.FromArgb(a, r, g, b); }
    string Verb(string action)
    {
        return action == "build" ? "BUILD" : action == "default" ? "RESET" : action == "play" ? "START"
            : action == "update" ? (pending != null ? "INSTALL" : "CHECK")
            : action == "names" || action == "voice-editor" || action == "key-bindings" ? "EDIT" : "CHOOSE";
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
            bg.FillRectangle(new SolidBrush(Rgb(13, 10, 9)), 0, 0, W, TopH);
            var fade = new LinearGradientBrush(new Rectangle(0, FadeY - 1, W, H - FadeY + 2), Color.Black, Color.Black, 90f);
            fade.InterpolationColors = new ColorBlend { Colors = new[] { Rgb(13, 10, 9, 0), Rgb(13, 10, 9, 230), Rgb(13, 10, 9) }, Positions = new[] { 0f, .26f, 1f } };
            bg.FillRectangle(fade, 0, FadeY, W, H - FadeY);
            bg.FillRectangle(new SolidBrush(Rgb(13, 10, 9, 200)), 0, TopH, PanelW, H - TopH);
        }
    }

    // Brushed silver, as on the title logo.
    static Brush Chrome(float y, float h)
    {
        var brush = new LinearGradientBrush(new RectangleF(0, y, 10, h), Color.White, Color.Gray, 90f);
        brush.InterpolationColors = new ColorBlend {
            Colors = new[] { Rgb(251, 251, 249), Rgb(212, 215, 216), Rgb(138, 143, 146), Rgb(201, 204, 204), Rgb(240, 240, 238) },
            Positions = new[] { 0f, .38f, .52f, .7f, 1f } };
        return brush;
    }

    static void Shadowed(Graphics g, string text, Font font, Brush brush, RectangleF rect, StringFormat format, int d)
    {
        g.DrawString(text, font, new SolidBrush(Rgb(30, 22, 18, 220)), new RectangleF(rect.X + d, rect.Y + d, rect.Width, rect.Height), format);
        g.DrawString(text, font, brush, rect, format);
    }

    // A triangle pointing along dx, dy from its base centred on x, y.
    static void Arrow(Graphics g, float x, float y, int dx, int dy, Color color)
    {
        g.FillPolygon(new SolidBrush(color), new[] { new PointF(x + 7 * dx, y + 7 * dy), new PointF(x - 5 * dy, y - 5 * dx), new PointF(x + 5 * dy, y + 5 * dx) });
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
        path.Transform(new Matrix(size / 24, 0, 0, size / 24, x, y));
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
        g.FillRectangle(new SolidBrush(Rgb(88, 101, 242)), rect);
        g.FillPath(Brushes.White, DiscordLogo(rect.X + pad, cy - logo / 2, logo));
        float x = rect.X + pad + logo + gap, y = cy - badgeFont.GetHeight(g) / 2;
        for (int i = 0; i < label.Length; i++) { g.DrawString(label[i].ToString(), badgeFont, Brushes.White, x, y, typographic); x += advance[i]; }
        return rect;
    }

    void OpenDiscord()
    {
        try { Process.Start(DiscordUrl); }
        catch (Win32Exception) { notice = "No browser opened; visit " + DiscordUrl; }
    }

    // A launcher without SDL3.dll, or an SDL3 old enough to lack these calls, keeps the Xbox names. So does a
    // PlayStation pad with no XInput wrapper (Steam Input, DS4Windows): the launcher reads only XInput, so
    // its buttons would not answer the prompts.
    bool PlayStationPad()
    {
        if (DateTime.UtcNow - padTypeChecked < TimeSpan.FromSeconds(1)) return playstationPad;
        padTypeChecked = DateTime.UtcNow;
        try { playstationPad = SdlPad.PlayStation() && Pad.Connected(); }
        catch (DllNotFoundException) { playstationPad = false; }
        catch (EntryPointNotFoundException) { playstationPad = false; }
        return playstationPad;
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
        if (fullscreen)
        {
            g.TranslateTransform((ClientSize.Width - W * sceneScale) / 2f, (ClientSize.Height - H * sceneScale) / 2f);
            g.ScaleTransform(sceneScale, sceneScale);
        }
        g.DrawImage(background, 0, 0);
        Color sand = Rgb(241, 197, 143), dark = Rgb(42, 29, 21), muted = Rgb(191, 178, 165);

        // Top letterbox bar: title and build state on the left; button prompts, the Discord badge and the caption pills on the right.
        // A pending update takes the title's place; the prompts leave no room for both.
        g.DrawString((pending != null ? "" : "DEAD OR ALIVE 2 ULTIMATE  \u00B7  ") + (built ? "READY TO PLAY" : "NOT BUILT YET") + (pending != null ? "  \u00B7  UPDATE AVAILABLE" : ""),
            smallFont, new SolidBrush(muted), new RectangleF(Side, 0, 500, TopH), near);
        caps = new RectangleF[3];
        float cx = W - Side;
        for (int c = 2; c >= 0; c--)
        {
            cx -= 22;
            if (c < 2) cx -= 6; // a gap between the pills
            caps[c] = new RectangleF(cx, TopH / 2 - 10, 22, 20);
            g.FillPath(new SolidBrush(hoverCap == c ? sand : Rgb(242, 227, 207)), Pill(cx, TopH / 2 - 10, 22, 20));
            var pen = new Pen(dark, 2f) { StartCap = LineCap.Round, EndCap = LineCap.Round };
            float px = cx + 11, py = TopH / 2f;
            if (c == 0) g.DrawLine(pen, px - 4, py + 4, px + 4, py + 4);
            else if (c == 2) { g.DrawLine(pen, px - 4, py - 3, px + 4, py + 3); g.DrawLine(pen, px - 4, py + 3, px + 4, py - 3); }
            else
            {
                g.DrawLines(pen, new[] { new PointF(px - 5, py - 2), new PointF(px - 5, py - 5), new PointF(px - 2, py - 5) });
                g.DrawLines(pen, new[] { new PointF(px + 2, py - 5), new PointF(px + 5, py - 5), new PointF(px + 5, py - 2) });
                g.DrawLines(pen, new[] { new PointF(px - 5, py + 2), new PointF(px - 5, py + 5), new PointF(px - 2, py + 5) });
                g.DrawLines(pen, new[] { new PointF(px + 2, py + 5), new PointF(px + 5, py + 5), new PointF(px + 5, py + 2) });
            }
        }
        discord = DrawDiscordBadge(g, cx - 12, TopH / 2f);
        float x = discord.X - 16;
        // A PlayStation pad shows Cross, Circle and L1/R1 art; without the files the names stay.
        bool ps = PlayStationPad();
        bool shoulders = ps && l1Glyph != null && r1Glyph != null;
        string[] labels = { "BACK", "SELECT", "CHANGE", "PAGE" };
        string[] names = { ps ? "CIRCLE" : "B", ps ? "CROSS" : "A", "", ps ? "L1/R1" : "LB/RB" };
        Image[] firstGlyphs = { ps ? circleGlyph : null, ps ? crossGlyph : null, null, shoulders ? l1Glyph : null };
        Image[] secondGlyphs = { null, null, null, shoulders ? r1Glyph : null };
        for (int i = 0; i < labels.Length; i++)
        {
            float textW = g.MeasureString(labels[i], smallFont).Width;
            x -= textW;
            g.DrawString(labels[i], smallFont, new SolidBrush(muted), new RectangleF(x, 0, textW + 4, TopH), near);
            x -= 6;
            if (names[i] == "")
            {
                x -= 26;
                g.FillPath(new SolidBrush(Rgb(242, 227, 207)), Pill(x, TopH / 2 - 10, 26, 20));
                Arrow(g, x + 11, TopH / 2, -1, 0, dark);
                Arrow(g, x + 15, TopH / 2, 1, 0, dark);
            }
            else if (firstGlyphs[i] != null)
            {
                float w = secondGlyphs[i] == null ? 26 : 44;
                x -= w;
                g.FillPath(new SolidBrush(Rgb(242, 227, 207)), Pill(x, TopH / 2 - 10, w, 20));
                g.DrawImage(firstGlyphs[i], x + 5, TopH / 2 - 8, 16, 16);
                if (secondGlyphs[i] != null) g.DrawImage(secondGlyphs[i], x + 23, TopH / 2 - 8, 16, 16);
            }
            else
            {
                float w = names[i].Length > 1 ? g.MeasureString(names[i], smallFont).Width + 8 : 20;
                x -= w;
                g.FillPath(new SolidBrush(Rgb(242, 227, 207)), Pill(x, TopH / 2 - 10, w, 20));
                g.DrawString(names[i], smallFont, new SolidBrush(dark), new RectangleF(x, TopH / 2 - 10, w, 20), center);
            }
            x -= 16;
        }

        // Logo in the sky right of the moon, sized to stay clear of it.
        float right = W - 44, two = g.MeasureString("2", bigFont).Width;
        Shadowed(g, "2", bigFont, Chrome(60, 72), new RectangleF(0, 60, right, 74), far, 3);
        Shadowed(g, "DEAD OR ALIVE", logoFont, Chrome(78, 44), new RectangleF(0, 78, right - two + 4, 46), far, 3);
        Shadowed(g, "ULTIMATE", ultimateFont, Chrome(124, 30), new RectangleF(0, 124, right - 4, 30), far, 2);

        // The left panel: page tabs spread across it, the current one underlined in sunset gold and lit while focused.
        var divider = new Pen(Rgb(255, 255, 255, 36));
        tabs = new RectangleF[pages.Length];
        Font tabSize = tabFont;
        float[] widths = new float[pages.Length];
        float total = 0, room = PanelW - 2 * Inset;
        // A smaller size keeps at least 12 pixels between them when they would not fit.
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
            tabs[m] = new RectangleF(tx, TabY, w, TabH);
            if (m == menu && !inPage) g.FillRectangle(new SolidBrush(Rgb(232, 191, 138, 70)), tx - 6, TabY, w + 12, TabH + 3);
            g.DrawString(pages[m].Name, tabSize, new SolidBrush(m == menu ? (inPage ? Rgb(255, 243, 228) : Color.White) : Rgb(169, 156, 144)), tabs[m], near);
            if (m == menu) g.FillRectangle(new LinearGradientBrush(new RectangleF(tx - 1, 0, w + 2, 1), Rgb(247, 220, 181), Rgb(201, 138, 85), 0f), tx, TabY + TabH, w, 3);
            tx += w + gap;
        }
        if (tabSize != tabFont) tabSize.Dispose();
        g.DrawLine(divider, Inset, ListY - 9, PanelW - Inset, ListY - 9);

        // The page's rows: label on the left, the value as < VALUE > or the action's verb in a pill on the right.
        Page page = pages[menu];
        Row[] rows = page.Rows;
        values = new RectangleF[rows.Length];
        const float valueRight = PanelW - Inset - 12;
        for (int i = 0; i < rows.Length; i++)
        {
            Row r = rows[i];
            float y = ListY + i * RowH, cy = y + RowH / 2f;
            bool selected = inPage && i == row;
            if (selected) g.FillRectangle(new SolidBrush(Rgb(232, 191, 138, 45)), Inset, y, PanelW - 2 * Inset, RowH);
            g.DrawString(r.Label.ToUpperInvariant(), itemFont, new SolidBrush(selected ? Color.White : Rgb(198, 182, 166)), new RectangleF(Inset + 12, y, PanelW - 2 * Inset - 24, RowH), near);
            if (r.Names == null)
            {
                string verb = Verb(r.Action);
                float pw = g.MeasureString(verb, smallFont).Width + 18;
                var pill = new RectangleF(valueRight - pw, cy - 11, pw, 22);
                g.FillPath(new SolidBrush(selected ? sand : Rgb(241, 197, 143, 40)), Pill(pill.X, pill.Y, pill.Width, pill.Height));
                g.DrawString(verb, smallFont, new SolidBrush(selected ? dark : sand), pill, center);
                continue;
            }
            string value = r.Names[r.Index].ToUpperInvariant();
            float textRight = valueRight - 13, textLeft = textRight - g.MeasureString(value, menuFont).Width;
            Color arrow = selected ? sand : Rgb(241, 197, 143, 130);
            if (r.Index > 0) Arrow(g, textLeft - 6, cy, -1, 0, arrow);
            if (r.Index < r.Names.Length - 1) Arrow(g, valueRight - 7, cy, 1, 0, arrow);
            g.DrawString(value, menuFont, new SolidBrush(selected ? Color.White : Rgb(232, 222, 212)), new RectangleF(textLeft, y, textRight - textLeft, RowH), near);
            values[i] = new RectangleF(textLeft - 17, y, valueRight - textLeft + 17, RowH);
        }

        // The focused row's information, the page's while the tabs have focus, or a notice: two lines at most.
        string info = notice ?? (inPage ? rows[row].Info : page.Info);
        g.DrawLine(divider, Inset, InfoY - 10, PanelW - Inset, InfoY - 10);
        g.DrawString(info, infoFont, new SolidBrush(Rgb(216, 202, 188)), new RectangleF(Inset, InfoY, PanelW - 2 * Inset, 2 * infoFont.GetHeight(g) + 2), wrap);
    }

    void StartBuild()
    {
        if (build != null) return;
        if (installing) { notice = "Wait for the update to finish"; return; }
        if (!Game.IsIso(gameSource)) { notice = "Choose your Disc 2 ISO first"; return; }
        if (Game.Python == null) { MessageBox.Show(Game.PythonMessage, Game.Title); return; }
        Game.SaveSettings(Settings());
        lock (buildLines) buildLines.Clear();
        buildStart = DateTime.Now;
        build = Game.StartPython(@"tools\build_game.py", "\"" + gameSource + "\"", line => { lock (buildLines) buildLines.Add(line); });
        task = "build";
        notice = "Starting the build";
        timer.Start();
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
        if (installing) { notice = "Wait for the update to finish"; return; }
        if (Game.Python == null) { MessageBox.Show(Game.PythonMessage, Game.Title); return; }
        // Set only once an import really starts, so a refused one cannot chain voices later.
        if (!voices) voicesNext = thenVoices ? iso : null;
        lock (buildLines) buildLines.Clear();
        buildStart = DateTime.Now;
        build = Game.StartPython(voices ? @"tools\import_doa4_voices.py" : @"tools\import_soundtrack.py",
            "\"" + iso + "\"", line => { lock (buildLines) buildLines.Add(line); });
        task = voices ? "voices" : "import";
        menu = voices ? AudioPage : JukeboxPage; inPage = true; row = voices ? 2 : 0;
        notice = voices ? "Importing DOA4 hit voices" : "Importing the soundtrack";
        timer.Start();
    }

    // doa2u, doa3, doa4, doaxbv or unknown, from the disc's files.
    static string DetectDisc(string iso)
    {
        if (Game.Python == null) return "unknown";
        var lines = new List<string>();
        using (Process detect = Game.StartPython(@"tools\import_soundtrack.py", "--detect \"" + iso + "\"", line => { lock (lines) lines.Add(line); }))
        {
            if (!detect.WaitForExit(60000))
            {
                try { detect.Kill(); detect.WaitForExit(); } catch (InvalidOperationException) { }
                return "unknown";
            }
            detect.WaitForExit(); // Wait for both asynchronous output readers to finish.
            if (detect.ExitCode != 0) return "unknown";
        }
        lock (lines) return lines.LastOrDefault() ?? "unknown";
    }

    void DetectDiscAsync(string path, Action<string> complete)
    {
        if (detecting || build != null || installing) { notice = "Wait for the current task to finish"; Invalidate(); return; }
        detecting = true;
        notice = "Checking the disc...";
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
                if (build == null && !installing) complete(game);
                Invalidate();
            }); } catch (InvalidOperationException) { }
        });
    }

    void BuildTick()
    {
        string last;
        lock (buildLines) last = buildLines.LastOrDefault();
        notice = (task != "build" ? "Importing " : "Building ") + (DateTime.Now - buildStart).ToString(@"mm\:ss") + (last != null ? "  \u00B7  " + last.Trim() : "");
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
                try { Game.SaveSettings(Settings()); } catch (IOException) { } catch (UnauthorizedAccessException) { }
            }
            if (code == 0) { notice = voices ? "Voices imported. Choose Edit Voices to customize your clips" : "Imported. Open JUKEBOX in the game's main menu"; return; }
            notice = voices ? @"Voice import failed; see private\voice-import.log" : @"Import failed; see private\import.log";
            MessageBox.Show("The import failed:\n\n" + string.Join("\n", lines.Skip(Math.Max(0, lines.Length - 8))) + "\n\nFull output: " + Game.RedactPrivate(importLog), Game.Title);
            return;
        }
        try { File.WriteAllLines(buildLog, lines); } catch (IOException) { }
        built = File.Exists(Game.Runner);
        pages[GamePage].Info = BuildStatus();
        if (code == 0) { notice = "Build complete. Choose Start Game to play"; menu = GamePage; inPage = true; row = 0; return; }
        notice = @"Build failed; see private\build.log";
        MessageBox.Show("The build failed:\n\n" + string.Join("\n", lines.Skip(Math.Max(0, lines.Length - 8))) + "\n\nFull output: " + Game.RedactPrivate(buildLog), Game.Title);
    }

    protected override void OnFormClosing(FormClosingEventArgs e)
    {
        base.OnFormClosing(e);
        if (installing) { notice = "Wait for the update to finish"; e.Cancel = true; Invalidate(); return; }
        if (build != null && !build.HasExited)
        {
            if (MessageBox.Show(task == "build" ? "Stop the build?" : "Stop the import?", Game.Title, MessageBoxButtons.YesNo) != DialogResult.Yes) { e.Cancel = true; return; }
            timer.Stop();
            using (var kill = Process.Start(new ProcessStartInfo("taskkill", "/T /F /PID " + build.Id) { UseShellExecute = false, CreateNoWindow = true }))
                kill.WaitForExit();
        }
        // Settings hold after a plain exit too, so DOA2U.exe plays with them. An exit keeps
        // the saved 21:9 shape; play sizes it to the current screen.
        var kept = Settings();
        if (screen.Index == 3 && savedShape != null) kept["screen"] = savedShape;
        try { Game.SaveSettings(kept); } catch (IOException) { } catch (UnauthorizedAccessException) { }
    }

    static int Clamp(int value, int max) { return Math.Min(Math.Max(value, 0), max); }
    Row[] Rows { get { return pages[menu].Rows; } }

    // Keeps the focus where it is; a focused row moves to the new page's first.
    void SwitchPage(int delta)
    {
        int m = Clamp(menu + delta, pages.Length - 1);
        if (m != menu) { menu = m; row = 0; }
    }

    void ChangeValue(int delta)
    {
        if (!inPage) return;
        Row r = Rows[row];
        if (r.Names != null) r.Index = Clamp(r.Index + delta, r.Names.Length - 1);
    }

    // Start Game, and the pad's START from any page.
    void PlayGame()
    {
        if (installing) notice = "Wait for the update to finish";
        else if (build != null) notice = "Wait for the build to finish";
        else if (!built) { menu = GamePage; inPage = true; row = Game.IsIso(gameSource) ? 2 : 1; notice = "Build the game first"; }
        else { Tag = "play"; Close(); }
    }

    void Accept()
    {
        Page page = pages[menu];
        if (!inPage) { inPage = true; row = 0; }
        else
        {
            Row r = page.Rows[row];
            if (r.Action == "default") { foreach (Row each in page.Rows) if (each.Names != null) each.Index = each.Default; }
            else if (r.Action == "play") PlayGame();
            else if (r.Action == "game")
            {
                if (build != null) { notice = "Wait for the " + (task != "build" ? "import" : "build") + " to finish"; return; }
                using (var dialog = new OpenFileDialog { Title = "Dead or Alive Ultimate Disc 2 ISO", Filter = "Xbox ISO|*.iso;*.xiso|All files|*.*" })
                    if (dialog.ShowDialog() == DialogResult.OK) UseDisc(dialog.FileName);
            }
            else if (r.Action == "build") StartBuild();
            else if (r.Action == "import")
            {
                using (var dialog = new OpenFileDialog { Title = "Dead or Alive 3, Dead or Alive 4 or Xtreme Beach Volleyball ISO", Filter = "Xbox or Xbox 360 ISO|*.iso;*.xiso|All files|*.*" })
                    if (dialog.ShowDialog() == DialogResult.OK) ImportDisc(dialog.FileName);
            }
            else if (r.Action == "voices")
            {
                using (var dialog = new OpenFileDialog { Title = "Import voices from your Dead or Alive 4 ISO", Filter = "Xbox 360 ISO|*.iso;*.xiso|All files|*.*" })
                    if (dialog.ShowDialog() == DialogResult.OK) StartImport(dialog.FileName, true);
            }
            else if (r.Action == "voice-editor")
            {
                if (build != null) { notice = "Wait for the current build or import to finish"; return; }
                string editor = Path.Combine(Game.Root, "VoiceEditor.exe");
                if (!File.Exists(editor)) { notice = "Build the game to get the Voice Editor"; return; }
                try { Process.Start(editor); }
                catch (Exception error) { notice = "Could not open Voice Editor: " + error.Message; }
            }
            else if (r.Action == "key-bindings")
            {
                using (var dialog = new KeyBindingsDialog())
                    dialog.ShowDialog(this);
            }
            else if (r.Action == "update") Update(false);
            else if (r.Action == "names")
            {
                string folder = Game.Jukebox(), editor = Path.Combine(Game.Root, "JukeboxEditor.exe");
                Directory.CreateDirectory(folder);
                try
                {
                    if (File.Exists(editor)) Process.Start(editor);
                    else { Process.Start("explorer.exe", "\"" + folder + "\""); notice = "Build the game to get the Jukebox Editor; names.txt in each folder names its tracks"; }
                }
                catch (Exception) { notice = "Open " + folder + " to rename tracks"; }
            }
        }
        Invalidate();
    }

    void Back()
    {
        if (inPage) inPage = false;
        else Close();
    }

    // Up and Down move between the tabs and the rows, Left and Right change a value or the page.
    void Press(Keys key)
    {
        if (build == null) notice = null;
        switch (key)
        {
            case Keys.Left: case Keys.Right:
                if (inPage) ChangeValue(key == Keys.Left ? -1 : 1); else SwitchPage(key == Keys.Left ? -1 : 1);
                break;
            case Keys.Q: case Keys.PageUp: SwitchPage(-1); break;
            case Keys.E: case Keys.PageDown: SwitchPage(1); break;
            case Keys.Up: if (inPage) { if (row == 0) inPage = false; else row--; } break;
            case Keys.Down: if (!inPage) { inPage = true; row = 0; } else row = Clamp(row + 1, Rows.Length - 1); break;
            case Keys.Return: Accept(); break;
            case Keys.Play: PlayGame(); break; // the pad's START only
            case Keys.Escape: case Keys.Back: Back(); break;
        }
        Invalidate();
    }

    // A form without controls would otherwise spend the arrow keys on focus moves.
    protected override bool ProcessDialogKey(Keys keyData) { return false; }
    protected override void OnKeyDown(KeyEventArgs e) { base.OnKeyDown(e); if (e.KeyCode != Keys.Play) Press(e.KeyCode); }

    // A dropped or chosen ISO becomes the game disc and starts the build.
    void UseDisc(string path)
    {
        if (build != null) { notice = "Wait for the build to finish"; return; }
        gameSource = path;
        chooseGame.Info = SourceName();
        menu = GamePage; inPage = true; row = 2;
        StartBuild();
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
        DetectDiscAsync(path, delegate(string game)
        {
            if (game == "doa3" || game == "doa4" || game == "doaxbv") ImportDisc(path, game);
            // Unknown (no Python, or detection failed) keeps the old behaviour: build it.
            else UseDisc(path);
        });
        Activate();
        Invalidate();
    }

    // D-pad or left stick, A, START plays, B or BACK, LB and RB switch pages. Directions repeat while held.
    static readonly int[] PadBits = { 0x1, 0x2, 0x4, 0x8, 0x1000, 0x10, 0x2000, 0x20, 0x100, 0x200 };
    static readonly Keys[] PadKeys = { Keys.Up, Keys.Down, Keys.Left, Keys.Right, Keys.Return, Keys.Play, Keys.Escape, Keys.Escape, Keys.PageUp, Keys.PageDown };
    void PadTick()
    {
        // Only while the launcher has focus, so a controller used elsewhere during a build is ignored.
        if (ActiveForm != this) return;
        bool playstation = playstationPad;
        if (PlayStationPad() != playstation) Invalidate(); // a hotplugged pad changes the prompt labels
        int buttons = Pad.Buttons();
        DateTime now = DateTime.Now;
        int held = padHeld;
        padHeld = buttons;
        for (int i = 0; i < PadBits.Length; i++)
        {
            int bit = PadBits[i];
            if ((buttons & bit) == 0) continue;
            bool pressed = (held & bit) == 0;
            if (!pressed && (bit > 0x8 || now < padRepeat)) continue;
            padRepeat = now.AddMilliseconds(pressed ? 400 : 120);
            Press(PadKeys[i]);
            return;
        }
    }

    // The window keeps its fixed 960x540 scene; fullscreen scales it, so map a
    // mouse point back into the scene before any hit test.
    PointF LayoutPoint(Point p)
    {
        if (!fullscreen) return new PointF(p.X, p.Y);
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
        // While animating, the window shape belongs to the animation.
        if (c == 0 && animTimer.Enabled) return;
        if (c == 0) WindowState = FormWindowState.Minimized;
        else if (c == 1) ToggleFullscreen();
        else Close();
    }

    // A borderless window covering the whole monitor is fullscreen, taskbar included.
    // The bounds snap there without copying pixels, and the scene zooms in.
    void ToggleFullscreen()
    {
        if (animTimer.Enabled) return;
        if (!fullscreen)
        {
            fullscreen = true;
            restoreBounds = Bounds;
            Rectangle target = Screen.FromControl(this).Bounds;
            StartZoom(1, Math.Min(target.Width / (float)W, target.Height / (float)H), true);
            MoveWindowNoCopy(target);
        }
        // Stays fullscreen (scaled hit tests, no drag) until AnimTick snaps the window back.
        else StartZoom(sceneScale, 1, false);
    }

    void StartZoom(float from, float to, bool enter)
    {
        // GDI+ re-rasterizes text and paths at every new scale (over 200ms a frame
        // near full size), so the zoom draws one 1x snapshot of the scene, scaled.
        bool full = fullscreen;
        fullscreen = false;
        using (Graphics g = Graphics.FromImage(animFrame)) OnPaint(new PaintEventArgs(g, new Rectangle(0, 0, W, H)));
        fullscreen = full;
        animFrom = from; animTo = to; animMax = enter; animStart = DateTime.Now;
        animTimer.Start();
    }

    void AnimTick()
    {
        float t = (float)(DateTime.Now - animStart).TotalMilliseconds / AnimMs;
        if (t >= 1)
        {
            animTimer.Stop();
            sceneScale = animTo;
            // Leaving fullscreen ends by snapping the window back where it was.
            if (!animMax) { fullscreen = false; MoveWindowNoCopy(restoreBounds); }
        }
        else sceneScale = animFrom + (animTo - animFrom) * (t * t * (3 - 2 * t));
        Invalidate();
    }

    int HitTab(int x, int y)
    {
        if (tabs == null) return -1;
        for (int m = 0; m < tabs.Length; m++) if (tabs[m].Contains(x, y)) return m;
        return -1;
    }
    int HitRow(int x, int y)
    {
        if (y < ListY || x < Inset || x >= PanelW - Inset) return -1;
        int i = (y - ListY) / RowH;
        return i < Rows.Length ? i : -1;
    }

    protected override void OnMouseMove(MouseEventArgs e)
    {
        // Borderless, so a drag on the top bar moves the window; not while fullscreen.
        if (drag.HasValue && !fullscreen) { Location = new Point(Left + e.X - drag.Value.X, Top + e.Y - drag.Value.Y); return; }
        PointF p = LayoutPoint(e.Location);
        Cursor = discord.Contains(p) ? Cursors.Hand : Cursors.Default;
        int cap = HitCap(p.X, p.Y);
        if (cap != hoverCap) { hoverCap = cap; Invalidate(); }
        int m = HitTab((int)p.X, (int)p.Y), i = HitRow((int)p.X, (int)p.Y);
        if (m >= 0 && (inPage || m != menu)) { menu = m; inPage = false; Invalidate(); }
        if (i >= 0 && (!inPage || i != row)) { inPage = true; row = i; Invalidate(); }
    }
    protected override void OnMouseDown(MouseEventArgs e)
    {
        if (fullscreen) return;
        if (e.Y < TopH && !discord.Contains(e.Location) && HitCap(e.X, e.Y) < 0) drag = e.Location;
    }
    protected override void OnMouseUp(MouseEventArgs e) { drag = null; }
    protected override void OnMouseLeave(EventArgs e)
    {
        base.OnMouseLeave(e);
        if (hoverCap >= 0) { hoverCap = -1; Invalidate(); }
    }
    protected override void OnResize(EventArgs e) { base.OnResize(e); if (fullscreen) Invalidate(); }

    protected override void OnMouseClick(MouseEventArgs e)
    {
        if (build == null) notice = null;
        PointF p = LayoutPoint(e.Location);
        int x = (int)p.X, y = (int)p.Y, m = HitTab(x, y), i = HitRow(x, y);
        if (e.Button == MouseButtons.Left && HitCap(p.X, p.Y) >= 0) { PressCap(HitCap(p.X, p.Y)); return; }
        if (e.Button == MouseButtons.Left && discord.Contains(p)) { OpenDiscord(); Invalidate(); return; }
        if (e.Button == MouseButtons.Right) { Back(); Invalidate(); return; }
        if (m >= 0) { menu = m; inPage = false; Invalidate(); return; }
        if (i < 0) return;
        inPage = true; row = i;
        if (Rows[i].Action != null) { Accept(); Invalidate(); return; }
        // The value's left half steps back, its right half forward.
        RectangleF value = values != null && i < values.Length ? values[i] : RectangleF.Empty;
        if (value.Contains(x, y)) ChangeValue(x < value.X + value.Width / 2 ? -1 : 1);
        Invalidate();
    }
}

class KeyBindingsDialog : Form
{
    struct BindingSpec
    {
        public string JsonKey, Label, DefaultKey;
        public BindingSpec(string jsonKey, string label, string defaultKey)
        {
            JsonKey = jsonKey; Label = label; DefaultKey = defaultKey;
        }
    }

    static readonly BindingSpec[] Specs = new[] {
        new BindingSpec("a", "A", "Z"),
        new BindingSpec("b", "B", "X"),
        new BindingSpec("x", "X", "A"),
        new BindingSpec("y", "Y", "S"),
        new BindingSpec("white", "White", "Q"),
        new BindingSpec("black", "Black", "W"),
        new BindingSpec("ltrig", "L Trigger", "E"),
        new BindingSpec("rtrig", "R Trigger", "R"),
        new BindingSpec("up", "D-Pad Up", "Up"),
        new BindingSpec("down", "D-Pad Down", "Down"),
        new BindingSpec("left", "D-Pad Left", "Left"),
        new BindingSpec("right", "D-Pad Right", "Right"),
        new BindingSpec("start", "Start", "Enter"),
        new BindingSpec("back", "Back", "Backspace"),
    };

    readonly string[] bound = new string[Specs.Length];
    readonly Button[] buttons = new Button[Specs.Length];
    readonly Label hint;
    int listening = -1;

    public KeyBindingsDialog()
    {
        Text = "Key Bindings";
        FormBorderStyle = FormBorderStyle.FixedDialog;
        MaximizeBox = false;
        MinimizeBox = false;
        StartPosition = FormStartPosition.CenterParent;
        KeyPreview = true;
        BackColor = Color.FromArgb(24, 20, 18);
        ForeColor = Color.FromArgb(240, 232, 224);
        ClientSize = new Size(460, 344);

        LoadBindings();

        var labelFont = new Font("Arial", 10, FontStyle.Bold);
        var keyFont = new Font("Arial", 9.5f, FontStyle.Bold);
        for (int i = 0; i < Specs.Length; i++)
        {
            int col = i / 7, r = i % 7;
            int x = 18 + col * 220, y = 18 + r * 36;
            Controls.Add(new Label {
                Text = Specs[i].Label, Font = labelFont, ForeColor = Color.FromArgb(228, 218, 208),
                Location = new Point(x, y + 5), Size = new Size(88, 22), TextAlign = ContentAlignment.MiddleLeft
            });
            int index = i;
            var btn = new Button {
                Font = keyFont, FlatStyle = FlatStyle.Flat, BackColor = Color.FromArgb(44, 36, 32),
                ForeColor = Color.FromArgb(248, 240, 230), Location = new Point(x + 92, y), Size = new Size(106, 28),
                TabStop = false
            };
            btn.FlatAppearance.BorderColor = Color.FromArgb(110, 92, 80);
            btn.Click += delegate { ToggleListen(index); };
            buttons[i] = btn;
            Controls.Add(btn);
        }

        hint = new Label {
            Text = "Click a key to rebind it. Click it again to cancel.",
            Font = new Font("Arial", 9, FontStyle.Italic), ForeColor = Color.FromArgb(196, 180, 166),
            Location = new Point(18, 276), Size = new Size(424, 20)
        };
        Controls.Add(hint);

        var resetBtn = MakeActionButton("Defaults", 18, 304, 100);
        resetBtn.Click += delegate { ResetDefaults(); };
        var cancelBtn = MakeActionButton("Cancel", 246, 304, 92);
        cancelBtn.Click += delegate { DialogResult = DialogResult.Cancel; Close(); };
        var saveBtn = MakeActionButton("Save", 346, 304, 96);
        saveBtn.BackColor = Color.FromArgb(164, 58, 36);
        saveBtn.Click += delegate { SaveBindings(); DialogResult = DialogResult.OK; Close(); };
        Controls.Add(resetBtn);
        Controls.Add(cancelBtn);
        Controls.Add(saveBtn);

        RefreshButtons();
    }

    static Button MakeActionButton(string text, int x, int y, int w)
    {
        var btn = new Button {
            Text = text, Font = new Font("Arial", 9.5f, FontStyle.Bold), FlatStyle = FlatStyle.Flat,
            BackColor = Color.FromArgb(52, 42, 38), ForeColor = Color.FromArgb(248, 240, 230),
            Location = new Point(x, y), Size = new Size(w, 28), TabStop = false
        };
        btn.FlatAppearance.BorderColor = Color.FromArgb(120, 98, 84);
        return btn;
    }

    void LoadBindings()
    {
        for (int i = 0; i < Specs.Length; i++) bound[i] = Specs[i].DefaultKey;
        string path = Game.Private("keyboard.json");
        if (!File.Exists(path)) return;
        try
        {
            var data = new JavaScriptSerializer().Deserialize<Dictionary<string, object>>(File.ReadAllText(path));
            if (data == null) return;
            var given = new bool[Specs.Length];
            for (int i = 0; i < Specs.Length; i++)
            {
                object val;
                if (data.TryGetValue(Specs[i].JsonKey, out val) && val is string)
                {
                    string name = CanonicalKeyName((string)val);
                    if (name != null || ((string)val).Length == 0)
                    {
                        bound[i] = name ?? "";
                        given[i] = true;
                    }
                }
            }
            for (int i = 0; i < Specs.Length; i++)
                for (int j = 0; j < Specs.Length; j++)
                    if (!given[i] && given[j] && bound[i].Length > 0 &&
                        string.Equals(bound[i], bound[j], StringComparison.OrdinalIgnoreCase))
                        bound[i] = "";
        }
        catch (Exception) { }
    }

    void SaveBindings()
    {
        Directory.CreateDirectory(Game.Private(""));
        var sb = new StringBuilder();
        sb.Append("{\n");
        for (int i = 0; i < Specs.Length; i++)
            sb.AppendFormat("  \"{0}\": \"{1}\"{2}\n", Specs[i].JsonKey, bound[i] ?? "", i + 1 < Specs.Length ? "," : "");
        sb.Append("}\n");
        File.WriteAllText(Game.Private("keyboard.json"), sb.ToString(), new UTF8Encoding(false));
    }

    void ResetDefaults()
    {
        listening = -1;
        for (int i = 0; i < Specs.Length; i++) bound[i] = Specs[i].DefaultKey;
        hint.Text = "Defaults restored. Click Save to keep them.";
        RefreshButtons();
    }

    void ToggleListen(int index)
    {
        listening = listening == index ? -1 : index;
        hint.Text = listening >= 0
            ? "Press the new key for " + Specs[listening].Label + "..."
            : "Click a key to rebind it. Click it again to cancel.";
        RefreshButtons();
    }

    void RefreshButtons()
    {
        for (int i = 0; i < Specs.Length; i++)
        {
            bool active = i == listening;
            buttons[i].Text = active ? "Press a key..." : (bound[i].Length > 0 ? bound[i] : "-");
            buttons[i].BackColor = active ? Color.FromArgb(164, 58, 36) : Color.FromArgb(44, 36, 32);
        }
    }

    static string CanonicalKeyName(string name)
    {
        if (string.IsNullOrEmpty(name)) return null;
        if (name.Length == 1)
        {
            char c = char.ToUpperInvariant(name[0]);
            if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return c.ToString();
            return null;
        }
        string[] named = {
            "Backspace", "Tab", "Enter", "Shift", "Ctrl", "Esc", "Space",
            "Left", "Up", "Right", "Down",
            "F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9", "F12"
        };
        foreach (string each in named)
            if (string.Equals(each, name, StringComparison.OrdinalIgnoreCase)) return each;
        return null;
    }

    static string KeyNameFromCode(Keys code)
    {
        if (code >= Keys.A && code <= Keys.Z) return ((char)('A' + (code - Keys.A))).ToString();
        if (code >= Keys.D0 && code <= Keys.D9) return ((char)('0' + (code - Keys.D0))).ToString();
        switch (code)
        {
            case Keys.Back: return "Backspace";
            case Keys.Tab: return "Tab";
            case Keys.Return: return "Enter";
            case Keys.ShiftKey: case Keys.LShiftKey: case Keys.RShiftKey: return "Shift";
            case Keys.ControlKey: case Keys.LControlKey: case Keys.RControlKey: return "Ctrl";
            case Keys.Escape: return "Esc";
            case Keys.Space: return "Space";
            case Keys.Left: return "Left";
            case Keys.Up: return "Up";
            case Keys.Right: return "Right";
            case Keys.Down: return "Down";
            case Keys.F1: return "F1"; case Keys.F2: return "F2"; case Keys.F3: return "F3";
            case Keys.F4: return "F4"; case Keys.F5: return "F5"; case Keys.F6: return "F6";
            case Keys.F7: return "F7"; case Keys.F8: return "F8"; case Keys.F9: return "F9";
            case Keys.F12: return "F12";
            default: return null;
        }
    }

    protected override bool ProcessCmdKey(ref Message msg, Keys keyData)
    {
        if (listening >= 0)
        {
            string name = KeyNameFromCode(keyData & Keys.KeyCode);
            if (name != null)
            {
                for (int i = 0; i < Specs.Length; i++)
                    if (i != listening && string.Equals(bound[i], name, StringComparison.OrdinalIgnoreCase))
                        bound[i] = bound[listening];
                bound[listening] = name;
                listening = -1;
                hint.Text = "Click a key to rebind it. Click it again to cancel.";
                RefreshButtons();
                return true;
            }
        }
        return base.ProcessCmdKey(ref msg, keyData);
    }
}

static class Program
{
    [STAThread]
    static void Main(string[] args)
    {
        Application.EnableVisualStyles();
        try
        {
#if PLAY_ONLY
            if (!File.Exists(Game.Runner)) { Process.Start(Path.Combine(Game.Root, "Launcher.exe")); return; }
#else
            var form = new LauncherForm(args.Length > 0 && Game.IsIso(args[0]) ? args[0] : null);
            Application.Run(form);
            if (form.Tag as string != "play") return;
            Game.SaveSettings(form.Settings());
#endif
            string error = Game.Play();
            if (error != null) MessageBox.Show(error, Game.Title);
        }
        catch (Exception e) { MessageBox.Show(e.Message, Game.Title); }
    }
}
