/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "select_memory.h"
#include "settings_file.h"
#include "stage_select.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>

RecompRuntime recomp_runtime;
uint8_t *recomp_fast_ram;

namespace {

enum {
    STACK = 0x00001000u,
    RECORDS = 0x00df56b0u,
    RECORD_COUNT = 4u,
    RECORD_STRIDE = 0x40u,
    SELECTED_MODE = 0x00df57b4u,
    ONLINE_FLAG = 0x00f252a4u,
    SIDE_IN_USE = 0x008a56d4u,
};

uint8_t stack[0x200]; /* at 0x0f00; the arguments start at 0x1000 */
uint8_t records[RECORD_COUNT * RECORD_STRIDE];
uint32_t selectedMode;
uint8_t onlineFlag;
uint8_t sideInUse[4];

/* The lifted routines the module calls, standing in for the game. */
uint8_t nextCharacter, nextCursor;
uint32_t nextPickSlot = 0xffffffffu; /* override for select_get_pick_slot_index; 0xffffffff uses the record's side */
uint32_t lastGroupSide = 0xffffffffu, lastIdSide = 0xffffffffu; /* the side each costume routine was given */

uint8_t characterAt(uint8_t cursor) { return cursor == 3u ? 7u : cursor == 2u ? 6u : cursor == 0u ? 5u : 0xffu; }
uint8_t cursorOf(uint8_t character) { return character == 7u ? 3u : character == 6u ? 2u : character == 5u ? 0u : 8u; }
uint8_t groupsOf(uint8_t character) { return character == 7u ? 3u : 1u; }

uint32_t arg(unsigned index) { return *recomp_memory_u32(recomp_runtime.registers.esp + 4u * index); }

uint8_t *record(unsigned pad) { return &records[pad * RECORD_STRIDE]; }

int failures;

void check(bool condition, const char *what)
{
    if (condition) return;
    std::fprintf(stderr, "FAIL select memory: %s\n", what);
    ++failures;
}

} // namespace

uint8_t *recomp_memory(uint32_t address, size_t width)
{
    if (address >= STACK - 0x100u && address + width <= STACK - 0x100u + sizeof stack)
        return &stack[address - (STACK - 0x100u)];
    if (address >= RECORDS && address + width <= RECORDS + sizeof records) return &records[address - RECORDS];
    if (address == SELECTED_MODE && width == 4u) return reinterpret_cast<uint8_t *>(&selectedMode);
    if (address == ONLINE_FLAG && width == 1u) return &onlineFlag;
    if (address >= SIDE_IN_USE && address + width <= SIDE_IN_USE + sizeof sideInUse) return &sideInUse[address - SIDE_IN_USE];
    std::abort();
}

uint32_t *recomp_memory_u32_checked(uint32_t address)
{
    return reinterpret_cast<uint32_t *>(recomp_memory(address, 4u));
}

uint32_t openedRow;

/* The game's own select_player_reset: the pad's default (character 5, cursor
   0, costume group 0). */
extern "C" {
void sub_0011EE20(void)
{
    uint8_t *fields = reinterpret_cast<uint8_t *>(recomp_memory(recomp_runtime.registers.ecx, RECORD_STRIDE));
    fields[0x12] = 5u;
    fields[0x14] = 0u;
    fields[0] = 0u;
}

/* select_confirm_character: commit what the screen is showing. */
void sub_00122FA0(void)
{
    const uint32_t slot = arg(2u);
    uint8_t *fields = record(slot);
    fields[0x12] = nextCharacter;
    fields[0x13] = 0u;
    fields[0x14] = nextCursor;
    fields[nextCursor] = 1u;
    recomp_runtime.registers.eax = 1u;
}

/* stage_select_open_grid: keeps the row it was given. */
void sub_001357A0(void) { openedRow = arg(1u); }

void sub_0011E360(void) { recomp_runtime.registers.eax = cursorOf(static_cast<uint8_t>(arg(1u))); }
void sub_0011E250(void) { recomp_runtime.registers.eax = characterAt(static_cast<uint8_t>(arg(1u))); }
void sub_0011E410(void)
{
    lastGroupSide = arg(2u);
    recomp_runtime.registers.eax = groupsOf(static_cast<uint8_t>(arg(1u)));
}
void sub_0011E570(void)
{
    lastIdSide = arg(4u);
    recomp_runtime.registers.eax = arg(2u) & 0xffu; /* group -> costume id */
}
void sub_0011EFF0(void)
{
    const uint8_t *fields = recomp_memory(arg(1u), RECORD_STRIDE);
    recomp_runtime.registers.eax = nextPickSlot != 0xffffffffu ? nextPickSlot : fields[0x18];
}
/* select_setup_new_match: clears each record's costume group array [0..15],
   leaving character (+0x12), costume (+0x13) and cursor (+0x14) intact. */
void sub_00121650(void)
{
    for (unsigned pad = 0u; pad < RECORD_COUNT; ++pad) std::memset(record(pad), 0, 16u);
    recomp_runtime.registers.eax = 0u;
}
}

