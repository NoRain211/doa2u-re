// SPDX-License-Identifier: GPL-3.0-or-later
#include "pc_settings_store.h"
#include "combo_hud.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace {

int fails = 0;

void expect(const char *what, bool ok)
{
    if (!ok) {
        std::fprintf(stderr, "FAIL pc settings store: %s\n", what);
        ++fails;
    }
}

void write(const std::string &path, const std::string &text)
{
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}

std::string read(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

} // namespace

int main()
{
    const auto folder = std::filesystem::temp_directory_path() / "recomp_pc_settings_store_test";
    std::filesystem::create_directories(folder);
    const std::string path = (folder / "launcher.json").string();
    std::filesystem::remove(path);
    RecompPcSettingsStore store;
    store.primaryHeight = 1440;
    store.ultrawideShape = "3440:1440";
    std::uint8_t c[RECOMP_PC_SETTING_COUNT];

    // No file: the launchers' defaults (the display's height, 32x, SMAA on, 16:9, Everything).
    expect("missing file", !recomp_pc_settings_read(path, store, c));
    expect("defaults", c[RECOMP_PC_RESOLUTION] == 3u && c[RECOMP_PC_MSAA] == 5u && c[RECOMP_PC_SMAA] == 1u &&
        c[RECOMP_PC_SHARPEN] == 0u && c[RECOMP_PC_AO] == 0u &&
        c[RECOMP_PC_SCREEN] == 1u && c[RECOMP_PC_RENDERER] == 0u && c[RECOMP_PC_INTRO] == 0u &&
        c[RECOMP_PC_UNLOCKS] == 0u && c[RECOMP_PC_CPU_COSTUMES] == 0u && c[RECOMP_PC_DEDICATION] == 0u &&
        c[RECOMP_PC_FIGHT_HUD] == 3u && c[RECOMP_PC_FRAME_RATE] == 0u && c[RECOMP_PC_DISPLAY_MODE] == 1u &&
        c[RECOMP_PC_MASTER_VOLUME] == 10u && c[RECOMP_PC_MUSIC_VOLUME] == 10u &&
        c[RECOMP_PC_VOICE_VOLUME] == 10u && c[RECOMP_PC_EFFECTS_VOLUME] == 10u);

    // A launcher's file, with keys the page does not own.
    write(path, "{\"height\":2160,\"msaa\":8,\"smaa\":false,\"sharpen\":\"medium\",\"widescreen\":true,\"screen\":\"2560:1080\","
        "\"vulkan\":true,\"vrr\":false,\"frameRate\":\"display\",\"skipIntro\":true,\"surround\":true,\"unlockAll\":false,"
        "\"freeCamera\":true,\"randomCpuCostumes\":true,\"dedicationCard\":false,\"checkUpdates\":true,"
        "\"ambientOcclusion\":true,\"comboHud\":false,"
        "\"masterVolume\":4,\"musicVolume\":0,\"voiceVolume\":7,\"effectsVolume\":10,"
        "\"game_source\":\"D:\\\\Games\\\\doa2.iso\",\"window\":{\"x\":1,\"y\":[2,3]}}");
    expect("read", recomp_pc_settings_read(path, store, c));
    expect("values", c[RECOMP_PC_RESOLUTION] == 4u && c[RECOMP_PC_MSAA] == 3u && c[RECOMP_PC_SMAA] == 0u &&
        c[RECOMP_PC_SHARPEN] == 2u && c[RECOMP_PC_AO] == 1u &&
        c[RECOMP_PC_SCREEN] == 3u && c[RECOMP_PC_RENDERER] == 1u && c[RECOMP_PC_VRR] == 0u &&
        c[RECOMP_PC_FRAME_RATE] == 1u &&
        c[RECOMP_PC_AUDIO] == 1u && c[RECOMP_PC_INTRO] == 1u && c[RECOMP_PC_UNLOCKS] == 1u &&
        c[RECOMP_PC_CPU_COSTUMES] == 1u && c[RECOMP_PC_FREE_CAMERA] == 1u && c[RECOMP_PC_DEDICATION] == 1u &&
        c[RECOMP_PC_FIGHT_HUD] == 0u && /* an older file's comboHud Off */
        c[RECOMP_PC_MASTER_VOLUME] == 4u && c[RECOMP_PC_MUSIC_VOLUME] == 0u &&
        c[RECOMP_PC_VOICE_VOLUME] == 7u && c[RECOMP_PC_EFFECTS_VOLUME] == 10u);

    // Saving with 21:9 still chosen keeps that shape and every other key.
    c[RECOMP_PC_MSAA] = 0u;
    expect("write", recomp_pc_settings_write(path, store, c));
    std::string saved = read(path);
    expect("keeps shape", saved.find("\"screen\":\"2560:1080\"") != std::string::npos);
    expect("keeps others", saved.find("\"game_source\":\"D:\\\\Games\\\\doa2.iso\"") != std::string::npos &&
        saved.find("\"checkUpdates\":true") != std::string::npos &&
        saved.find("\"window\":{\"x\":1,\"y\":[2,3]}") != std::string::npos);
    expect("dedication", saved.find("\"dedicationCard\":false") != std::string::npos);
    expect("fight hud", saved.find("\"fightHud\":\"original\"") != std::string::npos);
    expect("sharpen saved", saved.find("\"sharpen\":\"medium\"") != std::string::npos);
    expect("occlusion saved", saved.find("\"ambientOcclusion\":true") != std::string::npos);
    expect("msaa off", saved.find("\"msaa\":1") != std::string::npos);
    expect("no temporary file", !std::filesystem::exists(path + ".tmp"));
    expect("frame rate saved", saved.find("\"frameRate\":\"display\"") != std::string::npos);
    std::uint8_t again[RECOMP_PC_SETTING_COUNT];
    expect("round trip", recomp_pc_settings_read(path, store, again) && again[RECOMP_PC_MSAA] == 0u &&
        again[RECOMP_PC_SHARPEN] == 2u && again[RECOMP_PC_AO] == 1u &&
        again[RECOMP_PC_SCREEN] == 3u && again[RECOMP_PC_UNLOCKS] == 1u && again[RECOMP_PC_DEDICATION] == 1u &&
        again[RECOMP_PC_FRAME_RATE] == 1u);

    // A life bar colour saves by name and reads back.
    c[RECOMP_PC_LIFE_BAR] = 10u;
    recomp_pc_settings_write(path, store, c);
    expect("life bar saved", read(path).find("\"lifeBarColour\":\"blue\"") != std::string::npos);
    expect("life bar read", recomp_pc_settings_read(path, store, again) && again[RECOMP_PC_LIFE_BAR] == 10u);
    expect("custom colour default", recomp_pc_settings_custom_life_bar(path) == 0xffffffu);

    // Frame rate round trips as original or display; any other value reads as original.
    c[RECOMP_PC_FRAME_RATE] = 0u;
    recomp_pc_settings_write(path, store, c);
    expect("frame rate original", read(path).find("\"frameRate\":\"original\"") != std::string::npos);
    expect("frame rate original read", recomp_pc_settings_read(path, store, again) && again[RECOMP_PC_FRAME_RATE] == 0u);
    c[RECOMP_PC_FRAME_RATE] = 1u;
    recomp_pc_settings_write(path, store, c);
    expect("frame rate display read", recomp_pc_settings_read(path, store, again) && again[RECOMP_PC_FRAME_RATE] == 1u);
    write(path, "{\"frameRate\":\"bogus\"}");
    expect("unknown frame rate", recomp_pc_settings_read(path, store, again) && again[RECOMP_PC_FRAME_RATE] == 0u);
    // Display mode names a window, borderless or exclusive fullscreen; anything else is borderless.
    write(path, "{\"displayMode\":\"windowed\"}");
    expect("windowed read", recomp_pc_settings_read(path, store, again) && again[RECOMP_PC_DISPLAY_MODE] == 0u);
    write(path, "{\"displayMode\":\"fullscreen\"}");
    expect("fullscreen read", recomp_pc_settings_read(path, store, again) && again[RECOMP_PC_DISPLAY_MODE] == 2u);
    write(path, "{\"displayMode\":\"bogus\"}");
    expect("unknown display mode", recomp_pc_settings_read(path, store, again) && again[RECOMP_PC_DISPLAY_MODE] == 1u);
    for (std::uint8_t i = 0u; i < 3u; ++i) {
        again[RECOMP_PC_DISPLAY_MODE] = i;
        recomp_pc_settings_write(path, store, again);
        const std::string names[3] = {"\"displayMode\":\"windowed\"", "\"displayMode\":\"borderless\"",
            "\"displayMode\":\"fullscreen\""};
        expect("display mode name", read(path).find(names[i]) != std::string::npos);
        expect("display mode read", recomp_pc_settings_read(path, store, again) && again[RECOMP_PC_DISPLAY_MODE] == i);
    }
    // Volume rows save as integer steps and clamp what they read.
    c[RECOMP_PC_MASTER_VOLUME] = 3u;
    c[RECOMP_PC_MUSIC_VOLUME] = 10u;
    c[RECOMP_PC_VOICE_VOLUME] = 0u;
    c[RECOMP_PC_EFFECTS_VOLUME] = 6u;
    recomp_pc_settings_write(path, store, c);
    saved = read(path);
    expect("volumes saved", saved.find("\"masterVolume\":3") != std::string::npos &&
        saved.find("\"musicVolume\":10") != std::string::npos &&
        saved.find("\"voiceVolume\":0") != std::string::npos &&
        saved.find("\"effectsVolume\":6") != std::string::npos);
    expect("volumes read", recomp_pc_settings_read(path, store, again) &&
        again[RECOMP_PC_MASTER_VOLUME] == 3u && again[RECOMP_PC_MUSIC_VOLUME] == 10u &&
        again[RECOMP_PC_VOICE_VOLUME] == 0u && again[RECOMP_PC_EFFECTS_VOLUME] == 6u);
    write(path, "{\"masterVolume\":99,\"musicVolume\":-2,\"voiceVolume\":\"loud\"}");
    expect("volumes clamped", recomp_pc_settings_read(path, store, again) &&
        again[RECOMP_PC_MASTER_VOLUME] == 10u && again[RECOMP_PC_MUSIC_VOLUME] == 0u &&
        again[RECOMP_PC_VOICE_VOLUME] == 10u && again[RECOMP_PC_EFFECTS_VOLUME] == 10u);

    // Sharpening saves by name; a missing or unknown one is off.
    write(path, "{\"sharpen\":\"bogus\"}");
    expect("unknown sharpen", recomp_pc_settings_read(path, store, again) && again[RECOMP_PC_SHARPEN] == 0u);
    for (std::uint8_t i = 0u; i < 4u; ++i) {
        again[RECOMP_PC_SHARPEN] = i;
        recomp_pc_settings_write(path, store, again);
        std::string sharpens[4] = {"\"sharpen\":\"off\"", "\"sharpen\":\"low\"", "\"sharpen\":\"medium\"",
            "\"sharpen\":\"high\""};
        expect("sharpen name", read(path).find(sharpens[i]) != std::string::npos);
        expect("sharpen read", recomp_pc_settings_read(path, store, again) && again[RECOMP_PC_SHARPEN] == i);
    }

    // Ambient occlusion is a boolean beside the launchers' other flags.
    write(path, "{\"ambientOcclusion\":false}");
    expect("occlusion off", recomp_pc_settings_read(path, store, again) && again[RECOMP_PC_AO] == 0u);
    again[RECOMP_PC_AO] = 1u;
    recomp_pc_settings_write(path, store, again);
    expect("occlusion written", read(path).find("\"ambientOcclusion\":true") != std::string::npos);

    // 32:9, then 21:9 again: the monitor's own shape.
    c[RECOMP_PC_SCREEN] = 4u;
    recomp_pc_settings_write(path, store, c);
    expect("32:9", read(path).find("\"screen\":\"32:9\"") != std::string::npos);
    c[RECOMP_PC_SCREEN] = 3u;
    recomp_pc_settings_write(path, store, c);
    expect("monitor shape", read(path).find("\"screen\":\"3440:1440\"") != std::string::npos);
    c[RECOMP_PC_SCREEN] = 0u;
    recomp_pc_settings_write(path, store, c);
    saved = read(path);
    expect("4:3", saved.find("\"screen\":\"4:3\"") != std::string::npos &&
        saved.find("\"widescreen\":false") != std::string::npos);

    // A file it cannot read is left alone.
    write(path, "{\"height\": 720, broken");
    expect("unreadable", !recomp_pc_settings_write(path, store, c) && read(path) == "{\"height\": 720, broken");
    // An older launcher's widescreen flag alone.
    write(path, "{\"widescreen\":false}");
    recomp_pc_settings_read(path, store, c);
    expect("old flag", c[RECOMP_PC_SCREEN] == 0u);
    write(path, "{}");
    expect("empty", recomp_pc_settings_read(path, store, c) && c[RECOMP_PC_SCREEN] == 1u);
    // Direct3D 12 saves both keys; a launcher's older file has only the Vulkan flag.
    write(path, "{\"vulkan\":true,\"d3d12\":true}");
    expect("d3d 12 read", recomp_pc_settings_read(path, store, c) && c[RECOMP_PC_RENDERER] == 2u);
    c[RECOMP_PC_RENDERER] = 1u;
    expect("vulkan write", recomp_pc_settings_write(path, store, c));
    saved = read(path);
    expect("vulkan keys", saved.find("\"vulkan\":true") != std::string::npos &&
        saved.find("\"d3d12\":false") != std::string::npos);
    write(path, "{\"vulkan\":true}");
    expect("old Vulkan file", recomp_pc_settings_read(path, store, c) && c[RECOMP_PC_RENDERER] == 1u);
    c[RECOMP_PC_RENDERER] = 2u;
    recomp_pc_settings_write(path, store, c);
    saved = read(path);
    expect("d3d 12 keys", saved.find("\"vulkan\":true") != std::string::npos &&
        saved.find("\"d3d12\":true") != std::string::npos);
    c[RECOMP_PC_RENDERER] = 0u;
    recomp_pc_settings_write(path, store, c);
    saved = read(path);
    expect("d3d 11 keys", saved.find("\"vulkan\":false") != std::string::npos &&
        saved.find("\"d3d12\":false") != std::string::npos);
    std::filesystem::remove_all(folder);
    return fails == 0 ? 0 : 1;
}
