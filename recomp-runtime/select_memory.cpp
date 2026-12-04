/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "select_memory.h"
#include "kernel_abi.h"
#include "settings_file.h"
#include "stage_select.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>

/* Character Select's four records sit at 0xdf56b0, 0x40 bytes apart, one per
   pad: +0x12 the character, +0x13 the costume id, +0x14 the cursor (a grid
   index), +0x18 the pad's side, and the per-character costume group array at
   the record start. select_player_reset (0x11ee20) is called with a cursor
   argument, 0xff for "this pad's default": it puts the default character
   (0x6e0db8, one byte per pad) at the cursor and leaves the group array, so a
   pad keeps each character's costume for the session but always starts on the
   game's fixed character. Replacing it lets a fresh Character Select start on
   the pad's last confirmed pick instead.

   select_confirm_character (0x122fa0) is where a player's pick becomes the
   record's character, costume and group. The costume list confirms through it
   (select_state_choose_costume, 0x123e90), so the group is final there, and
   backing out of the list never reaches it. Every offline mode that opens
   Character Select goes through frontend_match_enter (0x138e10) and
   select_init_new_match (0x1203f0), and none is singled out here.

   Stage Select opens through stage_select_open_grid (0x1357a0), which builds
   the rows and passes the row to centre and select to the grid; its confirmed
   stage goes through stage_select_confirm_input (0x1357f0, stage_select.c).

   Live selection uses the same records through the online select states, so
   every hook stands down while frontend_online_select_enabled (0x134550; the
   game has an identical copy at 0xcfa20) is true, keeping Live and rollback on
   the game's own state. A remembered character or costume the profile has not
   unlocked is not applied. */
enum {
    SELECT_RECORD_BASE = 0x00df56b0u,
    SELECT_RECORD_STRIDE = 0x40u,
    SELECT_RECORD_COUNT = 4u,
    SELECT_RECORD_CHARACTER = 0x12u,
    SELECT_RECORD_GROUPS = SELECT_RECORD_CHARACTER, /* a costume group per cursor, before the fields */
    SELECT_RECORD_COSTUME = 0x13u,
    SELECT_RECORD_CURSOR = 0x14u,
    SELECT_RECORD_SIDE = 0x18u,
    SIDE_IN_USE = 0x008a56d4u, /* per side: a human pad plays it */
    SELECT_DEFAULT_CURSOR = 0xffu,
    MAX_CHARACTER = 0x1cu,
    MAX_COSTUME_GROUP = 0x14u,
    FRONTEND_SELECTED_MODE = 0x00df57b4u,
    FRONTEND_ONLINE_MODE = 0x12u,
    ONLINE_SELECT_FLAG = 0x00f252a4u,
};

extern "C" {
void sub_0011EE20(void); /* select_player_reset(record, cursor) */
void sub_0011EFF0(void); /* select_get_pick_slot_index(record) */
void sub_00121650(void); /* select_setup_new_match() */
void sub_00122FA0(void); /* select_confirm_character(state, slot, column) */
void sub_001357A0(void); /* stage_select_open_grid(default row) */
void sub_0011E360(void); /* select_character_to_cursor_index(character) */
void sub_0011E250(void); /* select_get_grid_character(cursor) */
void sub_0011E410(void); /* select_get_unlocked_costume_group_count(character, side) */
void sub_0011E570(void); /* select_get_costume_id(character, group, column, side) */
}

