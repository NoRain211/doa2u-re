/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "pc_settings_store.h"
#include "combo_hud.h"
#include "settings_file.h"

#include <cctype>
#include <cstdlib>
#include <iterator>
#include <utility>
#include <vector>

namespace {

using Entries = RecompSettingsEntries;

const std::string *find(const Entries &entries, const char *key)
{
    for (const auto &entry : entries)
        if (entry.first == key) return &entry.second;
    return nullptr;
}

bool boolean(const Entries &entries, const char *key, bool fallback)
{
    const std::string *v = find(entries, key);
    if (v != nullptr && *v == "true") return true;
    if (v != nullptr && *v == "false") return false;
    return fallback;
}

int integer(const Entries &entries, const char *key, int fallback)
{
    const std::string *v = find(entries, key);
    if (v == nullptr || v->empty()) return fallback;
    char *end = nullptr;
    const long value = std::strtol(v->c_str(), &end, 10);
    return end != nullptr && *end == '\0' ? static_cast<int>(value) : fallback;
}

std::string text(const Entries &entries, const char *key, const std::string &fallback)
{
    const std::string *v = find(entries, key);
    std::string out;
    return v != nullptr && recomp_settings_string(*v, &out) ? out : fallback;
}

// A HUD panel's scope; legacy true maps to Always so upgrading keeps online display.
std::uint8_t scope(const Entries &entries, const char *key)
{
    const std::string *v = find(entries, key);
    if (v != nullptr && *v == "true") return RECOMP_PC_HUD_ALWAYS;
    const std::string value = text(entries, key, "off");
    return value == "always" ? RECOMP_PC_HUD_ALWAYS : value == "sparring" ? RECOMP_PC_HUD_SPARRING : RECOMP_PC_HUD_OFF;
}

std::uint8_t nearest(int height)
{
    std::uint8_t best = 0u;
    for (std::uint8_t i = 1u; i < std::size(RECOMP_PC_HEIGHTS); ++i)
        if (std::abs(RECOMP_PC_HEIGHTS[i] - height) < std::abs(RECOMP_PC_HEIGHTS[best] - height)) best = i;
    return best;
}

void choose(const Entries &entries, const RecompPcSettingsStore &store, std::uint8_t choices[RECOMP_PC_SETTING_COUNT])
{
    choices[RECOMP_PC_RESOLUTION] = nearest(integer(entries, "height", store.primaryHeight));
    // Most GPUs stop at 8x, so an older 16x or 32x shows as 8x.
    const int samples = integer(entries, "msaa", 8);
    choices[RECOMP_PC_MSAA] = 0u;
    for (std::uint8_t i = 1u; i < std::size(RECOMP_PC_SAMPLES); ++i)
        if (RECOMP_PC_SAMPLES[i] <= samples) choices[RECOMP_PC_MSAA] = i;
    choices[RECOMP_PC_SMAA] = boolean(entries, "smaa", true) ? 1u : 0u;
    const std::string sharpen = text(entries, "sharpen", "off");
    choices[RECOMP_PC_SHARPEN] = sharpen == "low" ? 1u : sharpen == "medium" ? 2u : sharpen == "high" ? 3u : 0u;
    choices[RECOMP_PC_AO] = boolean(entries, "ambientOcclusion", false) ? 1u : 0u;
    choices[RECOMP_PC_LIGHTING] = text(entries, "lighting", "original") == "per-pixel" ? 1u : 0u;
    const std::string screen = text(entries, "screen", boolean(entries, "widescreen", true) ? "16:9" : "4:3");
    choices[RECOMP_PC_SCREEN] = RECOMP_PC_ULTRAWIDE; // any other W:H is an ultrawide shape
    for (std::uint8_t i = 0u; i < std::size(RECOMP_PC_SCREENS); ++i)
        if (RECOMP_PC_SCREENS[i] != nullptr && screen == RECOMP_PC_SCREENS[i]) choices[RECOMP_PC_SCREEN] = i;
    choices[RECOMP_PC_RENDERER] = boolean(entries, "vulkan", false)
        ? boolean(entries, "d3d12", false) ? 2u : 1u
        : 0u;
    choices[RECOMP_PC_VRR] = boolean(entries, "vrr", false) ? 1u : 0u;
    choices[RECOMP_PC_AUDIO] = boolean(entries, "surround", false) ? 1u : 0u;
    choices[RECOMP_PC_INTRO] = boolean(entries, "skipIntro", false) ? 1u : 0u;
    choices[RECOMP_PC_UNLOCKS] = boolean(entries, "unlockAll", true) ? 0u : 1u;
    choices[RECOMP_PC_CPU_COSTUMES] = boolean(entries, "randomCpuCostumes", false) ? 1u : 0u;
    choices[RECOMP_PC_FREE_CAMERA] = boolean(entries, "freeCamera", false) ? 1u : 0u;
    choices[RECOMP_PC_DEDICATION] = boolean(entries, "dedicationCard", true) ? 0u : 1u;
    const RecompLifeBarColour *const colours = recomp_life_bar_colours();
    const std::string colour = text(entries, "lifeBarColour", colours[0].name);
    choices[RECOMP_PC_LIFE_BAR] = RECOMP_LIFE_BAR_DEFAULT;
    for (std::uint8_t i = 0u; i < RECOMP_LIFE_BAR_COLOURS; ++i)
        if (colour == colours[i].name) choices[RECOMP_PC_LIFE_BAR] = i;
    // hitVoices turns them off; hitVoiceVolume, added later, picks Quiet, Normal or Loud.
    const std::string volume = text(entries, "hitVoiceVolume", "normal");
    choices[RECOMP_PC_HIT_VOICES] = !boolean(entries, "hitVoices", true) ? 0u
        : volume == "quiet" ? 1u : volume == "loud" ? 3u : 2u;
    choices[RECOMP_PC_KO_REPLAY] = text(entries, "koReplay", "dynamic") == "original" ? 0u : 1u;
    // fightHud replaced comboHud, whose Off is Original and On is Both.
    const std::string hud = text(entries, "fightHud", boolean(entries, "comboHud", true) ? "both" : "original");
    choices[RECOMP_PC_FIGHT_HUD] = hud == "original" ? 0u : hud == "damage" ? 1u : hud == "stun" ? 2u : 3u;
    // A missing or unknown mode is borderless, as the launchers default.
    const std::string display = text(entries, "displayMode", "borderless");
    choices[RECOMP_PC_DISPLAY_MODE] = display == "windowed" ? 0u : display == "fullscreen" ? 2u : 1u;
    choices[RECOMP_PC_NETPLAY_STATS] = boolean(entries, "netplayStats", false) ? 1u : 0u;
    // The game's profile holds the volumes, not launcher.json; pc_settings.c reads them before showing them.
    choices[RECOMP_PC_MUSIC_VOLUME] = choices[RECOMP_PC_EFFECTS_VOLUME] = choices[RECOMP_PC_VOICE_VOLUME] = 0u;
    choices[RECOMP_PC_FRAME_DATA] = scope(entries, "frameData");
    choices[RECOMP_PC_HOLD_FEEDBACK] = scope(entries, "holdFeedback");
    choices[RECOMP_PC_JUKEBOX_TOAST] = boolean(entries, "jukeboxToast", true) ? 1u : 0u;
    // Auto is choice 0; a delay of N frames is choice N + 1.
    const int delay = integer(entries, "netplayDelay", -1);
    choices[RECOMP_PC_NETPLAY_DELAY] = 0 <= delay && delay <= 8 ? static_cast<std::uint8_t>(delay + 1) : 0u;
    choices[RECOMP_PC_REMEMBER_PICKS] = boolean(entries, "rememberPicks", false) ? 1u : 0u;
    const int kbPort = integer(entries, "keyboardPort", 0);
    choices[RECOMP_PC_KEYBOARD_PORT] = kbPort >= 0 && kbPort < 4 ? static_cast<std::uint8_t>(kbPort) : 0u;
    choices[RECOMP_PC_FPS] = recomp_pc_fps_choice(integer(entries, "fps", 60));
    // A missing or unknown voiceChat is Muted, so no microphone goes live unasked.
    const std::string voice = text(entries, "voiceChat", "muted");
    choices[RECOMP_PC_VOICE_CHAT] = voice == "on" ? 1u : voice == "off" ? 2u : 0u;
}

void put(Entries *entries, const char *key, std::string value)
{
    for (auto &entry : *entries)
        if (entry.first == key) {
            entry.second = std::move(value);
            return;
        }
    entries->emplace_back(key, std::move(value));
}

} // namespace

