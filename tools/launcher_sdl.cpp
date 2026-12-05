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
// Sidebar rail + grouped workspace layout, mirroring tools/launcher.cs and tools/launcher_macos.swift.
constexpr float kTopH = 26, kRailW = 136;
constexpr float kContentX = kRailW + 16, kContentRight = kWidth - 16, kContentW = kContentRight - kContentX;
constexpr float kHeaderY = kTopH + 8, kListTopY = kTopH + 46;
constexpr float kGameHeroH = 134, kGameListTopY = kHeaderY + kGameHeroH + 12;
constexpr float kFooterY = kHeight - 38, kFooterH = 38;
constexpr float kTaskBarH = 22, kTaskBarY = kFooterY - kTaskBarH - 6;
constexpr float kRowH = 24, kRowGap = 2, kGameRowH = 30, kSectionH = 16, kSectionGap = 8;
constexpr const char *kDiscordUrl = "https://discord.gg/56TGGxZnE3";

const int kHeights[] = {480, 720, 1080, 1440, 2160};
const int kSamples[] = {1, 2, 4, 8};
const char *const kScreens[] = {"4:3", "16:9", "16:10", "21:9", "32:9"};
const char *const kSharpens[] = {"off", "low", "medium", "high"};
const char *const kDumps[] = {"off", "png", "dds"};
const char *const kDisplayModes[] = {"windowed", "borderless", "fullscreen"};
const int kFpsValues[] = {60, 120, 180, 240};
const char *const kSharpenLabels[] = {"Off", "Low", "Medium", "High"};
const char *const kDumpLabels[] = {"Off", "PNG", "DDS"};
const char *const kDisplayLabels[] = {"Windowed", "Borderless", "Fullscreen"};
const char *const kHitVoiceLabels[] = {"Off", "Quiet", "Normal", "Loud"};
const char *const kKeyboardPortLabels[] = {"P1", "P2", "P3", "P4"};

enum Item {
    RESOLUTION, DISPLAY_MODE, MSAA, SMAA, SHARPEN, AO, LIGHTING, WIDESCREEN, FPS,
    SURROUND, HIT_VOICES,
    SKIP_INTRO, UNLOCKS, CPU_COSTUMES, FREE_CAMERA, DEDICATION, TEXTURE_DUMP, KEYBOARD_PORT,
    UPDATE, CHECK_UPDATES,
    CHOOSE_ISO, BUILD, PLAY,
    ITEM_COUNT
};
// One row per Item, in Item order: label, option count, toggle flag, optional section heading, and description.
struct Row { const char *label; int count; bool is_toggle; const char *section; const char *info; };
const Row kRows[] = {
    {"Resolution", static_cast<int>(std::size(kHeights)), false, "Display", "Sets the render height; width follows the aspect ratio"},
    {"Display Mode", static_cast<int>(std::size(kDisplayModes)), false, nullptr, "Windowed, borderless fullscreen, or exclusive fullscreen"},
    {"MSAA", static_cast<int>(std::size(kSamples)), false, "Image Quality", "Smooths polygon edges, up to SDL_GPU's 8x"},
    {"SMAA", 2, true, nullptr, "Applies SMAA Ultra post-process anti-aliasing after MSAA"},
    {"Sharpening", static_cast<int>(std::size(kSharpens)), false, nullptr, "Sharpens the picture with AMD FidelityFX CAS"},
    {"Ambient Occlusion", 2, true, nullptr, "Darkens creases and contact areas; Off leaves original look"},
    {"Lighting", 2, false, nullptr, "Lights characters and stages per pixel; changes Xbox look"},
    {"Aspect Ratio", static_cast<int>(std::size(kScreens)), false, nullptr, "Widescreen widens the camera; 16:9 menus keep their shape"},
    {"Frame Rate", static_cast<int>(std::size(kFpsValues)), false, nullptr, "Presenter frame interpolation; 60 keeps original pacing, netplay-safe"},
    {"Output", 2, false, "Sound", "5.1 plays the game's native surround mix"},
    {"Hit Voices", static_cast<int>(std::size(kHitVoiceLabels)), false, "DOA4 Hit Voices", "Imported DOA4 hit grunts and KO voices; offline only"},
    {"Intro Movies", 2, false, "Experience", "Skip jumps straight to the title screen at boot"},
    {"Unlocks", 2, false, nullptr, "Earn offers profile-earned items; Everything never saves"},
    {"CPU Costumes", 2, false, nullptr, "Random dresses CPU opponents in any unlocked costume"},
    {"Free Camera", 2, true, "Tools", "In game, press F1 or click the right stick to fly"},
    {"Dedication Card", 2, false, nullptr, "Shows a memorial card before the staff roll"},
    {"Texture Dump", static_cast<int>(std::size(kDumps)), false, nullptr, "Writes textures once to textures/dumps for editing"},
    {"Keyboard Player", 4, false, "Controls", "Which player port the keyboard controls when a controller is also plugged in"},
    {"Release Check", 1, false, "Release Updates", "Checks GitHub for a newer release and installs it"},
    {"Check at Startup", 2, true, nullptr, "Looks for a newer release when the launcher opens"},
    {"Disc 2 ISO", 1, false, nullptr, ""}, // its information is the build status
    {"Build Game", 1, false, nullptr, "Builds the game from your Disc 2 ISO (~10 minutes)"},
    {"Start Game", 1, false, nullptr, "Saves settings and launches the game (F5 or Start)"},
};
static_assert(std::size(kRows) == ITEM_COUNT, "kRows needs one row per Item");