namespace {

struct Pick {
    int character = -1;
    int costume = -1;
};

Pick picks[SELECT_RECORD_COUNT];
int stage = -1;
bool restorePending[SELECT_RECORD_COUNT];
std::string settingsPath;
bool installed, featureEnabled, sessionOnline;

bool liveSelect()
{
    return *recomp_memory_u32(FRONTEND_SELECTED_MODE) == FRONTEND_ONLINE_MODE &&
        *recomp_memory(ONLINE_SELECT_FLAG, 1u) != 0u;
}

bool enabled()
{
    return installed && featureEnabled && !sessionOnline && !liveSelect();
}

bool verbose()
{
    static const bool on = std::getenv("RECOMP_SELECT_MEMORY_VERBOSE") != nullptr;
    return on;
}

void note(const char *format, ...)
{
    if (!verbose()) return;
    std::fputs("recomp select memory: ", stderr);
    va_list args;
    va_start(args, format);
    std::vfprintf(stderr, format, args);
    va_end(args);
    std::fputc('\n', stderr);
}

uint8_t guest_byte(uint32_t address) { return *recomp_memory(address, 1u); }

int number(const RecompSettingsEntries &entries, const char *key, int fallback)
{
    for (const auto &entry : entries) {
        if (entry.first != key || entry.second.empty()) continue;
        char *end = nullptr;
        const long value = std::strtol(entry.second.c_str(), &end, 10);
        if (end != nullptr && *end == '\0') return static_cast<int>(value);
    }
    return fallback;
}

void put(std::string *out, bool *first, const std::string &key, int value)
{
    if (!*first) *out += ',';
    *first = false;
    *out += '"';
    *out += key;
    *out += "\":";
    *out += std::to_string(value);
}

bool save()
{
    if (settingsPath.empty()) return false;
    std::string out = "{";
    bool first = true;
    for (unsigned i = 0u; i < SELECT_RECORD_COUNT; ++i) {
        if (picks[i].character < 0) continue;
        put(&out, &first, "pick" + std::to_string(i) + "Character", picks[i].character);
        if (picks[i].costume >= 0) put(&out, &first, "pick" + std::to_string(i) + "Costume", picks[i].costume);
    }
    if (stage >= 0) put(&out, &first, "stage", stage);
    out += '}';
    return recomp_settings_write(settingsPath, out);
}

void load()
{
    std::string content;
    RecompSettingsEntries entries;
    if (settingsPath.empty() || !recomp_settings_read(settingsPath, &content) ||
        !recomp_settings_parse(content, &entries)) return;
    for (unsigned i = 0u; i < SELECT_RECORD_COUNT; ++i) {
        const std::string prefix = "pick" + std::to_string(i);
        const int character = number(entries, (prefix + "Character").c_str(), -1);
        const int costume = number(entries, (prefix + "Costume").c_str(), -1);
        if (character >= 0 && character <= MAX_CHARACTER) {
            picks[i].character = character;
            if (costume >= 0 && costume <= MAX_COSTUME_GROUP) picks[i].costume = costume;
        }
    }
    const int savedStage = number(entries, "stage", -1);
    if (savedStage >= 0 && savedStage < 0x80) stage = savedStage;
}

/* A byte-returning guest routine with cdecl arguments. */
uint32_t call_byte(RecompFunction function, uint32_t *arguments, unsigned count)
{
    return kernel_call_lifted(function, arguments, count) & 0xffu;
}

/* The index of the record at this address, or -1 when it is not one of the four. */
int pad_of(uint32_t record)
{
    if (record < SELECT_RECORD_BASE) return -1;
    const uint32_t offset = record - SELECT_RECORD_BASE;
    return offset % SELECT_RECORD_STRIDE == 0u && offset / SELECT_RECORD_STRIDE < SELECT_RECORD_COUNT
        ? static_cast<int>(offset / SELECT_RECORD_STRIDE) : -1;
}

void remember(unsigned pad, uint8_t character, uint8_t costume)
{
    if (picks[pad].character == character && picks[pad].costume == costume) return;
    picks[pad].character = character;
    picks[pad].costume = costume;
    if (!save()) note("could not save pad %u", pad);
    note("pad %u now remembers character %u costume group %u", pad, character, costume);
}

/* Put the pad's remembered costume group on the record's cursor (group 0 when
   the profile has not earned it) and the costume id the preview and the match
   config read. Both costume routines take the record's own side. */
void apply_costume(uint32_t record, unsigned pad, uint32_t character, uint32_t cursor)
{
    uint8_t *fields = recomp_memory(record, SELECT_RECORD_STRIDE);
    const uint32_t side = fields[SELECT_RECORD_SIDE];
    uint32_t groupsArguments[2] = {character, side};
    const uint32_t groups = call_byte(sub_0011E410, groupsArguments, 2u);
    const uint32_t remembered = static_cast<uint32_t>(picks[pad].costume);
    fields[cursor] = picks[pad].costume >= 0 && remembered < groups ? static_cast<uint8_t>(remembered) : 0u;
    uint32_t costumeArguments[4] = {character, fields[cursor], 0u, side};
    fields[SELECT_RECORD_COSTUME] = static_cast<uint8_t>(call_byte(sub_0011E570, costumeArguments, 4u));
}

/* select_player_reset(record, cursor): after the game's own default, move the
   record to the pad's remembered character and its unlocked costume group. */
void player_reset()
{
    const uint32_t record = recomp_runtime.registers.ecx;
    const uint32_t cursorArg = *recomp_memory_u32(recomp_runtime.registers.esp + 4u);
    const int pad = pad_of(record);
    if (pad >= 0) note("reset pad %d with cursor %u", pad, cursorArg & 0xffu);
    uint32_t arguments[1] = {cursorArg};
    recomp_runtime.registers.ecx = record;
    kernel_call_lifted(sub_0011EE20, arguments, 1u);

    if (pad >= 0) restorePending[pad] = false;
    if (!enabled() || pad < 0 || (cursorArg & 0xffu) != SELECT_DEFAULT_CURSOR) {
        kernel_return(1u, 0u);
        return;
    }
    if (picks[pad].character < 0) {
        note("pad %d has no remembered pick yet", pad);
        kernel_return(1u, 0u);
        return;
    }

    uint32_t character = static_cast<uint32_t>(picks[pad].character);
    uint32_t cursor = call_byte(sub_0011E360, &character, 1u);
    uint32_t onGrid = call_byte(sub_0011E250, &cursor, 1u);
    if (onGrid != character || cursor >= SELECT_RECORD_GROUPS) {
        note("pad %d keeps the default: character %u is not on the grid", pad, character);
        kernel_return(1u, 0u);
        return;
    }
    uint8_t *fields = recomp_memory(record, SELECT_RECORD_STRIDE);
    fields[SELECT_RECORD_CURSOR] = static_cast<uint8_t>(cursor);
    fields[SELECT_RECORD_CHARACTER] = static_cast<uint8_t>(character);
    apply_costume(record, static_cast<unsigned>(pad), character, cursor);
    restorePending[pad] = true; /* match setup clears the group array; see setup_new_match */
    note("pad %d starts on character %u costume group %u", pad, character, fields[cursor]);
    kernel_return(1u, 0u);
}

/* select_confirm_character(state, pad slot, column) runs when the player
   confirms the costume (select_state_choose_costume, 0x123e90) or confirms
   Random, so the record's costume group is final here. Random and locked
   slots hold no character, and a pick for the opposing CPU side (Sparring
   and 1P VS CPU) or a side without a human pad is kept out of the file. */
void confirm_character()
{
    const uint32_t state = *recomp_memory_u32(recomp_runtime.registers.esp + 4u);
    const uint32_t slot = *recomp_memory_u32(recomp_runtime.registers.esp + 8u);
    const uint32_t column = *recomp_memory_u32(recomp_runtime.registers.esp + 12u);
    uint32_t pickSlot = 0xffu;
    if (enabled() && slot < SELECT_RECORD_COUNT) {
        uint32_t record = SELECT_RECORD_BASE + slot * SELECT_RECORD_STRIDE;
        pickSlot = call_byte(sub_0011EFF0, &record, 1u);
    }
    uint32_t arguments[3] = {state, slot, column};
    const uint32_t result = kernel_call_lifted(sub_00122FA0, arguments, 3u);

    if (enabled() && slot < SELECT_RECORD_COUNT) {
        const uint32_t record = SELECT_RECORD_BASE + slot * SELECT_RECORD_STRIDE;
        const uint8_t character = guest_byte(record + SELECT_RECORD_CHARACTER);
        const uint8_t cursor = guest_byte(record + SELECT_RECORD_CURSOR);
        const uint8_t side = guest_byte(record + SELECT_RECORD_SIDE);
        if (character <= MAX_CHARACTER && cursor < SELECT_RECORD_GROUPS && side < SELECT_RECORD_COUNT &&
            guest_byte(SIDE_IN_USE + side) != 0u && (pickSlot & 1u) == (side & 1u))
            remember(static_cast<unsigned>(slot), character, guest_byte(record + cursor));
    }
    kernel_return(0u, result);
}

/* select_setup_new_match (0x121650) clears each record's costume group array
   after select_init_new_match -> select_player_reset. Restoring the remembered
   group right after it returns puts the remembered costume in place before
   select_state_apply_preset_picks (0x11f830) loads the preview and before the
   costume list opens, so both start on it without jumping from costume 0. */
void setup_new_match()
{
    const uint32_t result = kernel_call_lifted(sub_00121650, nullptr, 0u);
    if (enabled()) {
        for (unsigned pad = 0u; pad < SELECT_RECORD_COUNT; ++pad) {
            if (!restorePending[pad]) continue;
            restorePending[pad] = false;
            const uint32_t record = SELECT_RECORD_BASE + pad * SELECT_RECORD_STRIDE;
            const uint8_t character = guest_byte(record + SELECT_RECORD_CHARACTER);
            const uint8_t cursor = guest_byte(record + SELECT_RECORD_CURSOR);
            if (picks[pad].character == character && cursor < SELECT_RECORD_GROUPS) {
                apply_costume(record, pad, character, cursor);
                note("pad %u preview starts on costume group %u", pad, guest_byte(record + cursor));
            }
        }
    } else {
        std::fill(restorePending, restorePending + SELECT_RECORD_COUNT, false);
    }
    kernel_return(0u, result);
}

/* stage_select_open_grid(default row): centre the grid on the remembered
   stage's row instead. */
void stage_open_grid()
{
    uint32_t row = *recomp_memory_u32(recomp_runtime.registers.esp + 4u);
    if (enabled() && stage >= 0) {
        const uint8_t remembered = recomp_stage_select_row_for_stage(static_cast<uint8_t>(stage));
        if (remembered != 0xffu) {
            row = remembered;
            recomp_stage_select_show_stage(static_cast<uint8_t>(stage));
            note("stage select starts on row %u for stage %u", row, stage);
        }
    }
    uint32_t arguments[1] = {row};
    kernel_call_lifted(sub_001357A0, arguments, 1u);
    kernel_return(0u, recomp_runtime.registers.eax);
}

} // namespace