bool recomp_pc_settings_read(const std::string &path, const RecompPcSettingsStore &store,
    std::uint8_t choices[RECOMP_PC_SETTING_COUNT])
{
    Entries entries;
    std::string content;
    const bool read = recomp_settings_read(path, &content) && recomp_settings_parse(content, &entries);
    if (!read) entries.clear();
    choose(entries, store, choices);
    return read;
}

std::uint32_t recomp_pc_settings_custom_life_bar(const std::string &path)
{
    Entries entries;
    std::string content;
    if (!recomp_settings_read(path, &content) || !recomp_settings_parse(content, &entries)) return 0xffffffu;
    std::string hex = text(entries, "lifeBarCustom", "FFFFFF");
    if (!hex.empty() && hex[0] == '#') hex.erase(0, 1);
    if (hex.size() != 6u) return 0xffffffu;
    std::uint32_t rgb = 0u;
    for (const char c : hex) {
        if (!std::isxdigit(static_cast<unsigned char>(c))) return 0xffffffu;
        rgb = rgb << 4 | static_cast<std::uint32_t>(std::isdigit(static_cast<unsigned char>(c)) ? c - '0'
            : std::tolower(static_cast<unsigned char>(c)) - 'a' + 10);
    }
    return rgb;
}

bool recomp_pc_settings_write(const std::string &path, const RecompPcSettingsStore &store,
    const std::uint8_t choices[RECOMP_PC_SETTING_COUNT])
{
    Entries entries;
    std::string content;
    if (recomp_settings_read(path, &content) && !recomp_settings_parse(content, &entries)) return false; // never overwrite what we cannot read
    std::uint8_t saved[RECOMP_PC_SETTING_COUNT];
    choose(entries, store, saved);
    const auto flag = [](bool on) { return std::string(on ? "true" : "false"); };
    const unsigned height = choices[RECOMP_PC_RESOLUTION] % std::size(RECOMP_PC_HEIGHTS);
    put(&entries, "height", std::to_string(RECOMP_PC_HEIGHTS[height]));
    put(&entries, "msaa", std::to_string(RECOMP_PC_SAMPLES[choices[RECOMP_PC_MSAA] % std::size(RECOMP_PC_SAMPLES)]));
    put(&entries, "smaa", flag(choices[RECOMP_PC_SMAA] == 1u));
    static const char *const SHARPENS[4] = {"off", "low", "medium", "high"};
    put(&entries, "sharpen", std::string("\"") + SHARPENS[choices[RECOMP_PC_SHARPEN] & 3u] + "\"");
    put(&entries, "ambientOcclusion", flag(choices[RECOMP_PC_AO] == 1u));
    put(&entries, "lighting", choices[RECOMP_PC_LIGHTING] == 1u ? "\"per-pixel\"" : "\"original\"");
    const unsigned screen = choices[RECOMP_PC_SCREEN] % std::size(RECOMP_PC_SCREENS);
    put(&entries, "widescreen", flag(screen != 0u));
    /* An ultrawide shape already saved stays; choosing Ultrawide saves the monitor's. */
    if (screen != RECOMP_PC_ULTRAWIDE) put(&entries, "screen", std::string("\"") + RECOMP_PC_SCREENS[screen] + "\"");
    else if (saved[RECOMP_PC_SCREEN] != RECOMP_PC_ULTRAWIDE)
        put(&entries, "screen", "\"" + store.ultrawideShape + "\"");
    put(&entries, "vulkan", flag(choices[RECOMP_PC_RENDERER] != 0u));
    put(&entries, "d3d12", flag(choices[RECOMP_PC_RENDERER] == 2u));
    put(&entries, "vrr", flag(choices[RECOMP_PC_VRR] == 1u));
    put(&entries, "surround", flag(choices[RECOMP_PC_AUDIO] == 1u));
    put(&entries, "skipIntro", flag(choices[RECOMP_PC_INTRO] == 1u));
    put(&entries, "unlockAll", flag(choices[RECOMP_PC_UNLOCKS] == 0u));
    put(&entries, "randomCpuCostumes", flag(choices[RECOMP_PC_CPU_COSTUMES] == 1u));
    put(&entries, "freeCamera", flag(choices[RECOMP_PC_FREE_CAMERA] == 1u));
    put(&entries, "dedicationCard", flag(choices[RECOMP_PC_DEDICATION] == 0u));
    put(&entries, "lifeBarColour", std::string("\"") +
        recomp_life_bar_colours()[choices[RECOMP_PC_LIFE_BAR] % RECOMP_LIFE_BAR_COLOURS].name + "\"");
    put(&entries, "hitVoices", flag(choices[RECOMP_PC_HIT_VOICES] != 0u));
    // Off keeps the volume last chosen.
    static const char *const VOLUMES[4] = {nullptr, "quiet", "normal", "loud"};
    if (choices[RECOMP_PC_HIT_VOICES] != 0u && choices[RECOMP_PC_HIT_VOICES] < 4u)
        put(&entries, "hitVoiceVolume", std::string("\"") + VOLUMES[choices[RECOMP_PC_HIT_VOICES]] + "\"");
    put(&entries, "koReplay", choices[RECOMP_PC_KO_REPLAY] == 0u ? "\"original\"" : "\"dynamic\"");
    static const char *const HUDS[4] = {"original", "damage", "stun", "both"};
    put(&entries, "fightHud", std::string("\"") + HUDS[choices[RECOMP_PC_FIGHT_HUD] & 3u] + "\"");
    static const char *const DISPLAY_MODES[3] = {"windowed", "borderless", "fullscreen"};
    put(&entries, "displayMode", std::string("\"") +
        DISPLAY_MODES[choices[RECOMP_PC_DISPLAY_MODE] % 3u] + "\"");
    put(&entries, "netplayStats", flag(choices[RECOMP_PC_NETPLAY_STATS] == 1u));
    const auto scopeText = [](std::uint8_t choice) {
        static const char *const SCOPES[RECOMP_PC_HUD_SCOPES] = {"off", "sparring", "always"};
        return std::string("\"") + SCOPES[choice % RECOMP_PC_HUD_SCOPES] + "\"";
    };
    put(&entries, "frameData", scopeText(choices[RECOMP_PC_FRAME_DATA]));
    put(&entries, "holdFeedback", scopeText(choices[RECOMP_PC_HOLD_FEEDBACK]));
    put(&entries, "jukeboxToast", flag(choices[RECOMP_PC_JUKEBOX_TOAST] == 1u));
    if (choices[RECOMP_PC_NETPLAY_DELAY] >= 1u && choices[RECOMP_PC_NETPLAY_DELAY] <= 9u)
        put(&entries, "netplayDelay", std::to_string(choices[RECOMP_PC_NETPLAY_DELAY] - 1u));
    else
        put(&entries, "netplayDelay", "\"auto\"");
    put(&entries, "rememberPicks", flag(choices[RECOMP_PC_REMEMBER_PICKS] == 1u));
    put(&entries, "keyboardPort", std::to_string(choices[RECOMP_PC_KEYBOARD_PORT] & 3u));
    put(&entries, "fps", std::to_string(recomp_pc_fps_value(choices[RECOMP_PC_FPS])));
    static const char *const VOICE_CHATS[3] = {"muted", "on", "off"};
    put(&entries, "voiceChat", std::string("\"") + VOICE_CHATS[choices[RECOMP_PC_VOICE_CHAT] % 3u] + "\"");
    std::string out = "{";
    for (std::size_t i = 0u; i < entries.size(); ++i)
        out += (i == 0u ? "\"" : ",\"") + entries[i].first + "\":" + entries[i].second;
    out += "}";
    return recomp_settings_write(path, out);
}