struct Page { const char *name, *info; bool has_defaults; std::vector<int> rows; };
const Page kPages[] = {
    {"Game", "Starts the game, or builds it from your own Disc 2 ISO", false, {PLAY, CHOOSE_ISO, BUILD}},
    {"Video", "Display, frame rate, anti-aliasing, post-processing, and aspect ratio", true,
        {RESOLUTION, DISPLAY_MODE, WIDESCREEN, FPS, MSAA, SMAA, SHARPEN, AO, LIGHTING}},
    {"Audio", "Surround output and imported DOA4 hit voice volume", true,
        {SURROUND, HIT_VOICES}},
    {"Gameplay", "Boot behavior, unlocks, costumes, free camera, dumps, and keyboard", true,
        {SKIP_INTRO, UNLOCKS, CPU_COSTUMES, DEDICATION, FREE_CAMERA, TEXTURE_DUMP, KEYBOARD_PORT}},
    {"Updates", "Checks GitHub for a newer release and installs it", true, {UPDATE, CHECK_UPDATES}},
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
    int fps = 60; // 60, 120, 180 or 240
    bool surround = false;
    bool hit_voices = true;
    std::string hit_voice_volume = "normal"; // "quiet", "normal" or "loud"
    bool skip_intro = false;
    bool check_updates = true;
    bool unlock_all = true;
    bool random_cpu_costumes = false;
    bool free_camera = false;
    bool dedication = true;
    int keyboard_port = 0;
    std::string texture_dump = "off"; // "off", "png" or "dds"
    std::string game_source; // the Disc 2 ISO the GAME page builds from, shared with the Windows launcher's key
};

struct Color { Uint8 r, g, b; };
constexpr Color kDark{26, 19, 13}, kWhite{243, 236, 228}, kSoft{206, 196, 187};
constexpr Color kMuted{158, 147, 137}, kGold{229, 181, 123}, kGoldHover{240, 198, 145};
constexpr Color kBar{14, 12, 11}, kRail{18, 15, 14}, kReady{107, 203, 139};
constexpr Color kDanger{201, 77, 69}, kDangerHover{222, 95, 86};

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
    settings.fps = entryInt(entries, "fps", 60);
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
    const int kb_port = entryInt(entries, "keyboardPort", 0);
    settings.keyboard_port = kb_port >= 0 && kb_port < 4 ? kb_port : 0;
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
    put("fps", std::to_string(settings.fps));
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
    put("keyboardPort", std::to_string(settings.keyboard_port & 3));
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

