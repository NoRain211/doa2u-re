// SPDX-License-Identifier: GPL-3.0-or-later
// Linux launcher: pick resolution, display mode, anti-aliasing, widescreen, 5.1 surround,
// hit voices, the free camera, the intro skip, the staff-roll dedication card and texture
// dumping, remember them in private/launcher.json, then exit 0 so run_game.py starts the
// game. Mirrors tools/launcher.cs, its GAME page's build included, with MSAA up to SDL_GPU's 8x.
// Adapted from committed DOA3 tools/launcher_sdl.cpp at ce393e4.
// Gamepad, keyboard, mouse and touch all work, so it runs from Steam Game Mode.
// Exits 1 when closed without Play.
#include <SDL3/SDL.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

namespace {

// Everything is laid out on a 640x400 canvas and scaled by whole numbers,
// so SDL's 8x8 debug font stays sharp: 2x on the Steam Deck's 1280x800.
constexpr int kWidth = 640, kHeight = 400;
// Horizon Bar layout, as in tools/launcher.cs.
constexpr float kTopH = 30, kSide = 20, kFadeY = 230;
// The left panel: tab strip, scrollable rows, optional build banner, then two info lines.
constexpr float kPanelW = 320, kPad = 14, kTabY = 42, kRowY = 66, kRowH = 24;
constexpr float kInfoDividerY = 354, kInfoY = 360, kTaskBarY = 330, kTaskBarH = 20;

const int kHeights[] = {480, 720, 1080, 1440, 2160};
const int kSamples[] = {1, 2, 4, 8};
const char *const kScreens[] = {"4:3", "16:9", "16:10", "21:9", "32:9"};
const char *const kSharpens[] = {"off", "low", "medium", "high"};
const char *const kDumps[] = {"off", "png", "dds"};
const char *const kDisplayModes[] = {"windowed", "borderless", "fullscreen"};
const char *const kSharpenLabels[] = {"OFF", "LOW", "MEDIUM", "HIGH"};
const char *const kDumpLabels[] = {"OFF", "PNG", "DDS"};
const char *const kDisplayLabels[] = {"WINDOWED", "BORDERLESS", "FULLSCREEN"};
const char *const kHitVoiceLabels[] = {"OFF", "QUIET", "NORMAL", "LOUD"};

enum Item {
    RESOLUTION, DISPLAY_MODE, MSAA, SMAA, SHARPEN, AO, LIGHTING, WIDESCREEN,
    SURROUND, HIT_VOICES,
    SKIP_INTRO, UNLOCKS, CPU_COSTUMES, FREE_CAMERA, DEDICATION, TEXTURE_DUMP,
    UPDATE, CHECK_UPDATES,
    CHOOSE_ISO, BUILD, PLAY, DEFAULTS,
    ITEM_COUNT
};
// One row per Item, in Item order: its label, how many values it steps through and what it does.
struct Row { const char *label; int count; const char *info; };
const Row kRows[] = {
    {"RESOLUTION", static_cast<int>(std::size(kHeights)), "Sets the render height; the width follows the screen shape"},
    {"DISPLAY MODE", static_cast<int>(std::size(kDisplayModes)), "Windowed, borderless fullscreen over the monitor, or exclusive fullscreen"},
    {"MSAA", static_cast<int>(std::size(kSamples)), "Smooths polygon edges, up to SDL_GPU's 8x"},
    {"SMAA", 2, "Smooths edges with SMAA Ultra after MSAA"},
    {"SHARPENING", static_cast<int>(std::size(kSharpens)), "Sharpens the picture with AMD FidelityFX CAS after anti-aliasing"},
    {"AMBIENT OCCLUSION", 2, "Darkens creases and contact areas; off leaves the picture as the game drew it"},
    {"LIGHTING", 2, "Lights characters and stages per pixel; changes the original look"},
    {"SCREEN", static_cast<int>(std::size(kScreens)), "Widescreen widens the game's camera; its 16:9 menus keep their shape"},
    {"OUTPUT", 2, "5.1 plays the game's own surround mix"},
    {"HIT VOICES", static_cast<int>(std::size(kHitVoiceLabels)), "Imported DOA4 hit grunts and KO voices; offline only"},
    {"INTRO MOVIES", 2, "Skip goes straight to the title screen at boot"},
    {"UNLOCKS", 2, "Earn offers only what the profile earned; Everything is never saved"},
    {"CPU COSTUMES", 2, "Random dresses CPU opponents in any unlocked costume; offline only"},
    {"FREE CAMERA", 2, "In game, F1 or a right-stick click flies the camera"},
    {"DEDICATION", 2, "Shows a memorial card before the staff roll"},
    {"TEXTURE DUMP", static_cast<int>(std::size(kDumps)), "Writes each texture once to textures/dumps for editing"},
    {"UPDATE", 1, "Checks GitHub for a newer release and installs it"},
    {"CHECK AT START", 2, "Looks for a newer release when the launcher opens"},
    {"DISC 2 ISO", 1, ""}, // its information is the build status
    {"BUILD", 1, "Builds the game from your own Disc 2 ISO; takes about 10 minutes"},
    {"START GAME", 1, "Saves these settings and starts the game (F5 or Start from any page)"},
    {"DEFAULTS", 1, "Restores the defaults on this page"},
};
static_assert(std::size(kRows) == ITEM_COUNT, "kRows needs one row per Item");

struct Page { const char *name, *info; std::vector<int> rows; };
// Tab names are short: all five fit the 320-pixel panel.
const Page kPages[] = {
    {"GAME", "Starts the game, or builds it from your own Disc 2 ISO", {PLAY, CHOOSE_ISO, BUILD}},
    {"VIDEO", "Sets resolution, display mode, anti-aliasing, sharpening, occlusion, lighting and screen shape",
        {RESOLUTION, DISPLAY_MODE, MSAA, SMAA, SHARPEN, AO, LIGHTING, WIDESCREEN, DEFAULTS}},
    {"AUDIO", "Chooses stereo or 5.1 surround output and imported DOA4 hit voices",
        {SURROUND, HIT_VOICES, DEFAULTS}},
    {"GAMEPLAY", "Chooses intro movies, unlocks, CPU costumes, free camera, dedication and texture dumps",
        {SKIP_INTRO, UNLOCKS, CPU_COSTUMES, FREE_CAMERA, DEDICATION, TEXTURE_DUMP, DEFAULTS}},
    {"UPDATE", "Checks GitHub for a newer release and installs it", {UPDATE, CHECK_UPDATES, DEFAULTS}},
};
constexpr int kPageCount = static_cast<int>(std::size(kPages)), kGamePage = 0, kUpdatePage = 4;
// The GAME page's rows.
constexpr int kPlayRow = 0, kDiscRow = 1, kBuildRow = 2;

struct Settings {
    int height = 0;
    std::string display_mode = "borderless"; // "windowed", "borderless" or "fullscreen"
    int msaa = 8;
    bool smaa = true;
    std::string sharpen = "off"; // "off", "low", "medium" or "high"
    bool ao = false;
    bool per_pixel_lighting = false; // "lighting": "per-pixel" or "original"
    std::string screen = "16:9"; // "4:3", "16:9", "16:10", "32:9" or a 21:9 "W:H"
    bool surround = false;
    bool hit_voices = true;
    std::string hit_voice_volume = "normal"; // "quiet", "normal" or "loud"
    bool skip_intro = false;
    bool check_updates = true;
    bool unlock_all = true;
    bool random_cpu_costumes = false;
    bool free_camera = false;
    bool dedication = true;
    std::string texture_dump = "off"; // "off", "png" or "dds"
    std::string game_source; // the Disc 2 ISO the GAME page builds from, shared with the Windows launcher's key
};

struct Color { Uint8 r, g, b; };
constexpr Color kDark{42, 29, 21}, kWhite{243, 238, 232}, kSand{241, 197, 143};
constexpr Color kMuted{191, 178, 165}, kGold{232, 191, 138}, kBar{13, 10, 9};

int wrapIndex(int value, int count)
{
    return count <= 0 ? 0 : (value % count + count) % count;
}

// Truncates a UTF-8 string cleanly at a codepoint boundary without splitting multi-byte sequences.
std::string utf8Truncate(const std::string &text, size_t max_bytes)
{
    if (text.size() <= max_bytes) return text;
    size_t cut = max_bytes;
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
    return text.substr(0, cut);
}

// True when any open gamepad is a PlayStation one: the top bar's prompts then show its button glyphs.
bool playstationPad()
{
    int count = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    bool playstation = false;
    for (int i = 0; ids != nullptr && i < count; ++i) {
        SDL_Gamepad *pad = SDL_GetGamepadFromID(ids[i]);
        if (pad == nullptr) continue;
        const SDL_GamepadType type = SDL_GetGamepadType(pad);
        if (type == SDL_GAMEPAD_TYPE_PS3 || type == SDL_GAMEPAD_TYPE_PS4 || type == SDL_GAMEPAD_TYPE_PS5) {
            playstation = true;
            break;
        }
    }
    SDL_free(ids);
    return playstation;
}

// A PlayStation prompt glyph from assets/glyphs/playstation beside the launcher; null when missing.
SDL_Texture *loadGlyph(SDL_Renderer *renderer, const std::string &root, const char *name)
{
    SDL_Surface *picture = SDL_LoadPNG((root + "/assets/glyphs/playstation/" + name + ".png").c_str());
    if (picture == nullptr) return nullptr;
    SDL_Texture *texture = SDL_CreateTextureFromSurface(renderer, picture);
    SDL_DestroySurface(picture);
    return texture;
}

// One past a string token at at (a quote), or false when it never ends.
bool jsonString(const std::string &text, size_t &at)
{
    if (at >= text.size() || text[at] != '"') return false;
    for (++at; at < text.size(); ++at) {
        if (text[at] == '\\') { ++at; continue; }
        if (text[at] == '"') { ++at; return true; }
    }
    return false;
}

// The object's top-level keys and raw values, in file order. Values are copied
// verbatim, so nested objects and arrays survive; false means malformed.
bool jsonEntries(const std::string &text, std::vector<std::pair<std::string, std::string>> &entries)
{
    size_t at = text.find_first_not_of(" \t\r\n");
    if (at == std::string::npos || text[at] != '{') return false;
    ++at;
    for (;;) {
        at = text.find_first_not_of(" \t\r\n", at);
        if (at == std::string::npos) return false;
        if (text[at] == '}') return true;
        const size_t key_start = at;
        if (!jsonString(text, at)) return false;
        const std::string key = text.substr(key_start + 1, at - key_start - 2);
        at = text.find_first_not_of(" \t\r\n", at);
        if (at == std::string::npos || text[at] != ':') return false;
        at = text.find_first_not_of(" \t\r\n", ++at);
        if (at == std::string::npos) return false;
        const size_t value_start = at;
        int depth = 0;
        bool quoted = false;
        for (; at < text.size(); ++at) {
            const char c = text[at];
            if (quoted) {
                if (c == '\\') ++at;
                else if (c == '"') quoted = false;
            } else if (c == '"') {
                quoted = true;
            } else if (c == '{' || c == '[') {
                ++depth;
            } else if (c == '}' || c == ']') {
                if (depth == 0) break; // the object's own brace
                --depth;
            } else if (c == ',' && depth == 0) {
                break;
            }
        }
        if (at >= text.size()) return false;
        size_t value_end = at;
        while (value_end > value_start && std::string(" \t\r\n").find(text[value_end - 1]) != std::string::npos)
            --value_end;
        entries.emplace_back(key, text.substr(value_start, value_end - value_start));
        if (text[at] == '}') return true;
        ++at; // the comma
    }
}

// Decodes a JSON string token ("...") with backslash, quote and slash escapes undone; false on other escapes.
bool jsonDecodeString(const std::string &raw, std::string &out)
{
    if (raw.size() < 2 || raw.front() != '"' || raw.back() != '"') return false;
    out.clear();
    for (size_t i = 1; i + 1 < raw.size(); ++i) {
        if (raw[i] == '\\') {
            if (i + 2 >= raw.size()) return false;
            ++i;
            if (raw[i] != '\\' && raw[i] != '"' && raw[i] != '/') { out.clear(); return false; }
        }
        out += raw[i];
    }
    return true;
}

const std::string *findEntry(const std::vector<std::pair<std::string, std::string>> &entries, const char *key)
{
    for (const auto &entry : entries)
        if (entry.first == key) return &entry.second;
    return nullptr;
}

bool entryBool(const std::vector<std::pair<std::string, std::string>> &entries, const char *key, bool fallback)
{
    const std::string *v = findEntry(entries, key);
    if (v != nullptr && *v == "true") return true;
    if (v != nullptr && *v == "false") return false;
    return fallback;
}

int entryInt(const std::vector<std::pair<std::string, std::string>> &entries, const char *key, int fallback)
{
    const std::string *v = findEntry(entries, key);
    if (v == nullptr || v->empty()) return fallback;
    char *end = nullptr;
    const long parsed = std::strtol(v->c_str(), &end, 10);
    return end != nullptr && *end == '\0' ? static_cast<int>(parsed) : fallback;
}

std::string entryStr(const std::vector<std::pair<std::string, std::string>> &entries, const char *key, const std::string &fallback)
{
    const std::string *v = findEntry(entries, key);
    std::string decoded;
    return v != nullptr && jsonDecodeString(*v, decoded) ? decoded : fallback;
}

Settings loadSettings(const std::string &path)
{
    Settings settings;
    std::ifstream file(path, std::ios::binary);
    if (!file) return settings;
    const std::string text{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    std::vector<std::pair<std::string, std::string>> entries;
    if (!jsonEntries(text, entries)) return settings;
    settings.height = entryInt(entries, "height", 0);
    settings.display_mode = entryStr(entries, "displayMode", "borderless");
    if (settings.display_mode != "windowed" && settings.display_mode != "fullscreen") settings.display_mode = "borderless";
    settings.msaa = entryInt(entries, "msaa", 8);
    settings.smaa = entryBool(entries, "smaa", true);
    settings.sharpen = entryStr(entries, "sharpen", "off");
    settings.ao = entryBool(entries, "ambientOcclusion", false);
    settings.per_pixel_lighting = entryStr(entries, "lighting", "original") == "per-pixel";
    // Settings saved before 16:10 hold only a widescreen flag.
    settings.screen = entryStr(entries, "screen", entryBool(entries, "widescreen", true) ? "16:9" : "4:3");
    settings.surround = entryBool(entries, "surround", false);
    settings.hit_voices = entryBool(entries, "hitVoices", true);
    settings.hit_voice_volume = entryStr(entries, "hitVoiceVolume", "normal");
    settings.skip_intro = entryBool(entries, "skipIntro", false);
    settings.check_updates = entryBool(entries, "checkUpdates", true);
    settings.unlock_all = entryBool(entries, "unlockAll", true);
    settings.free_camera = entryBool(entries, "freeCamera", false);
    settings.random_cpu_costumes = entryBool(entries, "randomCpuCostumes", false);
    settings.dedication = entryBool(entries, "dedicationCard", true);
    settings.texture_dump = entryStr(entries, "textureDump", "off");
    settings.game_source = entryStr(entries, "game_source", "");
    return settings;
}

bool saveSettings(const std::string &path, const Settings &settings)
{
    // The file is shared: the Windows launcher, the in-game PC SETTINGS page
    // and run_game.py read keys this launcher does not write, so keep every entry it does not own.
    std::vector<std::pair<std::string, std::string>> entries;
    std::ifstream existing(path, std::ios::binary);
    if (existing.is_open()) {
        const std::string text{std::istreambuf_iterator<char>(existing), std::istreambuf_iterator<char>()};
        existing.close();
        if (text.find_first_not_of(" \t\r\n") != std::string::npos && !jsonEntries(text, entries))
            return false;
    } else {
        std::error_code error;
        if (std::filesystem::exists(path, error) || error) return false;
    }
    const auto put = [&entries](const char *key, const std::string &value) {
        for (auto &entry : entries)
            if (entry.first == key) { entry.second = value; return; }
        entries.emplace_back(key, value);
    };
    put("height", std::to_string(settings.height));
    put("displayMode", std::string("\"") + settings.display_mode + "\"");
    put("msaa", std::to_string(settings.msaa));
    put("smaa", settings.smaa ? "true" : "false");
    put("sharpen", std::string("\"") + settings.sharpen + "\"");
    put("ambientOcclusion", settings.ao ? "true" : "false");
    put("lighting", settings.per_pixel_lighting ? "\"per-pixel\"" : "\"original\"");
    put("widescreen", settings.screen != "4:3" ? "true" : "false");
    put("screen", std::string("\"") + settings.screen + "\"");
    put("skipIntro", settings.skip_intro ? "true" : "false");
    put("checkUpdates", settings.check_updates ? "true" : "false");
    put("unlockAll", settings.unlock_all ? "true" : "false");
    put("surround", settings.surround ? "true" : "false");
    put("hitVoices", settings.hit_voices ? "true" : "false");
    // Off preserves the previously chosen volume (matching pc_settings_store.cpp).
    if (settings.hit_voices)
        put("hitVoiceVolume", std::string("\"") + settings.hit_voice_volume + "\"");
    put("freeCamera", settings.free_camera ? "true" : "false");
    put("randomCpuCostumes", settings.random_cpu_costumes ? "true" : "false");
    put("dedicationCard", settings.dedication ? "true" : "false");
    put("textureDump", std::string("\"") + settings.texture_dump + "\"");
    if (!settings.game_source.empty()) {
        std::string quoted = "\"";
        for (const char c : settings.game_source) {
            if (c == '"' || c == '\\') quoted += '\\';
            quoted += c;
        }
        put("game_source", quoted + '"');
    }
    const std::string temp = path + ".tmp";
    {
        std::ofstream file(temp, std::ios::trunc);
        file << "{\n";
        for (size_t i = 0; i < entries.size(); ++i)
            file << (i == 0 ? "  \"" : ",\n  \"") << entries[i].first << "\": " << entries[i].second;
        file << "\n}\n";
        file.close();
        if (!file) {
            std::remove(temp.c_str());
            return false;
        }
    }
    std::error_code error;
    std::filesystem::rename(temp, path, error);
    if (error) std::remove(temp.c_str());
    return !error;
}

float tabWidth(int m) { return static_cast<float>(SDL_strlen(kPages[m].name) * 8); }
float tabGap()
{
    float total = 0;
    for (int m = 0; m < kPageCount; ++m) total += tabWidth(m);
    return (kPanelW - 2 * kPad - total) / (kPageCount - 1);
}
float tabX(int m)
{
    float x = kPad;
    for (int i = 0; i < m; ++i) x += tabWidth(i) + tabGap();
    return x;
}

int hitTab(float x, float y)
{
    if (y < kTopH || y >= kRowY - 4) return -1;
    for (int m = 0; m < kPageCount; ++m)
        if (x >= tabX(m) - tabGap() / 2 && x < tabX(m) + tabWidth(m) + tabGap() / 2) return m;
    return -1;
}

// Word-wraps text into the information area's two lines; anything longer ends in "...".
std::vector<std::string> wrap(const std::string &value)
{
    const size_t width = static_cast<size_t>((kPanelW - 2 * kPad) / 8);
    std::vector<std::string> lines;
    size_t at = 0;
    while (lines.size() < 2) {
        at = std::min(value.find_first_not_of(' ', at), value.size());
        if (at == value.size()) break;
        if (value.size() - at <= width) { lines.push_back(value.substr(at)); at = value.size(); break; }
        size_t cut = value.rfind(' ', at + width);
        if (cut == std::string::npos || cut <= at) cut = at + width;
        lines.push_back(value.substr(at, cut - at));
        at = cut;
    }
    if (value.find_first_not_of(' ', at) != std::string::npos && !lines.empty()) {
        std::string &last = lines.back();
        if (last.size() > width - 3) last = utf8Truncate(last, width - 3);
        const size_t non_space = last.find_last_not_of(' ');
        if (non_space != std::string::npos) last.erase(non_space + 1);
        else last.clear();
        last += "...";
    }
    return lines;
}

bool isIsoExtension(const std::string &path)
{
    if (path.size() > 4 && SDL_strcasecmp(path.c_str() + path.size() - 4, ".iso") == 0) return true;
    if (path.size() > 5 && SDL_strcasecmp(path.c_str() + path.size() - 5, ".xiso") == 0) return true;
    return false;
}

struct Launcher {
    SDL_Renderer *renderer = nullptr;
    SDL_Texture *background = nullptr;
    SDL_Texture *cross = nullptr, *circle = nullptr, *l1 = nullptr, *r1 = nullptr;
    SDL_Cursor *arrow_cursor = nullptr, *hand_cursor = nullptr;
    bool using_hand = false;
    int choice[ITEM_COUNT] = {};
    int defaults[ITEM_COUNT] = {};
    int menu = kGamePage, row = 0, scroll = 0;
    int hover_tab = -1, hover_arrow_row = -1, hover_arrow_dir = 0;
    bool hover_cancel = false;
    bool in_page = true;
    bool built = false;
    bool updater_available = false;
    bool gamepad_mode = false;
    SDL_Window *window = nullptr;
    // Two-press confirmation for Reset Defaults so a single misclick never wipes settings.
    int reset_armed_page = -1;
    Uint64 reset_armed_until = 0;
    // The build runs build_game.sh (build_steamdeck.sh on SteamOS) as a child that logs to private/build.log.
    // task_progress sits in its own banner so row descriptions stay visible on every page during builds.
    std::string game_source, notice, task_progress;
    SDL_Process *build = nullptr;
    int build_pid = 0;
    bool stop_armed = false;
    Uint64 build_start = 0, next_log = 0, stop_deadline = 0;
    // tools/update.py runs as a child process. pending is the newer version a check found.
    std::string root, pending, status;
    SDL_Process *update = nullptr;
    bool installing = false, quiet = false;
    SDL_FRect cancel_rect{0, 0, 0, 0};

    const std::vector<int> &rows() const { return kPages[menu].rows; }
    bool hasTaskBar() const { return build != nullptr || installing; }
    float listBottom() const { return hasTaskBar() ? kTaskBarY - 4 : kInfoDividerY - 4; }
    int visibleRows() const { return std::max(1, static_cast<int>((listBottom() - kRowY) / kRowH)); }

    void clampScroll()
    {
        const int vis = visibleRows();
        const int max_scroll = std::max(0, static_cast<int>(rows().size()) - vis);
        if (row < scroll) scroll = row;
        else if (row >= scroll + vis) scroll = row - vis + 1;
        scroll = std::clamp(scroll, 0, max_scroll);
    }

    int hitRow(float x, float y) const
    {
        if (x < kPad - 6 || x >= kPanelW - kPad || y < kRowY || y >= listBottom()) return -1;
        const int i = scroll + static_cast<int>((y - kRowY) / kRowH);
        return i >= 0 && i < static_cast<int>(rows().size()) ? i : -1;
    }

    static std::string choiceText(int item, int value)
    {
        switch (item) {
        case RESOLUTION: return std::to_string(kHeights[value]) + "P";
        case DISPLAY_MODE: return kDisplayLabels[value];
        case MSAA: return kSamples[value] == 1 ? "OFF" : std::to_string(kSamples[value]) + "X";
        case SHARPEN: return kSharpenLabels[value];
        case AO: return value ? "ON" : "OFF";
        case LIGHTING: return value ? "PER-PIXEL" : "ORIGINAL";
        case WIDESCREEN: return kScreens[value];
        case SURROUND: return value ? "5.1" : "STEREO";
        case HIT_VOICES: return kHitVoiceLabels[value];
        case SKIP_INTRO: return value ? "SKIP" : "PLAY";
        case UNLOCKS: return value ? "EARN" : "EVERYTHING";
        case CPU_COSTUMES: return value ? "RANDOM" : "DEFAULT";
        case DEDICATION: return value ? "HIDE" : "SHOW";
        case TEXTURE_DUMP: return kDumpLabels[value];
        default: return value ? "ON" : "OFF";
        }
    }

    std::string valueText(int item) const
    {
        if (item == UPDATE) return update != nullptr ? "WORKING" : pending.empty() ? "CHECK" : "INSTALL";
        if (item == CHOOSE_ISO) return "CHOOSE";
        if (item == BUILD) return build != nullptr ? "CANCEL" : "BUILD";
        if (item == PLAY) return "START";
        if (item == DEFAULTS) return (reset_armed_page == menu && SDL_GetTicks() < reset_armed_until) ? "CONFIRM" : "RESET";
        return choiceText(item, choice[item]);
    }

    // Fixed stationary left/right arrow hit zones per row based on the widest option of that row,
    // so arrows never jump horizontally when stepping through options of different lengths.
    float rowValueWidth(int item) const
    {
        size_t max_chars = 3;
        for (int v = 0; v < kRows[item].count; ++v)
            max_chars = std::max(max_chars, choiceText(item, v).size());
        return static_cast<float>(max_chars * 8 + 8);
    }

    float leftArrowX(int item) const
    {
        const float right = kPanelW - kPad - 4;
        return right - 18.0f - rowValueWidth(item) - 18.0f;
    }

    float rightArrowX() const { return kPanelW - kPad - 4 - 18.0f; }

    int hitArrowDir(int row_idx, float x) const
    {
        if (row_idx < 0 || row_idx >= static_cast<int>(rows().size())) return 0;
        const int item = rows()[row_idx];
        if (isButton(item)) return 0;
        const float lx = leftArrowX(item);
        const float rx = rightArrowX();
        if (x >= lx && x < lx + 18.0f) return -1;
        if (x >= rx && x < rx + 18.0f) return 1;
        return 0;
    }

    void change(int item, int step)
    {
        choice[item] = wrapIndex(choice[item] + step, kRows[item].count);
    }

    std::string updateStatus() const
    {
        if (!updater_available) return "Updates are for the release ZIP; this is a source checkout";
        if (!status.empty()) return status;
        if (!pending.empty()) return "Version " + pending + " is available. Choose Install";
        return kRows[UPDATE].info;
    }

    std::string rowInfo(int item) const
    {
        if (item == CHOOSE_ISO) return buildStatus();
        if (item == UPDATE) return updateStatus();
        return kRows[item].info;
    }

    void clearNotice()
    {
        notice.clear();
        if (SDL_GetTicks() >= reset_armed_until) reset_armed_page = -1;
    }

    void startUpdate(bool quietly)
    {
        if (update != nullptr) return;
        if (!updater_available) { if (!quietly) notice = updateStatus(); return; }
        if (!pending.empty() && build != nullptr) { notice = "Wait for the build to finish"; return; }
        installing = !pending.empty();
        quiet = quietly;
        const std::string script = root + "/tools/update.py";
        std::string python = root + "/private/venv/bin/python3";
        if (!SDL_GetPathInfo(python.c_str(), nullptr)) python = "python3";
        const char *args[] = {python.c_str(), script.c_str(), installing ? "install" : "check", nullptr};
        update = SDL_CreateProcess(args, true);
        if (installing) task_progress = "Downloading update " + pending + "...";
        if (!quiet) {
            status = update == nullptr ? std::string("Cannot run python3: ") + SDL_GetError()
                : installing ? "Downloading " + pending : "Checking for updates";
            notice = status;
        }
    }

    void pollUpdate()
    {
        int code = 0;
        if (update == nullptr || !SDL_WaitProcess(update, false, &code)) return;
        char *data = static_cast<char *>(SDL_ReadProcess(update, nullptr, nullptr));
        SDL_DestroyProcess(update);
        update = nullptr;
        const bool was_installing = installing;
        installing = false;
        if (build == nullptr) task_progress.clear();
        std::string output(data != nullptr ? data : "");
        SDL_free(data);
        const size_t end = output.find_last_not_of(" \r\n");
        if (end == std::string::npos) output.clear();
        else output.erase(end + 1);
        const size_t nl = output.rfind('\n');
        if (nl != std::string::npos) output.erase(0, nl + 1);
        if (code == 0 && was_installing) {
            pending.clear();
            status = output.empty() ? "You have the latest version"
                : "Updated to " + output + "; reopen to rebuild before starting";
            notice = status;
        } else if (code == 0) {
            pending = output;
            status = pending.empty() ? "You have the latest version" : "Version " + pending + " is available. Choose Install";
            if (!quiet) notice = status;
        } else if (!quiet) {
            status = output.empty() ? "Update failed (exit " + std::to_string(code) + ")" : utf8Truncate(output, 72);
            notice = status;
        }
    }

    bool waitForInstall()
    {
        if (update == nullptr || !installing) return false;
        menu = kUpdatePage;
        in_page = true;
        row = 0;
        scroll = 0;
        notice = "Wait for the update to finish";
        return true;
    }

    static bool isButton(int item)
    {
        return item == UPDATE || item == CHOOSE_ISO || item == BUILD || item == PLAY || item == DEFAULTS;
    }

    int activate(int item)
    {
        if (!isButton(item)) { change(item, 1); return -1; }
        if (item == PLAY) return play();
        if (item == CHOOSE_ISO) { chooseDisc(); return -1; }
        if (item == BUILD) {
            if (build != nullptr) { stopBuild(); notice = "Build cancelled"; }
            else startBuild();
            return -1;
        }
        if (item == UPDATE) { startUpdate(false); return -1; }
        if (item == DEFAULTS) {
            const Uint64 now = SDL_GetTicks();
            if (reset_armed_page == menu && now < reset_armed_until) {
                for (int r : rows()) if (!isButton(r)) choice[r] = defaults[r];
                reset_armed_page = -1;
                notice = std::string("Defaults restored on ") + kPages[menu].name;
            } else {
                reset_armed_page = menu;
                reset_armed_until = now + 4000;
                notice = std::string("Press Reset again to restore defaults on ") + kPages[menu].name;
            }
            return -1;
        }
        return -1;
    }

    std::string buildStatus() const
    {
        const size_t slash = game_source.find_last_of('/');
        return (game_source.empty() ? std::string("No disc chosen. ") : "Disc: " + game_source.substr(slash == std::string::npos ? 0 : slash + 1) + ". ")
            + (built ? "Built. Updates build again when the game starts" : "Not built yet: choose your Disc 2 ISO, then Build");
    }

    void useDisc(const std::string &path)
    {
        if (build != nullptr) { notice = "Wait for the build to finish"; return; }
        if (installing) { notice = "Wait for the update to finish"; return; }
        SDL_PathInfo path_info;
        if (!isIsoExtension(path) || !SDL_GetPathInfo(path.c_str(), &path_info) || path_info.type != SDL_PATHTYPE_FILE) {
            notice = "Choose your Disc 2 .iso or .xiso image";
            menu = kGamePage;
            in_page = true;
            row = kDiscRow;
            scroll = 0;
            return;
        }
        game_source = path;
        menu = kGamePage;
        in_page = true;
        row = kBuildRow;
        scroll = 0;
        notice = buildStatus();
    }

    static void SDLCALL discChosen(void *, const char *const *files, int)
    {
        if (files == nullptr || files[0] == nullptr) return;
        SDL_Event event{};
        event.type = SDL_EVENT_USER;
        event.user.data1 = SDL_strdup(files[0]);
        SDL_PushEvent(&event);
    }

    void chooseDisc()
    {
        if (build != nullptr || installing) { notice = "Wait for the current task to finish"; return; }
        static const SDL_DialogFileFilter iso[] = {{"Xbox disc image", "iso;xiso"}, {"All files", "*"}};
        SDL_ShowOpenFileDialog(discChosen, nullptr, window, iso, 2, nullptr, false);
    }

    static bool onSteamOS()
    {
        std::ifstream file("/etc/os-release");
        for (std::string line; std::getline(file, line);)
            if (line == "ID=steamos") return true;
        return false;
    }

    void startBuild()
    {
        if (build != nullptr) return;
        if (update != nullptr && installing) { notice = "Wait for the update to finish"; return; }
        if (game_source.empty()) { notice = "Choose your Disc 2 ISO first"; return; }
        SDL_CreateDirectory((root + "/private").c_str());
        const std::string script = root + (onSteamOS() ? "/build_steamdeck.sh" : "/build_game.sh");
        const std::string log = root + "/private/build.log";
        const char *shell = "export PYTHONUNBUFFERED=1 PYTHONIOENCODING=utf-8; log=$1; shift; "
                            "if command -v setsid >/dev/null; then exec setsid \"$@\" >\"$log\" 2>&1 </dev/null; fi; "
                            "exec \"$@\" >\"$log\" 2>&1 </dev/null";
        const char *args[] = {"/bin/sh", "-c", shell, "sh", log.c_str(), script.c_str(), game_source.c_str(), nullptr};
        build = SDL_CreateProcess(args, false);
        if (build == nullptr) { notice = std::string("Cannot start the build: ") + SDL_GetError(); return; }
        build_pid = static_cast<int>(SDL_GetNumberProperty(SDL_GetProcessProperties(build), SDL_PROP_PROCESS_PID_NUMBER, 0));
        build_start = SDL_GetTicks();
        stop_armed = false;
        task_progress = "BUILDING 00:00 Starting...";
        notice.clear();
    }

    std::string logTail() const
    {
        std::ifstream file(root + "/private/build.log", std::ios::binary | std::ios::ate);
        if (!file) return "";
        const std::streamoff size = file.tellg();
        file.seekg(std::max<std::streamoff>(0, size - 4096));
        std::string text{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
        text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
        const size_t end = text.find_last_not_of(" \n");
        if (end == std::string::npos) return "";
        text.erase(end + 1);
        const size_t nl = text.rfind('\n');
        if (nl != std::string::npos) text.erase(0, nl + 1);
        return text;
    }

    void pollBuild()
    {
        if (build == nullptr) return;
        int code = 0;
        if (!SDL_WaitProcess(build, false, &code)) {
            const Uint64 now = SDL_GetTicks();
            if (stop_armed && now >= stop_deadline) stop_armed = false;
            if (now >= next_log) {
                next_log = now + 500;
                const Uint64 seconds = (now - build_start) / 1000;
                char clock[16];
                std::snprintf(clock, sizeof clock, "%02d:%02d ", static_cast<int>(seconds / 60), static_cast<int>(seconds % 60));
                task_progress = utf8Truncate(std::string("BUILDING ") + clock + logTail(), 60);
            }
            return;
        }
        SDL_DestroyProcess(build);
        build = nullptr;
        task_progress.clear();
        stop_armed = false;
        built = SDL_GetPathInfo((root + "/build/recomp-program/recomp_program_runner").c_str(), nullptr);
        if (code == 0) {
            notice = "Build complete. Choose Start Game (or press F5) to play";
            if (menu == kGamePage) { in_page = true; row = kPlayRow; scroll = 0; }
        } else {
            const std::string tail = logTail();
            const std::string head = tail.rfind("Build failed", 0) == 0 ? tail : "Build failed: " + tail;
            notice = utf8Truncate(head, 48) + " (see private/build.log)";
            if (menu == kGamePage) { in_page = true; row = kBuildRow; scroll = 0; }
        }
    }

    void stopBuild()
    {
        if (build == nullptr) return;
        if (build_pid > 0) {
            const std::string group = "-" + std::to_string(build_pid);
            const char *kill[] = {"kill", "-s", "TERM", "--", group.c_str(), nullptr};
            if (SDL_Process *signal = SDL_CreateProcess(kill, false)) {
                SDL_WaitProcess(signal, true, nullptr);
                SDL_DestroyProcess(signal);
            }
        }
        SDL_KillProcess(build, true);
        SDL_WaitProcess(build, true, nullptr);
        SDL_DestroyProcess(build);
        build = nullptr;
        task_progress.clear();
        stop_armed = false;
    }

    int exitRequested()
    {
        if (waitForInstall()) return -1;
        if (build != nullptr) {
            const Uint64 now = SDL_GetTicks();
            if (stop_armed && now < stop_deadline) return 1;
            stop_armed = true;
            stop_deadline = now + 4000;
            notice = "A build is running. Exit again (or click Cancel) to stop it";
            return -1;
        }
        return 1;
    }

    int play()
    {
        if (waitForInstall()) return -1;
        if (build != nullptr || !built) {
            menu = kGamePage;
            in_page = true;
            row = build != nullptr || !game_source.empty() ? kBuildRow : kDiscRow;
            scroll = 0;
            notice = build != nullptr ? "Wait for the build to finish" : "Build the game first";
            return -1;
        }
        return 0;
    }

    int accept()
    {
        if (!in_page) { in_page = true; row = 0; clampScroll(); return -1; }
        return activate(rows()[row]);
    }

    int back(bool can_close)
    {
        if (in_page) { in_page = false; return -1; }
        return can_close ? exitRequested() : -1;
    }

    void move(int dx, int dy)
    {
        if (!in_page) {
            if (dx != 0) { menu = wrapIndex(menu + dx, kPageCount); row = 0; scroll = 0; reset_armed_page = -1; }
            else if (dy > 0) accept();
        } else if (dx != 0) {
            if (!isButton(rows()[row])) change(rows()[row], dx);
        } else if (dy < 0 && row == 0) {
            in_page = false;
        } else {
            row = wrapIndex(row + dy, static_cast<int>(rows().size()));
            clampScroll();
        }
    }

    void switchPage(int step)
    {
        menu = wrapIndex(menu + step, kPageCount);
        row = 0;
        scroll = 0;
        reset_armed_page = -1;
    }

    void setHandCursor(bool hand)
    {
        if (hand == using_hand) return;
        using_hand = hand;
        SDL_Cursor *target = hand ? hand_cursor : arrow_cursor;
        if (target != nullptr) SDL_SetCursor(target);
    }

    void fill(const SDL_FRect &rect, Color color, Uint8 alpha = 255)
    {
        SDL_SetRenderDrawColor(renderer, color.r, color.g, color.b, alpha);
        SDL_RenderFillRect(renderer, &rect);
    }

    void outline(const SDL_FRect &rect, Color color, Uint8 alpha = 255)
    {
        SDL_SetRenderDrawColor(renderer, color.r, color.g, color.b, alpha);
        SDL_RenderRect(renderer, &rect);
    }

    void text(float x, float y, const std::string &value, Color color, float scale = 1)
    {
        SDL_SetRenderScale(renderer, scale, scale);
        SDL_SetRenderDrawColor(renderer, color.r, color.g, color.b, 255);
        SDL_RenderDebugText(renderer, x / scale, y / scale, value.c_str());
        SDL_SetRenderScale(renderer, 1, 1);
    }

    void chrome(float x, float y, const std::string &value, float scale)
    {
        text(x + scale, y + scale, value, kDark, scale);
        text(x, y, value, {214, 216, 217}, scale);
    }

    void promptLabel(float &x, float y, const char *action)
    {
        x -= SDL_strlen(action) * 8;
        text(x, y, action, kMuted);
    }

    void promptPlate(float &x, float y, const char *name, SDL_Texture *first, SDL_Texture *second = nullptr)
    {
        if (first == nullptr) {
            const float w = static_cast<float>(SDL_strlen(name) * 8 + 8);
            x -= w + 6;
            fill({x, y - 2, w, 12}, {242, 227, 207});
            text(x + 4, y, name, kDark);
            return;
        }
        const float w = second == nullptr ? 20.0f : 34.0f;
        x -= w + 6;
        fill({x, y - 4, w, 16}, {242, 227, 207});
        SDL_FRect at{x + 4, y - 2, 12, 12};
        SDL_RenderTexture(renderer, first, nullptr, &at);
        if (second != nullptr) {
            at.x = x + 18;
            SDL_RenderTexture(renderer, second, nullptr, &at);
        }
    }

    void draw()
    {
        SDL_SetRenderDrawColor(renderer, 74, 60, 51, 255);
        SDL_RenderClear(renderer);
        if (background != nullptr) SDL_RenderTexture(renderer, background, nullptr, nullptr);
        fill({0, 0, kWidth, kTopH}, kBar);
        for (float y = kFadeY; y < kHeight; y += 2) {
            const float t = (y - kFadeY) / (kHeight - kFadeY);
            fill({0, y, kWidth, 2}, kBar, static_cast<Uint8>(t < .26f ? t / .26f * 230 : 230 + (t - .26f) / .74f * 25));
        }

        // Adaptive prompts: keyboard keys until a gamepad is used, then Xbox or PlayStation glyphs.
        const bool ps = gamepad_mode && playstationPad();
        const bool shoulders = ps && l1 != nullptr && r1 != nullptr;
        const float y = (kTopH - 8) / 2;
        float x = kWidth - kSide;
        promptLabel(x, y, "BACK");
        promptPlate(x, y, gamepad_mode ? (ps ? "O" : "B") : "ESC", ps ? circle : nullptr);
        x -= 14;
        promptLabel(x, y, "SELECT");
        promptPlate(x, y, gamepad_mode ? (ps ? "X" : "A") : "ENTER", ps ? cross : nullptr);
        x -= 14;
        promptLabel(x, y, "CHANGE");
        promptPlate(x, y, "<>", nullptr);
        x -= 14;
        promptLabel(x, y, "PAGE");
        promptPlate(x, y, gamepad_mode ? (ps ? "L1/R1" : "LB/RB") : "Q/E", shoulders ? l1 : nullptr, shoulders ? r1 : nullptr);

        // Left title bounded strictly left of the prompts.
        std::string title = std::string("DOA2U - ") + (built ? "READY TO PLAY" : "NOT BUILT YET")
            + (pending.empty() ? "" : " - UPDATE");
        const size_t max_chars = x > kSide + 16 ? static_cast<size_t>((x - kSide - 12) / 8) : 0;
        if (title.size() > max_chars) title = utf8Truncate(title, max_chars);
        text(kSide, y, title, kMuted);

        // Logo in the sky at the right, as in launcher.cs.
        chrome(kWidth - kSide - 32 - 14 - 13 * 16, 56, "DEAD OR ALIVE", 2);
        chrome(kWidth - kSide - 32, 40, "2", 4);
        chrome(kWidth - kSide - 8 * 16, 82, "ULTIMATE", 2);

        // The panel on the left: page tabs, scrollable rows, optional build strip, then info.
        fill({0, kTopH, kPanelW, kHeight - kTopH}, kBar, 200);
        for (int m = 0; m < kPageCount; ++m) {
            const bool current = m == menu;
            const bool hovered = m == hover_tab && !current;
            if (current && !in_page) {
                fill({tabX(m) - 4, kTabY - 5, tabWidth(m) + 8, 20}, kGold, 75);
                outline({tabX(m) - 4, kTabY - 5, tabWidth(m) + 8, 20}, kSand, 220);
            } else if (hovered) {
                fill({tabX(m) - 4, kTabY - 5, tabWidth(m) + 8, 20}, kGold, 30);
            }
            const Color tc = current ? (in_page ? Color{255, 243, 228} : Color{255, 255, 255})
                : hovered ? Color{232, 222, 212} : Color{169, 156, 144};
            text(tabX(m), kTabY, kPages[m].name, tc);
            if (current) fill({tabX(m), kTabY + 12, tabWidth(m), 2}, kGold);
        }
        fill({kPad, kRowY - 6, kPanelW - 2 * kPad, 1}, kWhite, 36);

        const Page &page = kPages[menu];
        clampScroll();
        const int vis = visibleRows();
        const int end_row = std::min(static_cast<int>(page.rows.size()), scroll + vis);
        const float right = kPanelW - kPad - 4;
        for (int i = scroll; i < end_row; ++i) {
            const int item = page.rows[i];
            const float ry = kRowY + (i - scroll) * kRowH;
            const bool selected = in_page && i == row;
            if (selected) fill({kPad - 6, ry, kPanelW - 2 * kPad + 6, kRowH}, kGold, 48);
            text(kPad, ry + 8, kRows[item].label, selected ? kWhite : Color{198, 182, 166});
            const std::string value = valueText(item);
            if (isButton(item)) {
                const bool cancel_style = item == BUILD && build != nullptr;
                const float w = std::max(56.0f, value.size() * 8 + 12.0f);
                const Color bg = cancel_style ? Color{210, 82, 72} : (selected ? Color{242, 227, 207} : kSand);
                const Uint8 alpha = cancel_style ? (selected ? 255 : 190) : (selected ? 255 : 40);
                fill({right - w, ry + 4, w, 16}, bg, alpha);
                text(right - w + (w - value.size() * 8) / 2.0f, ry + 8, value,
                    cancel_style ? kWhite : (selected ? kDark : kSand));
                continue;
            }
            const float lx = leftArrowX(item);
            const float rx = rightArrowX();
            const bool left_hot = hover_arrow_row == i && hover_arrow_dir < 0;
            const bool right_hot = hover_arrow_row == i && hover_arrow_dir > 0;
            if (left_hot) fill({lx, ry + 3, 18, kRowH - 6}, kSand, 45);
            if (right_hot) fill({rx, ry + 3, 18, kRowH - 6}, kSand, 45);
            const Color base_arrow = selected ? kSand : Color{180, 150, 112};
            text(lx + 5, ry + 8, "<", left_hot ? kWhite : base_arrow);
            const float val_zone_w = rx - (lx + 18.0f);
            const float val_x = lx + 18.0f + std::max(0.0f, (val_zone_w - value.size() * 8.0f) / 2.0f);
            text(val_x, ry + 8, value, selected ? kWhite : Color{232, 222, 212});
            text(rx + 5, ry + 8, ">", right_hot ? kWhite : base_arrow);
        }

        // Scrollbar whenever the current page has more rows than fit.
        if (static_cast<int>(page.rows.size()) > vis) {
            const float track_x = kPanelW - kPad;
            const float track_h = vis * kRowH;
            const float thumb_h = std::max(14.0f, track_h * vis / page.rows.size());
            const float thumb_y = kRowY + (track_h - thumb_h) * scroll / std::max(1, static_cast<int>(page.rows.size()) - vis);
            fill({track_x, kRowY, 3, track_h}, kWhite, 28);
            fill({track_x, thumb_y, 3, thumb_h}, kSand, 180);
        }

        // Dedicated task strip so row descriptions stay readable during a 10-minute build.
        cancel_rect = {0, 0, 0, 0};
        if (hasTaskBar()) {
            fill({kPad - 4, kTaskBarY, kPanelW - 2 * kPad + 8, kTaskBarH}, kGold, 32);
            float text_right = kPanelW - kPad;
            if (build != nullptr) {
                cancel_rect = {kPanelW - kPad - 54, kTaskBarY + 2, 54, kTaskBarH - 4};
                fill(cancel_rect, hover_cancel ? Color{224, 96, 86} : Color{186, 68, 60});
                text(cancel_rect.x + 3, cancel_rect.y + 4, "CANCEL", kWhite);
                text_right = cancel_rect.x - 4;
            }
            const size_t max_bar = text_right > kPad ? static_cast<size_t>((text_right - kPad) / 8) : 0;
            const std::string bar = task_progress.empty() ? "Working..." : utf8Truncate(task_progress, max_bar);
            text(kPad, kTaskBarY + 6, bar, kSand);
        }

        // Transient notice, or the focused row's/page's description (two lines).
        fill({kPad, kInfoDividerY, kPanelW - 2 * kPad, 1}, kWhite, 36);
        const std::string info = !notice.empty() ? notice
            : in_page ? rowInfo(page.rows[row])
            : menu == kUpdatePage ? updateStatus() : page.info;
        const std::vector<std::string> lines = wrap(info);
        for (size_t i = 0; i < lines.size(); ++i) text(kPad, kInfoY + i * 12, lines[i], {216, 202, 188});
        SDL_RenderPresent(renderer);
    }
};

// Direction from every open gamepad's d-pad and left stick.
void heldDirection(int &dx, int &dy)
{
    dx = dy = 0;
    int count = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    for (int i = 0; ids != nullptr && i < count; ++i) {
        SDL_Gamepad *pad = SDL_GetGamepadFromID(ids[i]);
        if (pad == nullptr) continue;
        const int x = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX);
        const int y = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY);
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_UP) || y < -16000) dy = -1;
        else if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_DOWN) || y > 16000) dy = 1;
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_LEFT) || x < -16000) dx = -1;
        else if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_RIGHT) || x > 16000) dx = 1;
    }
    SDL_free(ids);
}

