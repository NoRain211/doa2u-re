/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_LIVE_CHAT_H
#define DOA2U_RECOMP_LIVE_CHAT_H

/* Twitch-style in-game and spectator text chat overlay state. Lives strictly
   in host memory (never touches guest RAM or rollback snapshots). */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    RECOMP_LIVE_CHAT_HISTORY = 24,
    RECOMP_LIVE_CHAT_TEXT_MAX = 180,
    RECOMP_LIVE_CHAT_TAG_MAX = 16,
    RECOMP_LIVE_CHAT_FADE_MS = 10000,
    RECOMP_LIVE_CHAT_HOLD_MS = 8000,
};

typedef struct RecompLiveChatMessage {
    uint64_t xuid; /* 0 for a local system notice */
    char gamertag[RECOMP_LIVE_CHAT_TAG_MAX];
    char text[RECOMP_LIVE_CHAT_TEXT_MAX + 1];
    uint64_t time_ms;
} RecompLiveChatMessage;

typedef struct RecompLiveChatSnapshot {
    bool active;
    bool hidden;
    bool typing;
    uint64_t now_ms;
    char draft[RECOMP_LIVE_CHAT_TEXT_MAX + 1];
    uint32_t count;
    RecompLiveChatMessage messages[RECOMP_LIVE_CHAT_HISTORY];
} RecompLiveChatSnapshot;

typedef bool (*RecompLiveChatSender)(const uint8_t kid[8], const char *text);

void recomp_live_chat_reset(void);
void recomp_live_chat_set_sender(RecompLiveChatSender sender);
/* Called each frame with whether the local player is in a Live session and its
   8-byte session id. Leaving or switching sessions clears history and draft. */
void recomp_live_chat_set_session(bool active, const uint8_t kid[8]);
/* Appends a chat message received from the matchmaker (drops mismatched session
   or messages rejected by the client-side slur filter). */
void recomp_live_chat_receive(const uint8_t kid[8], uint64_t xuid, const char *gamertag,
    const char *text, uint64_t now_ms);
/* Submits a local chat line; runs the slur filter first and shows a local
   notice when blocked. Returns true when handed to the sender. */
bool recomp_live_chat_submit(const char *text, uint64_t now_ms);
/* Processes hotkeys (T to open chat input, F8 to toggle visibility) and drains
   typed characters while typing. */
void recomp_live_chat_tick(uint64_t now_ms, bool key_t_down, bool key_f8_down);
bool recomp_live_chat_typing(void);
/* Thread-safe queries for the presenter's ImGui overlay pass. */
bool recomp_live_chat_should_draw(uint64_t now_ms);
bool recomp_live_chat_snapshot(RecompLiveChatSnapshot *out, uint64_t now_ms);

#ifdef __cplusplus
}
#endif

#endif
