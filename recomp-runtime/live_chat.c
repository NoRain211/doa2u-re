/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "live_chat.h"

#include "input_keyboard_win32.h"
#include "netplay.h"

#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
static SRWLOCK chat_lock = SRWLOCK_INIT;
#else
#include <pthread.h>
static pthread_mutex_t chat_lock = PTHREAD_MUTEX_INITIALIZER;
#define AcquireSRWLockExclusive pthread_mutex_lock
#define ReleaseSRWLockExclusive pthread_mutex_unlock
#endif

static struct {
    bool active;
    bool hidden;
    bool typing;
    uint8_t kid[8];
    char draft[RECOMP_LIVE_CHAT_TEXT_MAX + 1];
    size_t draft_len;
    RecompLiveChatMessage messages[RECOMP_LIVE_CHAT_HISTORY];
    uint32_t head;
    uint32_t count;
    bool t_was_down;
    bool f8_was_down;
    RecompLiveChatSender sender;
} chat;

static void lock(void) { AcquireSRWLockExclusive(&chat_lock); }
static void unlock(void) { ReleaseSRWLockExclusive(&chat_lock); }

static size_t sanitize_line(const char *src, char out[RECOMP_LIVE_CHAT_TEXT_MAX + 1])
{
    size_t n = 0u;
    if (src != NULL) {
        for (const unsigned char *c = (const unsigned char *)src; *c != 0u && n < RECOMP_LIVE_CHAT_TEXT_MAX; ++c) {
            if (*c >= 0x20u && *c <= 0x7eu) out[n++] = (char)*c;
        }
    }
    while (n > 0u && out[n - 1u] == ' ') --n;
    size_t start = 0u;
    while (start < n && out[start] == ' ') ++start;
    if (start > 0u) {
        n -= start;
        memmove(out, out + start, n);
    }
    out[n] = '\0';
    return n;
}

static void push_message_locked(uint64_t xuid, const char *gamertag, const char *text, uint64_t now_ms)
{
    uint32_t slot;
    if (chat.count < RECOMP_LIVE_CHAT_HISTORY) {
        slot = (chat.head + chat.count++) % RECOMP_LIVE_CHAT_HISTORY;
    } else {
        slot = chat.head;
        chat.head = (chat.head + 1u) % RECOMP_LIVE_CHAT_HISTORY;
    }
    RecompLiveChatMessage *msg = &chat.messages[slot];
    memset(msg, 0, sizeof *msg);
    msg->xuid = xuid;
    msg->time_ms = now_ms;
    if (gamertag != NULL) {
        size_t len = strlen(gamertag);
        if (len >= sizeof msg->gamertag) len = sizeof msg->gamertag - 1u;
        memcpy(msg->gamertag, gamertag, len);
    }
    if (text != NULL) {
        size_t len = strlen(text);
        if (len >= sizeof msg->text) len = sizeof msg->text - 1u;
        memcpy(msg->text, text, len);
    }
}

void recomp_live_chat_reset(void)
{
    lock();
    const RecompLiveChatSender saved = chat.sender;
    const bool was_typing = chat.typing;
    memset(&chat, 0, sizeof chat);
    chat.sender = saved;
    unlock();
    if (was_typing) recomp_input_keyboard_want_text(false);
}

void recomp_live_chat_set_sender(RecompLiveChatSender sender)
{
    lock();
    chat.sender = sender;
    unlock();
}

void recomp_live_chat_set_session(bool active, const uint8_t kid[8])
{
    bool close_text = false;
    lock();
    const bool same = active && chat.active && kid != NULL && memcmp(chat.kid, kid, 8u) == 0;
    if (!same) {
        if (chat.typing) close_text = true;
        chat.active = active && kid != NULL;
        chat.typing = false;
        chat.draft_len = 0u;
        chat.draft[0] = '\0';
        chat.head = 0u;
        chat.count = 0u;
        if (chat.active) memcpy(chat.kid, kid, 8u);
        else memset(chat.kid, 0, 8u);
    }
    unlock();
    if (close_text) recomp_input_keyboard_want_text(false);
}

void recomp_live_chat_receive(const uint8_t kid[8], uint64_t xuid, const char *gamertag,
    const char *text, uint64_t now_ms)
{
    if (kid == NULL || text == NULL) return;
    char clean[RECOMP_LIVE_CHAT_TEXT_MAX + 1];
    if (sanitize_line(text, clean) == 0u) return;
    if (recomp_netplay_chat_banned(clean)) return;
    char tag[RECOMP_LIVE_CHAT_TAG_MAX];
    size_t tlen = 0u;
    if (gamertag != NULL) {
        for (const unsigned char *c = (const unsigned char *)gamertag;
             *c != 0u && tlen + 1u < sizeof tag; ++c) {
            if (*c >= 0x20u && *c <= 0x7eu) tag[tlen++] = (char)*c;
        }
    }
    tag[tlen] = '\0';
    if (tlen == 0u || recomp_netplay_name_banned(tag)) strcpy(tag, "PLAYER");

    lock();
    if (chat.active && memcmp(chat.kid, kid, 8u) == 0)
        push_message_locked(xuid, tag, clean, now_ms);
    unlock();
}