bool pointInRect(float x, float y, const SDL_FRect &r)
{
    return r.w > 0 && r.h > 0 && x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

// Word-wraps text into the footer area's two lines; anything longer ends in "...".
std::vector<std::string> wrap(const std::string &value, float max_px)
{
    const size_t width = max_px > 40.0f ? static_cast<size_t>(max_px / 8.0f) : 5;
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
    int menu = kGamePage, row = 0;
    float scroll_px = 0, max_scroll_px = 0;
    int hover_tab = -1, hover_row = -1, hover_seg = -1;
    bool hover_cancel = false, hover_play = false, hover_reset = false, hover_discord = false;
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
    SDL_FRect tab_rects[kPageCount] = {};
    SDL_FRect cancel_rect{0, 0, 0, 0}, play_rect{0, 0, 0, 0}, reset_rect{0, 0, 0, 0}, discord_rect{0, 0, 0, 0};
    std::vector<SDL_FRect> row_rects;
    std::vector<std::vector<SDL_FRect>> seg_rects;

    const std::vector<int> &rows() const { return kPages[menu].rows; }
    bool hasTaskBar() const { return build != nullptr || installing; }
    float listStartY() const { return menu == kGamePage ? kGameListTopY : kListTopY; }
    float listBottom() const { return hasTaskBar() ? kTaskBarY - 4 : kFooterY - 6; }
    float currentRowH() const { return menu == kGamePage ? kGameRowH : kRowH; }

    void computeRowLayout(std::vector<float> &y_tops, float &total_h) const
    {
        const auto &r = rows();
        y_tops.resize(r.size());
        float y = 0;
        const float rh = currentRowH();
        for (size_t i = 0; i < r.size(); ++i) {
            if (kRows[r[i]].section != nullptr) {
                if (i > 0) y += kSectionGap;
                y += kSectionH;
            }
            y_tops[i] = y;
            y += rh + kRowGap;
        }
        total_h = y;
    }

    void clampScroll()
    {
        const auto &r = rows();
        if (r.empty()) { row = 0; scroll_px = 0; max_scroll_px = 0; return; }
        row = std::clamp(row, 0, static_cast<int>(r.size()) - 1);
        std::vector<float> y_tops;
        float total_h = 0;
        computeRowLayout(y_tops, total_h);
        const float view_h = std::max(30.0f, listBottom() - listStartY());
        max_scroll_px = std::max(0.0f, total_h - view_h);
        float row_top = y_tops[row];
        if (kRows[r[row]].section != nullptr) row_top = std::max(0.0f, row_top - kSectionH);
        const float row_bot = y_tops[row] + currentRowH();
        if (row_top < scroll_px) scroll_px = row_top;
        else if (row_bot > scroll_px + view_h) scroll_px = row_bot - view_h;
        scroll_px = std::clamp(scroll_px, 0.0f, max_scroll_px);
    }

    int hitTab(float x, float y) const
    {
        for (int m = 0; m < kPageCount; ++m)
            if (pointInRect(x, y, tab_rects[m])) return m;
        return -1;
    }

    int hitRow(float x, float y) const
    {
        if (y < listStartY() || y >= listBottom()) return -1;
        for (size_t i = 0; i < row_rects.size(); ++i)
            if (pointInRect(x, y, row_rects[i])) return static_cast<int>(i);
        return -1;
    }

    int hitSeg(int row_idx, float x, float y) const
    {
        if (row_idx < 0 || row_idx >= static_cast<int>(seg_rects.size())) return -1;
        for (size_t s = 0; s < seg_rects[row_idx].size(); ++s)
            if (pointInRect(x, y, seg_rects[row_idx][s])) return static_cast<int>(s);
        return -1;
    }

    static std::string choiceText(int item, int value)
    {
        switch (item) {
        case RESOLUTION: return std::to_string(kHeights[value]) + "p";
        case DISPLAY_MODE: return kDisplayLabels[value];
        case MSAA: return kSamples[value] == 1 ? "Off" : std::to_string(kSamples[value]) + "x";
        case SHARPEN: return kSharpenLabels[value];
        case AO: return value ? "On" : "Off";
        case LIGHTING: return value ? "Per-pixel" : "Original";
        case WIDESCREEN: return kScreens[value];
        case FPS: return std::to_string(kFpsValues[value]) + " fps";
        case SURROUND: return value ? "5.1" : "Stereo";
        case HIT_VOICES: return kHitVoiceLabels[value];
        case SKIP_INTRO: return value ? "Skip" : "Play";
        case UNLOCKS: return value ? "Earn" : "Everything";
        case CPU_COSTUMES: return value ? "Random" : "Default";
        case DEDICATION: return value ? "Hide" : "Show";
        case TEXTURE_DUMP: return kDumpLabels[value];
        case KEYBOARD_PORT: return kKeyboardPortLabels[value & 3];
        default: return value ? "On" : "Off";
        }
    }

    std::string valueText(int item) const
    {
        if (item == UPDATE) return update != nullptr ? "Working" : pending.empty() ? "Check" : "Install";
        if (item == CHOOSE_ISO) return "Choose ISO";
        if (item == BUILD) return build != nullptr ? "Cancel" : built ? "Rebuild" : "Build";
        if (item == PLAY) return "Launch";
        return choiceText(item, choice[item]);
    }

    std::string rowDetail(int item) const
    {
        if (item == CHOOSE_ISO) {
            if (game_source.empty()) return "No ISO selected";
            const size_t slash = game_source.find_last_of('/');
            return slash == std::string::npos ? game_source : game_source.substr(slash + 1);
        }
        if (item == BUILD) return built ? "Built and ready" : "Not built yet";
        if (item == UPDATE) {
            if (!pending.empty()) return "v" + pending + " available";
            return updater_available ? "Up to date" : "Source checkout";
        }
        return "";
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
        const bool will_install = !pending.empty();
        quiet = quietly;
        const std::string script = root + "/tools/update.py";
        std::string python = root + "/private/venv/bin/python3";
        if (!SDL_GetPathInfo(python.c_str(), nullptr)) python = "python3";
        const char *args[] = {python.c_str(), script.c_str(), will_install ? "install" : "check", nullptr};
        update = SDL_CreateProcess(args, true);
        installing = update != nullptr && will_install;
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
        scroll_px = 0;
        notice = "Wait for the update to finish";
        return true;
    }

    static bool isButton(int item)
    {
        return item == UPDATE || item == CHOOSE_ISO || item == BUILD || item == PLAY;
    }

    void resetCurrentPage()
    {
        if (!kPages[menu].has_defaults) return;
        const Uint64 now = SDL_GetTicks();
        if (reset_armed_page == menu && now < reset_armed_until) {
            for (int r : rows()) if (!isButton(r)) choice[r] = defaults[r];
            reset_armed_page = -1;
            notice = std::string("Defaults restored on ") + kPages[menu].name;
        } else {
            reset_armed_page = menu;
            reset_armed_until = now + 4000;
            notice = std::string("Click Confirm Reset? again to restore defaults on ") + kPages[menu].name;
        }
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
        return -1;
    }

    int pressPrimaryCta()
    {
        if (waitForInstall()) return -1;
        if (build != nullptr) { notice = "Wait for the build to finish"; return -1; }
        if (built) return play();
        if (!game_source.empty()) { menu = kGamePage; in_page = true; row = kBuildRow; scroll_px = 0; startBuild(); return -1; }
        menu = kGamePage; in_page = true; row = kDiscRow; scroll_px = 0;
        chooseDisc();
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
            scroll_px = 0;
            return;
        }
        game_source = path;
        menu = kGamePage;
        in_page = true;
        row = kBuildRow;
        scroll_px = 0;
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
            notice = "Build complete. Choose Play (or press F5) to start";
            if (menu == kGamePage) { in_page = true; row = kPlayRow; scroll_px = 0; }
        } else {
            const std::string tail = logTail();
            const std::string head = tail.rfind("Build failed", 0) == 0 ? tail : "Build failed: " + tail;
            notice = utf8Truncate(head, 48) + " (see private/build.log)";
            if (menu == kGamePage) { in_page = true; row = kBuildRow; scroll_px = 0; }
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
            scroll_px = 0;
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
            if (dx != 0) { menu = wrapIndex(menu + dx, kPageCount); row = 0; scroll_px = 0; hover_row = -1; hover_seg = -1; reset_armed_page = -1; }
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
        scroll_px = 0;
        hover_row = -1;
        hover_seg = -1;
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

    void draw()
    {
        SDL_SetRenderDrawColor(renderer, 16, 13, 12, 255);
        SDL_RenderClear(renderer);
        if (background != nullptr) SDL_RenderTexture(renderer, background, nullptr, nullptr);
        // Soft dark scrim across right workspace so text stays crisp over the backdrop.
        fill({kRailW, kTopH, kWidth - kRailW, kHeight - kTopH}, {16, 13, 12}, 228);

        // Left navigation rail.
        fill({0, kTopH, kRailW, kHeight - kTopH}, kRail, 248);
        fill({kRailW, kTopH, 1, kHeight - kTopH}, kWhite, 22);

        // Slim top status bar.
        fill({0, 0, kWidth, kTopH}, kBar, 250);
        fill({0, kTopH, kWidth, 1}, kWhite, 22);
        text(12, (kTopH - 8) / 2, "DEAD OR ALIVE 2 ULTIMATE", kSoft);
        const float dot_x = 12 + 24 * 8 + 12;
        fill({dot_x, kTopH / 2 - 3, 6, 6}, !pending.empty() ? kGold : (built ? kReady : kGold));
        const std::string top_status = !pending.empty() ? "Update available" : (built ? "Ready to play" : "Not built yet");
        text(dot_x + 10, (kTopH - 8) / 2, top_status, kMuted);

        // Left navigation items.
        float ny = kTopH + 12;
        for (int m = 0; m < kPageCount; ++m) {
            const SDL_FRect nr{8, ny, kRailW - 16, 26};
            tab_rects[m] = nr;
            const bool active = m == menu, hovered = m == hover_tab;
            if (active) {
                fill(nr, kGold, in_page ? 30 : 58);
                outline(nr, kGold, in_page ? 90 : 230);
            } else if (hovered) {
                fill(nr, kWhite, 16);
            }
            text(nr.x + 10, nr.y + 9, kPages[m].name, active || hovered ? kWhite : kSoft);
            if (active || (m == kUpdatePage && !pending.empty()))
                fill({nr.x + nr.w - 12, nr.y + nr.h / 2 - 2, 4, 4}, kGold);
            ny += 30;
        }

        // Bottom pinned Play CTA + quiet Discord link.
        fill({10, kHeight - 76, kRailW - 20, 1}, kWhite, 20);
        play_rect = {8, kHeight - 68, kRailW - 16, 30};
        const bool can_play = built && build == nullptr && !installing;
        const bool primary_gold = can_play || (!built && !game_source.empty() && build == nullptr);
        fill(play_rect, primary_gold ? (hover_play ? kGoldHover : kGold) : kWhite, primary_gold ? 255 : (hover_play ? 28 : 16));
        if (!primary_gold) outline(play_rect, kWhite, 42);
        const std::string cta = build != nullptr ? "Working..." : built ? (gamepad_mode ? "PLAY" : "PLAY (F5)") : (game_source.empty() ? "Choose ISO" : "Build Game");
        text(play_rect.x + (play_rect.w - cta.size() * 8.0f) / 2.0f, play_rect.y + 11, cta, primary_gold ? kDark : kWhite);

        discord_rect = {8, kHeight - 32, kRailW - 16, 22};
        if (hover_discord) fill(discord_rect, {88, 101, 242}, 52);
        text(discord_rect.x + 10, discord_rect.y + 7, "Join Discord", hover_discord ? kWhite : kMuted);

        // Right workspace header or Game hero banner.
        const Page &page = kPages[menu];
        reset_rect = {0, 0, 0, 0};
        if (menu == kGamePage) {
            const SDL_FRect hero{kContentX, kHeaderY, kContentW, kGameHeroH};
            const SDL_Rect hero_clip{static_cast<int>(hero.x), static_cast<int>(hero.y), static_cast<int>(hero.w), static_cast<int>(hero.h)};
            SDL_SetRenderClipRect(renderer, &hero_clip);
            if (background != nullptr) {
                float bw = 0, bh = 0;
                SDL_GetTextureSize(background, &bw, &bh);
                const SDL_FRect src{bw * 0.25f, bh * 0.05f, bw * 0.75f, bh * 0.52f};
                SDL_RenderTexture(renderer, background, &src, &hero);
            }
            for (float y = hero.y; y < hero.y + hero.h; y += 2) {
                const float t = (y - hero.y) / hero.h;
                const Uint8 a = static_cast<Uint8>(t < 0.5f ? 24 + t * 120 : 84 + (t - 0.5f) * 310);
                fill({hero.x, y, hero.w, 2}, {14, 11, 10}, a);
            }
            // Iconic brushed-silver title emblem in upper-right of the hero banner.
            const float logo_right = hero.x + hero.w - 14;
            chrome(logo_right - 24 - 8 - 13 * 12, hero.y + 18, "DEAD OR ALIVE", 1.5f);
            chrome(logo_right - 24, hero.y + 10, "2", 3.0f);
            chrome(logo_right - 8 * 12, hero.y + 38, "ULTIMATE", 1.5f);

            const std::string hero_title = built ? "Ready to Fight" : "Build Required";
            const std::string summary = choiceText(RESOLUTION, choice[RESOLUTION]) + " - "
                + choiceText(DISPLAY_MODE, choice[DISPLAY_MODE]) + " - "
                + choiceText(WIDESCREEN, choice[WIDESCREEN]) + " - "
                + choiceText(SURROUND, choice[SURROUND]);
            text(hero.x + 14, hero.y + hero.h - 36, hero_title, kWhite, 1.5f);
            text(hero.x + 14, hero.y + hero.h - 18, built ? summary : utf8Truncate(buildStatus(), 55), kSoft);
            SDL_SetRenderClipRect(renderer, nullptr);
            outline(hero, kWhite, 34);
        } else {
            text(kContentX, kHeaderY, page.name, kWhite, 2.0f);
            const std::string sub = menu == kUpdatePage ? updateStatus() : page.info;
            const size_t max_sub = static_cast<size_t>((page.has_defaults ? kContentW - 126 : kContentW) / 8.0f);
            text(kContentX, kHeaderY + 20, utf8Truncate(sub, max_sub), kMuted);
            if (page.has_defaults) {
                const bool armed = reset_armed_page == menu && SDL_GetTicks() < reset_armed_until;
                const std::string rlabel = armed ? "Confirm Reset?" : "Reset Defaults";
                const float rw = static_cast<float>(rlabel.size() * 8 + 16);
                reset_rect = {kContentRight - rw, kHeaderY + 2, rw, 20};
                fill(reset_rect, armed ? kGold : kWhite, armed ? 56 : (hover_reset ? 26 : 14));
                outline(reset_rect, armed ? kGold : kWhite, armed ? 220 : (hover_reset ? 64 : 28));
                text(reset_rect.x + 8, reset_rect.y + 6, rlabel, armed ? kGold : (hover_reset ? kWhite : kSoft));
            }
            fill({kContentX, kListTopY - 4, kContentW, 1}, kWhite, 22);
        }

        // Scrollable grouped rows list.
        clampScroll();
        const auto &r = rows();
        std::vector<float> y_tops;
        float total_h = 0;
        computeRowLayout(y_tops, total_h);
        const float list_top = listStartY(), list_bot = listBottom(), rh = currentRowH();
        const bool has_scroll = max_scroll_px > 1.0f;
        const float list_right = has_scroll ? kContentRight - 10 : kContentRight;
        row_rects.assign(r.size(), {0, 0, 0, 0});
        seg_rects.assign(r.size(), {});

        const SDL_Rect list_clip{static_cast<int>(kContentX - 2), static_cast<int>(list_top),
                                 static_cast<int>(kContentW + 4), static_cast<int>(std::max(1.0f, list_bot - list_top))};
        SDL_SetRenderClipRect(renderer, &list_clip);
        for (size_t i = 0; i < r.size(); ++i) {
            const int item = r[i];
            const float ry = list_top + y_tops[i] - scroll_px;
            if (kRows[item].section != nullptr) {
                const float sy = ry - kSectionH;
                if (sy + kSectionH >= list_top && sy <= list_bot) {
                    const char *sec = kRows[item].section;
                    const float sw = static_cast<float>(SDL_strlen(sec) * 8);
                    text(kContentX + 2, sy + 4, sec, kMuted);
                    fill({kContentX + sw + 10, sy + 8, std::max(0.0f, list_right - (kContentX + sw + 10)), 1}, kWhite, 20);
                }
            }
            if (ry + rh < list_top || ry > list_bot) continue;

            const SDL_FRect rr{kContentX, ry, list_right - kContentX, rh};
            row_rects[i] = rr;
            const bool selected = in_page && static_cast<int>(i) == row;
            const bool hovered = static_cast<int>(i) == hover_row;
            if (selected) {
                fill(rr, kGold, 26);
                outline(rr, kGold, 80);
            } else if (hovered) {
                fill(rr, kWhite, 12);
            }

            text(rr.x + 8, rr.y + (rr.h - 8) / 2.0f, kRows[item].label, selected ? kWhite : kSoft);

            if (isButton(item)) {
                const std::string verb = valueText(item);
                const float bw = std::max(72.0f, static_cast<float>(verb.size() * 8 + 16));
                const SDL_FRect btn{rr.x + rr.w - bw - 6, rr.y + (rr.h - 18) / 2.0f, bw, 18};
                seg_rects[i] = {btn};
                const bool cancel_style = item == BUILD && build != nullptr;
                fill(btn, cancel_style ? (hovered ? kDangerHover : kDanger) : (hovered ? kGold : kWhite),
                    cancel_style ? 255 : (hovered ? 44 : (selected ? 28 : 16)));
                outline(btn, cancel_style ? kDanger : (hovered ? kGold : kWhite), cancel_style ? 255 : (hovered ? 160 : 38));
                text(btn.x + (btn.w - verb.size() * 8.0f) / 2.0f, btn.y + 5, verb, kWhite);
                const std::string detail = rowDetail(item);
                if (!detail.empty()) {
                    const float avail = std::max(0.0f, btn.x - (rr.x + 128) - 10);
                    const std::string shown = utf8Truncate(detail, static_cast<size_t>(avail / 8.0f));
                    text(btn.x - shown.size() * 8.0f - 10, rr.y + (rr.h - 8) / 2.0f, shown, kMuted);
                }
            } else if (kRows[item].is_toggle) {
                const bool on = choice[item] != 0;
                const SDL_FRect track{rr.x + rr.w - 38, rr.y + (rr.h - 14) / 2.0f, 32, 14};
                seg_rects[i] = {track};
                const char *lbl = on ? "On" : "Off";
                text(track.x - SDL_strlen(lbl) * 8 - 8, rr.y + (rr.h - 8) / 2.0f, lbl, on ? kGold : kMuted);
                fill(track, on ? kGold : kWhite, on ? 255 : 22);
                outline(track, on ? kGold : kWhite, on ? 255 : 50);
                const float kx = on ? track.x + track.w - 12 : track.x + 2;
                fill({kx, track.y + 2, 10, 10}, on ? kDark : kWhite);
            } else {
                const int n = kRows[item].count;
                std::vector<float> sws(n);
                float total_w = 0;
                for (int s = 0; s < n; ++s) {
                    const std::string label = choiceText(item, s);
                    sws[s] = std::max(34.0f, static_cast<float>(label.size() * 8 + 10));
                    total_w += sws[s];
                }
                const float tray_h = 18, tray_x = rr.x + rr.w - total_w - 6, tray_y = rr.y + (rr.h - tray_h) / 2.0f;
                const SDL_FRect tray{tray_x, tray_y, total_w, tray_h};
                fill(tray, kWhite, 12);
                seg_rects[i].resize(n);
                float sx = tray_x;
                for (int s = 0; s < n; ++s) {
                    const SDL_FRect sr{sx, tray_y, sws[s], tray_h};
                    seg_rects[i][s] = sr;
                    const bool active = s == choice[item];
                    const bool seg_hot = hovered && hover_seg == s;
                    if (active) fill({sr.x + 1, sr.y + 1, sr.w - 2, sr.h - 2}, selected || seg_hot ? kGoldHover : kGold);
                    else if (seg_hot) fill({sr.x + 1, sr.y + 1, sr.w - 2, sr.h - 2}, kWhite, 26);
                    const std::string label = choiceText(item, s);
                    text(sr.x + (sr.w - label.size() * 8.0f) / 2.0f, sr.y + 5, label, active ? kDark : (seg_hot ? kWhite : kSoft));
                    sx += sws[s];
                }
                outline(tray, kWhite, 28);
            }
        }
        SDL_SetRenderClipRect(renderer, nullptr);

        if (has_scroll) {
            const float track_x = kContentRight - 4;
            const float view_h = std::max(30.0f, list_bot - list_top);
            const float thumb_h = std::max(20.0f, view_h * view_h / std::max(view_h, total_h));
            const float thumb_y = list_top + (view_h - thumb_h) * (scroll_px / max_scroll_px);
            fill({track_x, list_top, 3, view_h}, kWhite, 22);
            fill({track_x, thumb_y, 3, thumb_h}, kGold, 160);
        }

        // Dedicated task strip above the footer during builds/updates.
        cancel_rect = {0, 0, 0, 0};
        if (hasTaskBar()) {
            const SDL_FRect strip{kContentX, kTaskBarY, kContentW, kTaskBarH};
            fill(strip, kGold, 30);
            outline(strip, kGold, 90);
            float text_right = strip.x + strip.w - 8;
            if (build != nullptr) {
                cancel_rect = {strip.x + strip.w - 60, strip.y + 3, 56, strip.h - 6};
                fill(cancel_rect, hover_cancel ? kDangerHover : kDanger);
                text(cancel_rect.x + 4, cancel_rect.y + 4, "Cancel", kWhite);
                text_right = cancel_rect.x - 6;
            }
            const size_t max_bar = text_right > strip.x + 8 ? static_cast<size_t>((text_right - (strip.x + 8)) / 8.0f) : 0;
            const std::string bar = task_progress.empty() ? "Working..." : utf8Truncate(task_progress, max_bar);
            text(strip.x + 8, strip.y + 7, bar, kGold);
        }

        // Calm footer: description on the left, subtle adaptive hints on the right.
        fill({kRailW + 1, kFooterY, kWidth - kRailW - 1, kFooterH}, kBar, 244);
        fill({kRailW + 1, kFooterY, kWidth - kRailW - 1, 1}, kWhite, 22);
        const bool ps = gamepad_mode && playstationPad();
        const std::string hint = gamepad_mode
            ? (ps ? "L1/R1 Tab - D-Pad - Start Play" : "LB/RB Tab - D-Pad - Start Play")
            : "Q/E Tab - Arrows - F5 Play";
        const float hint_w = static_cast<float>(hint.size() * 8);
        text(kContentRight - hint_w, kFooterY + 15, hint, kMuted);

        const int info_row = hover_row >= 0 && hover_row < static_cast<int>(r.size()) ? hover_row : row;
        const std::string info = !notice.empty() ? notice
            : in_page && info_row >= 0 && info_row < static_cast<int>(r.size()) ? rowInfo(r[info_row])
            : menu == kUpdatePage ? updateStatus() : page.info;
        const std::vector<std::string> lines = wrap(info, std::max(80.0f, kContentRight - hint_w - kContentX - 14));
        const float start_y = lines.size() == 1 ? kFooterY + 15 : kFooterY + 9;
        for (size_t i = 0; i < lines.size(); ++i) text(kContentX, start_y + i * 12, lines[i], !notice.empty() ? kGold : kSoft);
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
    launcher.defaults[FPS] = 0; // 60 fps
    launcher.defaults[SURROUND] = 0;
    launcher.defaults[HIT_VOICES] = 2; // normal
    launcher.defaults[SKIP_INTRO] = 0;
    launcher.defaults[UNLOCKS] = 0; // everything
    launcher.defaults[CPU_COSTUMES] = 0;
    launcher.defaults[FREE_CAMERA] = 0;
    launcher.defaults[DEDICATION] = 0; // show
    launcher.defaults[TEXTURE_DUMP] = 0;
    launcher.defaults[KEYBOARD_PORT] = 0;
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
    for (int i = 0; i < static_cast<int>(std::size(kFpsValues)); ++i)
        if (settings.fps == kFpsValues[i]) launcher.choice[FPS] = i;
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
    launcher.choice[KEYBOARD_PORT] = settings.keyboard_port & 3;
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
                launcher.hover_row = -1;
                launcher.hover_seg = -1;
                launcher.hover_cancel = false;
                launcher.hover_play = false;
                launcher.hover_reset = false;
                launcher.hover_discord = false;
                launcher.setHandCursor(false);
                break;
            case SDL_EVENT_MOUSE_MOTION: {
                const float mx = event.motion.x, my = event.motion.y;
                const int m = launcher.hitTab(mx, my);
                const int i = launcher.hitRow(mx, my);
                const int seg = launcher.hitSeg(i, mx, my);
                const bool over_cancel = pointInRect(mx, my, launcher.cancel_rect);
                const bool over_play = pointInRect(mx, my, launcher.play_rect);
                const bool over_reset = pointInRect(mx, my, launcher.reset_rect);
                const bool over_discord = pointInRect(mx, my, launcher.discord_rect);
                launcher.hover_tab = m;
                launcher.hover_row = i;
                launcher.hover_seg = seg;
                launcher.hover_cancel = over_cancel;
                launcher.hover_play = over_play;
                launcher.hover_reset = over_reset;
                launcher.hover_discord = over_discord;
                if (i >= 0) { launcher.in_page = true; launcher.row = i; }
                launcher.setHandCursor(m >= 0 || i >= 0 || over_cancel || over_play || over_reset || over_discord);
                break;
            }
            case SDL_EVENT_MOUSE_WHEEL: {
                if (launcher.max_scroll_px > 0.5f) {
                    launcher.scroll_px = std::clamp(launcher.scroll_px + (event.wheel.y > 0 ? -36.0f : 36.0f), 0.0f, launcher.max_scroll_px);
                }
                break;
            }
            case SDL_EVENT_MOUSE_BUTTON_DOWN: {
                if (event.button.button != SDL_BUTTON_LEFT) break; // Right-click never closes the launcher.
                launcher.gamepad_mode = false;
                launcher.clearNotice();
                const float x = event.button.x, y = event.button.y;
                if (pointInRect(x, y, launcher.discord_rect)) {
                    SDL_OpenURL(kDiscordUrl);
                    break;
                }
                if (pointInRect(x, y, launcher.play_rect)) {
                    result = launcher.pressPrimaryCta();
                    break;
                }
                if (pointInRect(x, y, launcher.reset_rect)) {
                    launcher.resetCurrentPage();
                    break;
                }
                if (pointInRect(x, y, launcher.cancel_rect)) {
                    launcher.stopBuild();
                    launcher.notice = "Build cancelled";
                    break;
                }
                const int m = launcher.hitTab(x, y);
                if (m >= 0) {
                    if (m != launcher.menu) {
                        launcher.menu = m;
                        launcher.row = 0;
                        launcher.scroll_px = 0;
                        launcher.hover_row = -1;
                        launcher.hover_seg = -1;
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
                } else if (kRows[item].is_toggle) {
                    launcher.change(item, 1);
                } else {
                    const int seg = launcher.hitSeg(i, x, y);
                    if (seg >= 0 && seg < kRows[item].count) launcher.choice[item] = seg;
                    else launcher.change(item, 1);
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
        settings.fps = kFpsValues[launcher.choice[FPS]];
        settings.skip_intro = launcher.choice[SKIP_INTRO] != 0;
        settings.check_updates = launcher.choice[CHECK_UPDATES] != 0;
        settings.unlock_all = launcher.choice[UNLOCKS] == 0;
        settings.random_cpu_costumes = launcher.choice[CPU_COSTUMES] != 0;
        settings.free_camera = launcher.choice[FREE_CAMERA] != 0;
        settings.dedication = launcher.choice[DEDICATION] == 0;
        settings.texture_dump = kDumps[launcher.choice[TEXTURE_DUMP]];
        settings.keyboard_port = launcher.choice[KEYBOARD_PORT] & 3;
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