/* stage_select.c's row lookup, standing in for the game's list: stage 3 is
   row 5, anything else is not listed. */
extern "C" uint8_t recomp_stage_select_row_for_stage(uint8_t stage) { return stage == 3u ? 5u : 0xffu; }
unsigned shownStage = 0xffffu;
extern "C" void recomp_stage_select_show_stage(uint8_t stage) { shownStage = stage; }
RecompStageConfirmHook stageConfirmHook;
extern "C" void recomp_stage_select_set_confirm_hook(RecompStageConfirmHook hook) { stageConfirmHook = hook; }

namespace {

void resetStack(uint32_t argument)
{
    std::memset(stack, 0, sizeof stack);
    recomp_runtime.registers.esp = STACK;
    *recomp_memory_u32(STACK) = 0xdeadbeefu; /* return address */
    *recomp_memory_u32(STACK + 4u) = argument;
}

void resetPad(unsigned pad, uint32_t argument)
{
    resetStack(argument);
    recomp_runtime.registers.ecx = RECORDS + pad * RECORD_STRIDE;
    recomp_select_memory_lookup_manual(0x0011ee20u)();
}

void setupNewMatch()
{
    std::memset(stack, 0, sizeof stack);
    recomp_runtime.registers.esp = STACK;
    *recomp_memory_u32(STACK) = 0xdeadbeefu;
    recomp_select_memory_lookup_manual(0x00121650u)();
}

void confirmPad(unsigned pad)
{
    std::memset(stack, 0, sizeof stack);
    recomp_runtime.registers.esp = STACK;
    *recomp_memory_u32(STACK) = 0xdeadbeefu;
    *recomp_memory_u32(STACK + 4u) = RECORDS - 0x18u; /* g_frontend_menu_state */
    *recomp_memory_u32(STACK + 8u) = pad;
    *recomp_memory_u32(STACK + 12u) = 0u;
    recomp_select_memory_lookup_manual(0x00122fa0u)();
}

uint32_t openStageGrid(uint32_t row)
{
    std::memset(stack, 0, sizeof stack);
    recomp_runtime.registers.esp = STACK;
    *recomp_memory_u32(STACK) = 0xdeadbeefu;
    *recomp_memory_u32(STACK + 4u) = row;
    openedRow = 0xffffffffu;
    recomp_select_memory_lookup_manual(0x001357a0u)();
    return openedRow;
}

void freshRecords()
{
    std::memset(records, 0, sizeof records);
    /* A record's side is not its index: pad 0 plays side 3, and so on. */
    for (unsigned pad = 0u; pad < RECORD_COUNT; ++pad) record(pad)[0x18] = static_cast<uint8_t>(RECORD_COUNT - 1u - pad);
    std::memset(sideInUse, 1, sizeof sideInUse);
}

void writePicks(const std::filesystem::path &path, const std::string &text)
{
    recomp_settings_write(path, text);
}

bool test_opt_in_default_off()
{
    const std::filesystem::path path = std::filesystem::temp_directory_path() / "doa2u-select-memory-test.json";
    writePicks(path, "{\"pick0Character\":7,\"pick0Costume\":2,\"stage\":3}");
    selectedMode = 0u;
    onlineFlag = 0u;
    recomp_select_memory_install(path.string().c_str(), false);
    freshRecords();
    resetPad(0u, 0xffu);
    setupNewMatch();
    check(record(0u)[0x12] == 5u && record(0u)[0x14] == 0u, "off by default keeps character default");
    check(openStageGrid(2u) == 2u, "off by default keeps stage default");
    /* Confirming while off does not overwrite the saved picks or stage. */
    nextCharacter = 6u;
    nextCursor = 2u;
    confirmPad(0u);
    recomp_select_memory_note_stage(10u);
    /* Turning Remember Picks on applies the saved picks at once. */
    recomp_select_memory_set_enabled(true);
    freshRecords();
    resetPad(0u, 0xffu);
    check(record(0u)[0x12] == 7u && record(0u)[0x14] == 3u, "enabling applies saved character");
    check(openStageGrid(2u) == 5u, "enabling applies saved stage");
    recomp_select_memory_set_enabled(false);
    freshRecords();
    resetPad(0u, 0xffu);
    check(record(0u)[0x12] == 5u, "disabling restores defaults immediately");
    std::filesystem::remove(path);
    return failures == 0;
}

bool test_applies_pick()
{
    const std::filesystem::path path = std::filesystem::temp_directory_path() / "doa2u-select-memory-test.json";
    writePicks(path, "{\"pick0Character\":7,\"pick0Costume\":2,\"stage\":3}");
    selectedMode = 0u;
    onlineFlag = 0u;
    recomp_select_memory_install(path.string().c_str(), false);
    recomp_select_memory_set_enabled(true);
    freshRecords();
    resetPad(0u, 0xffu);
    check(record(0u)[0x12] == 7u, "character");
    check(record(0u)[0x14] == 3u, "cursor");
    check(record(0u)[3] == 2u, "costume group");
    check(record(0u)[0x13] == 2u, "costume id follows the group");
    check(lastGroupSide == 3u && lastIdSide == 3u, "reset passes the record's side");
    check(recomp_runtime.registers.esp == STACK + 8u, "reset pops its argument");
    /* select_setup_new_match clears the group array [0..15] right after
       select_init_new_match; setup_new_match restores it immediately before
       the preview loads or the costume list opens. */
    record(0u)[0x13] = 0u;
    setupNewMatch();
    check(recomp_runtime.registers.esp == STACK + 4u, "setup pops only the return address");
    check(record(0u)[3] == 2u && record(0u)[0x13] == 2u, "setup restores costume group before preview");
    check(lastGroupSide == 3u && lastIdSide == 3u, "costume routines get the record's side, not its index");
    /* A second setup call without a fresh reset does not restore the remembered group; the game's clear leaves it 0. */
    record(0u)[3] = 1u;
    record(0u)[0x13] = 1u;
    setupNewMatch();
    check(record(0u)[3] == 0u && record(0u)[0x13] == 1u, "restore runs once per reset");
    resetPad(1u, 0xffu);
    check(record(1u)[0x12] == 5u, "another pad keeps its default");
    /* A cursor argument other than 0xff is the game's own restore; leave it. */
    resetPad(0u, 1u);
    check(record(0u)[0x12] == 5u && record(0u)[0x14] == 0u, "explicit cursor untouched");
    std::filesystem::remove(path);
    return failures == 0;
}

bool test_earned_only()
{
    const std::filesystem::path path = std::filesystem::temp_directory_path() / "doa2u-select-memory-test.json";
    /* Character 7 has three costume groups; 9 was not earned. */
    writePicks(path, "{\"pick0Character\":7,\"pick0Costume\":9}");
    recomp_select_memory_install(path.string().c_str(), false);
    recomp_select_memory_set_enabled(true);
    freshRecords();
    record(0u)[3] = 2u; /* last session's group, still unlocked */
    resetPad(0u, 0xffu);
    check(record(0u)[0x12] == 7u, "earned character");
    check(record(0u)[3] == 0u, "unearned costume falls back to group 0");
    /* A locked character (not on the grid) is not preselected. */
    writePicks(path, "{\"pick0Character\":9,\"pick0Costume\":0}");
    recomp_select_memory_install(path.string().c_str(), false);
    recomp_select_memory_set_enabled(true);
    freshRecords();
    resetPad(0u, 0xffu);
    check(record(0u)[0x12] == 5u && record(0u)[0x14] == 0u, "locked character untouched");
    std::filesystem::remove(path);
    return failures == 0;
}

bool test_remembers_confirmation()
{
    const std::filesystem::path path = std::filesystem::temp_directory_path() / "doa2u-select-memory-test.json";
    std::filesystem::remove(path);
    recomp_select_memory_install(path.string().c_str(), false);
    recomp_select_memory_set_enabled(true);
    freshRecords();
    nextCharacter = 7u;
    nextCursor = 3u;
    confirmPad(1u);
    check(recomp_runtime.registers.esp == STACK + 4u, "confirm pops only the return address");
    check(std::filesystem::is_regular_file(path), "confirmation saved");
    /* A restart reads the file back. */
    recomp_select_memory_install(path.string().c_str(), false);
    recomp_select_memory_set_enabled(true);
    freshRecords();
    resetPad(1u, 0xffu);
    check(record(1u)[0x12] == 7u && record(1u)[0x14] == 3u && record(1u)[3] == 1u,
        "confirmed pick restored");
    /* A pad picking for the opposing CPU side (Sparring / 1P VS CPU) is not remembered. */
    nextCharacter = 6u;
    nextCursor = 2u;
    nextPickSlot = (record(1u)[0x18] ^ 1u) & 1u;
    confirmPad(1u);
    nextPickSlot = 0xffffffffu;
    recomp_select_memory_install(path.string().c_str(), false);
    recomp_select_memory_set_enabled(true);
    freshRecords();
    resetPad(1u, 0xffu);
    check(record(1u)[0x12] == 7u, "opposing CPU pick ignored");
    /* A side no human plays (a CPU) is not remembered. */
    nextCharacter = 6u;
    nextCursor = 2u;
    sideInUse[record(1u)[0x18]] = 0u;
    confirmPad(1u);
    sideInUse[record(1u)[0x18]] = 1u;
    recomp_select_memory_install(path.string().c_str(), false);
    recomp_select_memory_set_enabled(true);
    freshRecords();
    resetPad(1u, 0xffu);
    check(record(1u)[0x12] == 7u, "CPU side ignored");
    /* Random and locked slots are not remembered. */
    nextCharacter = 0xffu;
    confirmPad(1u);
    recomp_select_memory_install(path.string().c_str(), false);
    recomp_select_memory_set_enabled(true);
    freshRecords();
    resetPad(1u, 0xffu);
    check(record(1u)[0x12] == 7u, "random slot ignored");
    /* A cursor past the costume group array (it ends at the character field) is not trusted. */
    nextCharacter = 6u;
    nextCursor = 0x12u;
    confirmPad(1u);
    recomp_select_memory_install(path.string().c_str(), false);
    recomp_select_memory_set_enabled(true);
    freshRecords();
    resetPad(1u, 0xffu);
    check(record(1u)[0x12] == 7u, "cursor past the groups ignored");
    std::filesystem::remove(path);
    return failures == 0;
}

bool test_online_stands_down()
{
    const std::filesystem::path path = std::filesystem::temp_directory_path() / "doa2u-select-memory-test.json";
    writePicks(path, "{\"pick0Character\":7,\"pick0Costume\":2,\"stage\":3}");
    recomp_select_memory_install(path.string().c_str(), true);
    recomp_select_memory_set_enabled(true);
    freshRecords();
    resetPad(0u, 0xffu);
    check(record(0u)[0x12] == 5u, "online session keeps defaults");
    nextCharacter = 7u;
    nextCursor = 3u;
    confirmPad(0u);
    recomp_select_memory_install(path.string().c_str(), false);
    recomp_select_memory_set_enabled(true);
    recomp_select_memory_set_online(true);
    resetPad(0u, 0xffu);
    check(record(0u)[0x12] == 5u, "logged-on game keeps defaults");
    /* The game's Live select state also stands the module down. */
    recomp_select_memory_set_online(false);
    selectedMode = 0x12u;
    onlineFlag = 1u;
    resetPad(0u, 0xffu);
    check(record(0u)[0x12] == 5u, "Live select state keeps defaults");
    selectedMode = 0u;
    onlineFlag = 0u;
    std::filesystem::remove(path);
    return failures == 0;
}

bool test_stage()
{
    const std::filesystem::path path = std::filesystem::temp_directory_path() / "doa2u-select-memory-test.json";
    writePicks(path, "{\"stage\":3}");
    recomp_select_memory_install(path.string().c_str(), false);
    recomp_select_memory_set_enabled(true);
    check(stageConfirmHook == recomp_select_memory_note_stage, "install wires stage confirms to the picks");
    check(openStageGrid(2u) == 5u, "stage opens on its row");
    check(shownStage == 3u, "its row shows the remembered variant");
    check(recomp_runtime.registers.esp == STACK + 4u, "open pops only the return address");
    /* A stage outside the list keeps the game's default row. */
    recomp_select_memory_note_stage(40u);
    check(std::filesystem::is_regular_file(path), "stage saved");
    check(openStageGrid(2u) == 2u, "unlisted stage keeps the default");
    /* Stage 3 again, then a confirmed random row does not replace it. */
    recomp_select_memory_note_stage(3u);
    recomp_select_memory_install(path.string().c_str(), false);
    recomp_select_memory_set_enabled(true);
    check(openStageGrid(2u) == 5u, "stage restored from the file");
    recomp_select_memory_note_stage(0xffu);
    recomp_select_memory_install(path.string().c_str(), false);
    recomp_select_memory_set_enabled(true);
    check(openStageGrid(2u) == 5u, "random stage ignored");
    std::filesystem::remove(path);
    return failures == 0;
}

} // namespace

int main()
{
    if (recomp_select_memory_lookup_manual(0x0011ee21u) != NULL) return 1;
    if (recomp_select_memory_lookup_manual(0x00123760u) != NULL) return 1;
    if (!test_opt_in_default_off()) return 1;
    if (!test_applies_pick()) return 1;
    if (!test_earned_only()) return 1;
    if (!test_remembers_confirmation()) return 1;
    if (!test_online_stands_down()) return 1;
    if (!test_stage()) return 1;
    return failures == 0 ? 0 : 1;
}