bool recomp_live_chat_submit(const char *text, uint64_t now_ms)
{
    char clean[RECOMP_LIVE_CHAT_TEXT_MAX + 1];
    if (sanitize_line(text, clean) == 0u) return false;
    if (recomp_netplay_chat_banned(clean)) {
        lock();
        if (chat.active) push_message_locked(0u, "CHAT", "Message blocked by chat filter.", now_ms);
        unlock();
        return false;
    }
    uint8_t kid[8];
    RecompLiveChatSender sender = NULL;
    bool can_send = false;
    lock();
    if (chat.active && chat.sender != NULL) {
        memcpy(kid, chat.kid, 8u);
        sender = chat.sender;
        can_send = true;
    }
    unlock();
    return can_send && sender(kid, clean);
}

void recomp_live_chat_tick(uint64_t now_ms, bool key_t_down, bool key_f8_down)
{
    char submit_buf[RECOMP_LIVE_CHAT_TEXT_MAX + 1];
    bool do_submit = false;
    bool set_want = false;
    bool want_value = false;
    bool flush_chars = false;

    lock();
    const bool t_pressed = key_t_down && !chat.t_was_down;
    const bool f8_pressed = key_f8_down && !chat.f8_was_down;
    chat.t_was_down = key_t_down;
    chat.f8_was_down = key_f8_down;

    if (!chat.active) {
        if (chat.typing) {
            chat.typing = false;
            chat.draft_len = 0u;
            chat.draft[0] = '\0';
            set_want = true;
            want_value = false;
        }
        unlock();
        if (set_want) recomp_input_keyboard_want_text(want_value);
        return;
    }

    if (f8_pressed) {
        chat.hidden = chat.typing ? true : !chat.hidden;
        if (chat.typing) {
            chat.typing = false;
            chat.draft_len = 0u;
            chat.draft[0] = '\0';
            set_want = true;
            want_value = false;
        }
        unlock();
        if (set_want) recomp_input_keyboard_want_text(want_value);
        return;
    }

    if (!chat.typing) {
        if (t_pressed && !recomp_input_keyboard_text_wanted()) {
            chat.typing = true;
            chat.hidden = false;
            chat.draft_len = 0u;
            chat.draft[0] = '\0';
            set_want = true;
            want_value = true;
            flush_chars = true;
        }
        unlock();
        if (flush_chars) {
            char discard[64];
            (void)recomp_input_keyboard_take_text(discard, sizeof discard);
        }
        if (set_want) recomp_input_keyboard_want_text(want_value);
        return;
    }
    unlock();

    char chars[64];
    const size_t n = recomp_input_keyboard_take_text(chars, sizeof chars);
    if (n != 0u) {
        lock();
        for (size_t i = 0u; i < n && chat.typing; ++i) {
            const unsigned char c = (unsigned char)chars[i];
            if (c == '\r' || c == '\n') {
                memcpy(submit_buf, chat.draft, chat.draft_len + 1u);
                do_submit = chat.draft_len > 0u;
                chat.draft_len = 0u;
                chat.draft[0] = '\0';
                chat.typing = false;
                set_want = true;
                want_value = false;
            } else if (c == 0x1bu) {
                chat.draft_len = 0u;
                chat.draft[0] = '\0';
                chat.typing = false;
                set_want = true;
                want_value = false;
            } else if (c == '\b') {
                if (chat.draft_len > 0u) chat.draft[--chat.draft_len] = '\0';
            } else if (c >= 0x20u && c <= 0x7eu && chat.draft_len < RECOMP_LIVE_CHAT_TEXT_MAX) {
                chat.draft[chat.draft_len++] = (char)c;
                chat.draft[chat.draft_len] = '\0';
            }
        }
        unlock();
    }
    if (set_want) recomp_input_keyboard_want_text(want_value);
    if (do_submit) (void)recomp_live_chat_submit(submit_buf, now_ms);
}

bool recomp_live_chat_typing(void)
{
    lock();
    const bool typing = chat.typing;
    unlock();
    return typing;
}

static bool has_visible_messages_locked(uint64_t now_ms)
{
    for (uint32_t i = 0u; i < chat.count; ++i) {
        const RecompLiveChatMessage *msg = &chat.messages[(chat.head + i) % RECOMP_LIVE_CHAT_HISTORY];
        if (now_ms >= msg->time_ms && now_ms - msg->time_ms < RECOMP_LIVE_CHAT_FADE_MS) return true;
    }
    return false;
}

bool recomp_live_chat_should_draw(uint64_t now_ms)
{
    lock();
    const bool draw = chat.active && !chat.hidden &&
        (chat.typing || has_visible_messages_locked(now_ms));
    unlock();
    return draw;
}

bool recomp_live_chat_snapshot(RecompLiveChatSnapshot *out, uint64_t now_ms)
{
    if (out == NULL) return false;
    memset(out, 0, sizeof *out);
    lock();
    out->active = chat.active;
    out->hidden = chat.hidden;
    out->typing = chat.typing;
    out->now_ms = now_ms;
    if (!chat.active || chat.hidden) {
        unlock();
        return false;
    }
    memcpy(out->draft, chat.draft, chat.draft_len + 1u);
    for (uint32_t i = 0u; i < chat.count; ++i) {
        const RecompLiveChatMessage *msg = &chat.messages[(chat.head + i) % RECOMP_LIVE_CHAT_HISTORY];
        if (!chat.typing && now_ms >= msg->time_ms && now_ms - msg->time_ms >= RECOMP_LIVE_CHAT_FADE_MS)
            continue;
        out->messages[out->count++] = *msg;
    }
    const bool draw = out->typing || out->count > 0u;
    unlock();
    return draw;
}