void closeAllGamepads()
{
    int count = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    for (int i = 0; ids != nullptr && i < count; ++i) {
        if (SDL_Gamepad *pad = SDL_GetGamepadFromID(ids[i])) SDL_CloseGamepad(pad);
    }
    SDL_free(ids);
}

} // namespace

int main(int argc, char **argv)
{
    const std::string root = argc > 1 ? argv[1] : ".";
    const std::string settings_path = root + "/private/launcher.json";
    Settings settings = loadSettings(settings_path);

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        std::fprintf(stderr, "launcher: SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }
    int primary_h = 720;
    if (const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(SDL_GetPrimaryDisplay()))
        primary_h = mode->h;
    if (settings.height == 0) settings.height = primary_h;

    const bool steam_mode = SDL_getenv("SteamTenfoot") != nullptr || SDL_getenv("SteamDeck") != nullptr;
    bool fullscreen = steam_mode;
    SDL_Window *window = nullptr;
    Launcher launcher;
    launcher.built = SDL_GetPathInfo((root + "/build/recomp-program/recomp_program_runner").c_str(), nullptr);
    launcher.updater_available = SDL_GetPathInfo((root + "/VERSION").c_str(), nullptr);
    launcher.gamepad_mode = steam_mode;
    launcher.root = root;
    launcher.game_source = settings.game_source;
    if (!SDL_CreateWindowAndRenderer("Dead or Alive 2 Ultimate", kWidth * 2, kHeight * 2,
            fullscreen ? SDL_WINDOW_FULLSCREEN : SDL_WINDOW_RESIZABLE, &window, &launcher.renderer)) {
        std::fprintf(stderr, "launcher: cannot open a window: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    launcher.window = window;
    launcher.arrow_cursor = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_DEFAULT);
    launcher.hand_cursor = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_POINTER);
    if (SDL_Surface *icon = SDL_LoadPNG((root + "/private/launcher-icon.png").c_str())) {
        SDL_SetWindowIcon(window, icon);
        SDL_DestroySurface(icon);
    }
    SDL_SetRenderLogicalPresentation(launcher.renderer, kWidth, kHeight, SDL_LOGICAL_PRESENTATION_INTEGER_SCALE);
    SDL_SetRenderVSync(launcher.renderer, 1);
    SDL_SetRenderDrawBlendMode(launcher.renderer, SDL_BLENDMODE_BLEND);
    for (const char *path : {"/private/launcher-background.png", "/tools/launcher-background.png"}) {
        if (SDL_Surface *picture = SDL_LoadPNG((root + path).c_str())) {
            launcher.background = SDL_CreateTextureFromSurface(launcher.renderer, picture);
            SDL_DestroySurface(picture);
            break;
        }
    }
    launcher.cross = loadGlyph(launcher.renderer, root, "playstation_button_color_cross");
    launcher.circle = loadGlyph(launcher.renderer, root, "playstation_button_color_circle");
    launcher.l1 = loadGlyph(launcher.renderer, root, "playstation_trigger_l1");
    launcher.r1 = loadGlyph(launcher.renderer, root, "playstation_trigger_r1");

    const auto nearestHeight = [](int h) {
        const int idx = static_cast<int>(std::upper_bound(std::begin(kHeights), std::end(kHeights), h) - std::begin(kHeights)) - 1;
        return std::max(0, idx);
    };
    launcher.defaults[RESOLUTION] = nearestHeight(primary_h);
    launcher.defaults[DISPLAY_MODE] = 1; // borderless
    launcher.defaults[MSAA] = static_cast<int>(std::size(kSamples)) - 1;
    launcher.defaults[SMAA] = 1;
    launcher.defaults[SHARPEN] = 0;
    launcher.defaults[AO] = 0;
    launcher.defaults[LIGHTING] = 0;
    launcher.defaults[WIDESCREEN] = 1; // 16:9
    launcher.defaults[SURROUND] = 0;
    launcher.defaults[HIT_VOICES] = 2; // normal
    launcher.defaults[SKIP_INTRO] = 0;
    launcher.defaults[UNLOCKS] = 0; // everything
    launcher.defaults[CPU_COSTUMES] = 0;
    launcher.defaults[FREE_CAMERA] = 0;
    launcher.defaults[DEDICATION] = 0; // show
    launcher.defaults[TEXTURE_DUMP] = 0;
    launcher.defaults[CHECK_UPDATES] = 1;

    launcher.choice[RESOLUTION] = nearestHeight(settings.height);
    launcher.choice[DISPLAY_MODE] = settings.display_mode == "windowed" ? 0 : settings.display_mode == "fullscreen" ? 2 : 1;
    launcher.choice[MSAA] = static_cast<int>(std::upper_bound(std::begin(kSamples), std::end(kSamples),
        std::max(settings.msaa, 1)) - std::begin(kSamples)) - 1;
    launcher.choice[SMAA] = settings.smaa ? 1 : 0;
    launcher.choice[LIGHTING] = settings.per_pixel_lighting ? 1 : 0;
    for (int i = 0; i < static_cast<int>(std::size(kSharpens)); ++i)
        if (settings.sharpen == kSharpens[i]) launcher.choice[SHARPEN] = i;
    launcher.choice[AO] = settings.ao ? 1 : 0;
    launcher.choice[WIDESCREEN] = 3; // a saved 21:9 "W:H"
    for (int i = 0; i < static_cast<int>(std::size(kScreens)); ++i)
        if (settings.screen == kScreens[i]) launcher.choice[WIDESCREEN] = i;
    launcher.choice[SURROUND] = settings.surround ? 1 : 0;
    launcher.choice[HIT_VOICES] = !settings.hit_voices ? 0
        : settings.hit_voice_volume == "quiet" ? 1 : settings.hit_voice_volume == "loud" ? 3 : 2;
    launcher.choice[SKIP_INTRO] = settings.skip_intro ? 1 : 0;
    launcher.choice[CHECK_UPDATES] = settings.check_updates ? 1 : 0;
    if (launcher.updater_available && settings.check_updates) launcher.startUpdate(true);
    launcher.choice[UNLOCKS] = settings.unlock_all ? 0 : 1;
    launcher.choice[CPU_COSTUMES] = settings.random_cpu_costumes ? 1 : 0;
    launcher.choice[FREE_CAMERA] = settings.free_camera ? 1 : 0;
    launcher.choice[DEDICATION] = settings.dedication ? 0 : 1;
    for (int i = 0; i < static_cast<int>(std::size(kDumps)); ++i)
        if (settings.texture_dump == kDumps[i]) launcher.choice[TEXTURE_DUMP] = i;
    launcher.row = launcher.built ? kPlayRow : kDiscRow;

    const Settings loaded = settings;
    const int shown_screen = launcher.choice[WIDESCREEN];

    int result = -1;
    int held_dx = 0, held_dy = 0;
    Uint64 next_repeat = 0;
    while (result < 0) {
        const bool focused = (SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS) != 0;
        SDL_Event event;
        while (result < 0 && SDL_PollEvent(&event)) {
            SDL_ConvertEventToRenderCoordinates(launcher.renderer, &event);
            switch (event.type) {
            case SDL_EVENT_QUIT:
                result = launcher.exitRequested();
                break;
            case SDL_EVENT_USER:
                launcher.useDisc(static_cast<char *>(event.user.data1));
                SDL_free(event.user.data1);
                break;
            case SDL_EVENT_DROP_FILE:
                launcher.useDisc(event.drop.data);
                break;
            case SDL_EVENT_GAMEPAD_ADDED:
                SDL_OpenGamepad(event.gdevice.which);
                break;
            case SDL_EVENT_GAMEPAD_REMOVED:
                if (SDL_Gamepad *pad = SDL_GetGamepadFromID(event.gdevice.which)) SDL_CloseGamepad(pad);
                break;
            case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
                if (!focused) break;
                launcher.gamepad_mode = true;
                launcher.clearNotice();
                if (event.gbutton.button == SDL_GAMEPAD_BUTTON_SOUTH) result = launcher.accept();
                else if (event.gbutton.button == SDL_GAMEPAD_BUTTON_START) result = launcher.play();
                else if (event.gbutton.button == SDL_GAMEPAD_BUTTON_EAST || event.gbutton.button == SDL_GAMEPAD_BUTTON_BACK)
                    result = launcher.back(true);
                else if (event.gbutton.button == SDL_GAMEPAD_BUTTON_LEFT_SHOULDER) launcher.switchPage(-1);
                else if (event.gbutton.button == SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER) launcher.switchPage(1);
                break;
            case SDL_EVENT_KEY_DOWN: {
                launcher.gamepad_mode = false;
                launcher.clearNotice();
                const SDL_Keymod mods = event.key.mod;
                const bool no_mod = (mods & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI)) == 0;
                if (event.key.key == SDLK_F11 || (event.key.key == SDLK_RETURN && (mods & SDL_KMOD_ALT) != 0)) {
                    fullscreen = !fullscreen;
                    SDL_SetWindowFullscreen(window, fullscreen);
                    break;
                }
                if (event.key.key == SDLK_F5 || (event.key.key == SDLK_RETURN && (mods & SDL_KMOD_CTRL) != 0)) {
                    result = launcher.play();
                    break;
                }
                if (event.key.key == SDLK_TAB && no_mod) {
                    launcher.switchPage((mods & SDL_KMOD_SHIFT) != 0 ? -1 : 1);
                    break;
                }
                switch (event.key.key) {
                case SDLK_UP: launcher.move(0, -1); break;
                case SDLK_W: if (no_mod) launcher.move(0, -1); break;
                case SDLK_DOWN: launcher.move(0, 1); break;
                case SDLK_S: if (no_mod) launcher.move(0, 1); break;
                case SDLK_LEFT: launcher.move(-1, 0); break;
                case SDLK_A: if (no_mod) launcher.move(-1, 0); break;
                case SDLK_RIGHT: launcher.move(1, 0); break;
                case SDLK_D: if (no_mod) launcher.move(1, 0); break;
                case SDLK_Q: if (no_mod) launcher.switchPage(-1); break;
                case SDLK_PAGEUP: launcher.switchPage(-1); break;
                case SDLK_E: if (no_mod) launcher.switchPage(1); break;
                case SDLK_PAGEDOWN: launcher.switchPage(1); break;
                case SDLK_RETURN:
                case SDLK_SPACE: result = launcher.accept(); break;
                case SDLK_ESCAPE: result = launcher.back(true); break;
                case SDLK_BACKSPACE: result = launcher.back(false); break;
                default: break;
                }
                break;
            }
            case SDL_EVENT_WINDOW_MOUSE_LEAVE:
                launcher.hover_tab = -1;
                launcher.hover_arrow_row = -1;
                launcher.hover_arrow_dir = 0;
                launcher.hover_cancel = false;
                launcher.setHandCursor(false);
                break;
            case SDL_EVENT_MOUSE_MOTION: {
                const float mx = event.motion.x, my = event.motion.y;
                const int m = hitTab(mx, my);
                const int i = launcher.hitRow(mx, my);
                const int dir = launcher.hitArrowDir(i, mx);
                const bool over_cancel = launcher.cancel_rect.w > 0 && mx >= launcher.cancel_rect.x && mx < launcher.cancel_rect.x + launcher.cancel_rect.w
                    && my >= launcher.cancel_rect.y && my < launcher.cancel_rect.y + launcher.cancel_rect.h;
                // Hovering a tab highlights it without stealing the active page.
                launcher.hover_tab = m;
                launcher.hover_arrow_row = i;
                launcher.hover_arrow_dir = dir;
                launcher.hover_cancel = over_cancel;
                if (i >= 0) { launcher.in_page = true; launcher.row = i; }
                launcher.setHandCursor(m >= 0 || i >= 0 || over_cancel);
                break;
            }
            case SDL_EVENT_MOUSE_WHEEL: {
                if (static_cast<int>(launcher.rows().size()) > launcher.visibleRows()) {
                    const int max_scroll = static_cast<int>(launcher.rows().size()) - launcher.visibleRows();
                    launcher.scroll = std::clamp(launcher.scroll + (event.wheel.y > 0 ? -1 : 1), 0, max_scroll);
                }
                break;
            }
            case SDL_EVENT_MOUSE_BUTTON_DOWN: {
                if (event.button.button != SDL_BUTTON_LEFT) break; // Right-click never closes the launcher.
                launcher.gamepad_mode = false;
                launcher.clearNotice();
                const float x = event.button.x, y = event.button.y;
                if (launcher.cancel_rect.w > 0 && x >= launcher.cancel_rect.x && x < launcher.cancel_rect.x + launcher.cancel_rect.w
                    && y >= launcher.cancel_rect.y && y < launcher.cancel_rect.y + launcher.cancel_rect.h) {
                    launcher.stopBuild();
                    launcher.notice = "Build cancelled";
                    break;
                }
                const int m = hitTab(x, y);
                if (m >= 0) {
                    if (m != launcher.menu) {
                        launcher.menu = m;
                        launcher.row = 0;
                        launcher.scroll = 0;
                        launcher.reset_armed_page = -1;
                    }
                    launcher.in_page = true;
                    break;
                }
                const int i = launcher.hitRow(x, y);
                if (i < 0) break;
                launcher.in_page = true;
                launcher.row = i;
                const int item = launcher.rows()[i];
                if (Launcher::isButton(item)) {
                    result = launcher.activate(item);
                } else {
                    const int dir = launcher.hitArrowDir(i, x);
                    launcher.change(item, dir != 0 ? dir : 1);
                }
                break;
            }
            default:
                break;
            }
        }

        // D-pad and stick: only while the launcher window has focus so background gameplay never controls it.
        int dx = 0, dy = 0;
        if (focused) heldDirection(dx, dy);
        if (dx != 0) dy = 0;
        const Uint64 now = SDL_GetTicks();
        if (dx != held_dx || dy != held_dy) {
            held_dx = dx;
            held_dy = dy;
            next_repeat = now + 350;
            if (dx || dy) {
                launcher.gamepad_mode = true;
                launcher.clearNotice();
                launcher.move(dx, dy);
            }
        } else if ((dx || dy) && now >= next_repeat) {
            next_repeat = now + 120;
            launcher.gamepad_mode = true;
            launcher.move(dx, dy);
        }
        launcher.pollUpdate();
        launcher.pollBuild();
        if (result < 0) launcher.draw();
    }

    // Settings hold after a plain exit too, so the game plays with them later.
    {
        settings.height = kHeights[launcher.choice[RESOLUTION]];
        settings.display_mode = kDisplayModes[launcher.choice[DISPLAY_MODE]];
        settings.msaa = kSamples[launcher.choice[MSAA]];
        settings.smaa = launcher.choice[SMAA] != 0;
        settings.sharpen = kSharpens[launcher.choice[SHARPEN]];
        settings.ao = launcher.choice[AO] != 0;
        settings.per_pixel_lighting = launcher.choice[LIGHTING] != 0;
        settings.screen = kScreens[launcher.choice[WIDESCREEN]];
        if (launcher.choice[WIDESCREEN] == 3) {
            const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(SDL_GetPrimaryDisplay());
            settings.screen = mode != nullptr && mode->w * 9 > mode->h * 16 && mode->w < mode->h * 3
                ? std::to_string(mode->w) + ":" + std::to_string(mode->h) : "64:27";
        }
        settings.surround = launcher.choice[SURROUND] != 0;
        settings.hit_voices = launcher.choice[HIT_VOICES] != 0;
        if (settings.hit_voices) {
            settings.hit_voice_volume = launcher.choice[HIT_VOICES] == 1 ? "quiet"
                : launcher.choice[HIT_VOICES] == 3 ? "loud" : "normal";
        }
        settings.skip_intro = launcher.choice[SKIP_INTRO] != 0;
        settings.check_updates = launcher.choice[CHECK_UPDATES] != 0;
        settings.unlock_all = launcher.choice[UNLOCKS] == 0;
        settings.random_cpu_costumes = launcher.choice[CPU_COSTUMES] != 0;
        settings.free_camera = launcher.choice[FREE_CAMERA] != 0;
        settings.dedication = launcher.choice[DEDICATION] == 0;
        settings.texture_dump = kDumps[launcher.choice[TEXTURE_DUMP]];
        settings.game_source = launcher.game_source;
        if (result != 0 && launcher.choice[WIDESCREEN] == shown_screen) settings.screen = loaded.screen;
        if (!saveSettings(settings_path, settings)) {
            std::fprintf(stderr, "launcher: cannot write %s\n", settings_path.c_str());
            if (result == 0) result = 1;
        }
    }
    closeAllGamepads();
    if (launcher.arrow_cursor != nullptr) SDL_DestroyCursor(launcher.arrow_cursor);
    if (launcher.hand_cursor != nullptr) SDL_DestroyCursor(launcher.hand_cursor);
    SDL_DestroyTexture(launcher.background);
    for (SDL_Texture *glyph : {launcher.cross, launcher.circle, launcher.l1, launcher.r1})
        if (glyph != nullptr) SDL_DestroyTexture(glyph);
    launcher.stopBuild();
    if (launcher.update != nullptr) {
        SDL_KillProcess(launcher.update, true);
        SDL_WaitProcess(launcher.update, true, nullptr);
        SDL_DestroyProcess(launcher.update);
    }
    SDL_DestroyRenderer(launcher.renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return result;
}
