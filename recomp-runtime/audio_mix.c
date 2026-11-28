/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "audio_mix.h"
#include "audio_output.h"

#include <stdbool.h>
#include <stdio.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
static volatile LONG mix_lock;
static void lock(void) { while (InterlockedExchange(&mix_lock, 1) != 0) { } }
static void unlock(void) { InterlockedExchange(&mix_lock, 0); }
#else
#include <stdatomic.h>
static atomic_flag mix_lock = ATOMIC_FLAG_INIT;
static void lock(void) { while (atomic_flag_test_and_set_explicit(&mix_lock, memory_order_acquire)) { } }
static void unlock(void) { atomic_flag_clear_explicit(&mix_lock, memory_order_release); }
#endif

/* 20 log10(step / 10) in hundredths of a dB; step 0 is the backends' mute. */
static const int32_t STEP_DB[RECOMP_AUDIO_VOLUME_STEPS + 1u] = {
    -10000, -2000, -1398, -1046, -796, -602, -444, -310, -194, -92, 0
};

static int32_t master_db;
static int32_t logged_offset[RECOMP_AUDIO_CATEGORY_COUNT]; /* offset - 1, so zero (offsets are <= 0) means never logged */
static int32_t category_db[RECOMP_AUDIO_CATEGORY_COUNT];
static const uint8_t ROW_CATEGORY[RECOMP_AUDIO_VOLUME_COUNT] = {
    RECOMP_AUDIO_EFFECTS, RECOMP_AUDIO_MUSIC, RECOMP_AUDIO_VOICE, RECOMP_AUDIO_EFFECTS
};
static uint8_t slot_category[RECOMP_AUDIO_OUTPUT_SLOTS] = {
    [RECOMP_AUDIO_OUTPUT_MOVIE_SLOT] = RECOMP_AUDIO_VOICE,
    [RECOMP_AUDIO_OUTPUT_HIT_VOICE_SLOT] = RECOMP_AUDIO_VOICE,
    [RECOMP_AUDIO_OUTPUT_HIT_VOICE_SLOT + 1u] = RECOMP_AUDIO_VOICE,
    [RECOMP_AUDIO_OUTPUT_JUKEBOX_SLOT] = RECOMP_AUDIO_MUSIC,
};

int32_t recomp_audio_mix_step_db(unsigned step)
{
    return STEP_DB[step <= RECOMP_AUDIO_VOLUME_STEPS ? step : RECOMP_AUDIO_VOLUME_STEPS];
}

void recomp_audio_mix_set_row(unsigned row, unsigned step)
{
    if (row >= RECOMP_AUDIO_VOLUME_COUNT || step > RECOMP_AUDIO_VOLUME_STEPS) return;
    lock();
    if (row == RECOMP_AUDIO_VOLUME_MASTER) master_db = STEP_DB[step];
    else category_db[ROW_CATEGORY[row]] = STEP_DB[step];
    unlock();
    fprintf(stderr, "recomp audio: volume row=%u step=%u db=%d\n", row, step, STEP_DB[step]);
}

unsigned recomp_audio_mix_row(unsigned row)
{
    if (row >= RECOMP_AUDIO_VOLUME_COUNT) return RECOMP_AUDIO_VOLUME_STEPS;
    lock();
    const int32_t db = row == RECOMP_AUDIO_VOLUME_MASTER ? master_db : category_db[ROW_CATEGORY[row]];
    unlock();
    for (unsigned step = 0u; step <= RECOMP_AUDIO_VOLUME_STEPS; ++step)
        if (STEP_DB[step] == db) return step;
    return RECOMP_AUDIO_VOLUME_STEPS;
}

void recomp_audio_mix_set_slot(uint32_t slot, unsigned category)
{
    if (slot >= RECOMP_AUDIO_OUTPUT_SLOTS || category >= RECOMP_AUDIO_CATEGORY_COUNT) return;
    lock();
    slot_category[slot] = (uint8_t)category;
    unlock();
}

unsigned recomp_audio_mix_slot_category(uint32_t slot)
{
    if (slot >= RECOMP_AUDIO_OUTPUT_SLOTS) return RECOMP_AUDIO_EFFECTS;
    lock();
    const unsigned category = slot_category[slot];
    unlock();
    return category;
}

int32_t recomp_audio_mix_category_db(unsigned category)
{
    if (category >= RECOMP_AUDIO_CATEGORY_COUNT) return 0;
    lock();
    const int32_t db = category_db[category];
    unlock();
    return db;
}

int32_t recomp_audio_mix_adjust(uint32_t slot, int32_t volume_hundredth_db)
{
    unsigned category = RECOMP_AUDIO_EFFECTS;
    int32_t offset;
    bool changed = false;
    lock();
    offset = master_db;
    if (slot < RECOMP_AUDIO_OUTPUT_SLOTS) category = slot_category[slot];
    offset += category_db[category];
    if (logged_offset[category] != offset - 1) { logged_offset[category] = offset - 1; changed = true; }
    unlock();
    /* One line per category each time its Master-plus-row offset changes: the evidence a row scaled it. */
    if (changed) fprintf(stderr, "recomp audio: gain category=%u slot=%u offset_db=%d\n", category, slot, offset);
    int64_t db = (int64_t)volume_hundredth_db + offset;
    return db < -10000 ? -10000 : db > 0 ? 0 : (int32_t)db;
}

unsigned recomp_audio_mix_sound_category(unsigned sound_category)
{
    if (sound_category == 0x15u || sound_category == 0x24u) return RECOMP_AUDIO_MUSIC;
    if (sound_category >= 0x16u && sound_category <= 0x19u) return RECOMP_AUDIO_VOICE;
    return RECOMP_AUDIO_EFFECTS;
}

unsigned recomp_audio_mix_format_category(uint32_t rate, uint32_t bits, uint32_t channels)
{
    if (rate != 44100u || bits != 16u) return RECOMP_AUDIO_EFFECTS;
    if (channels == 2u) return RECOMP_AUDIO_MUSIC;
    if (channels == 1u) return RECOMP_AUDIO_VOICE;
    return RECOMP_AUDIO_EFFECTS;
}