void recomp_select_memory_install(const char *path, bool online)
{
    picks[0] = picks[1] = picks[2] = picks[3] = Pick{};
    stage = -1;
    std::fill(restorePending, restorePending + SELECT_RECORD_COUNT, false);
    recomp_stage_select_set_confirm_hook(recomp_select_memory_note_stage);
    settingsPath = path != nullptr ? path : "";
    featureEnabled = false;
    sessionOnline = online;
    installed = true;
    load();
    note("installed from %s%s", settingsPath.c_str(), online ? " (online)" : "");
}

void recomp_select_memory_set_enabled(bool on)
{
    featureEnabled = on;
    if (!on) std::fill(restorePending, restorePending + SELECT_RECORD_COUNT, false);
}

void recomp_select_memory_set_online(bool online)
{
    sessionOnline = online;
}

void recomp_select_memory_note_stage(uint8_t remembered)
{
    if (!enabled() || remembered >= 0x80u || stage == remembered) return;
    stage = remembered;
    if (!save()) note("could not save stage %u", remembered);
    note("stage %u now remembered", remembered);
}

RecompFunction recomp_select_memory_lookup_manual(uint32_t guest_address)
{
    switch (guest_address) {
    case 0x0011ee20u: return player_reset;
    case 0x00121650u: return setup_new_match;
    case 0x00122fa0u: return confirm_character;
    case 0x001357a0u: return stage_open_grid;
    default: return NULL;
    }
}
