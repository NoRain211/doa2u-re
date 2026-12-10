/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "live_chat.h"
#include "input_keyboard_win32.h"

#include <stdio.h>
#include <string.h>

static int failures;

static void check(const char *name, bool ok)
{
    if (!ok) {
        fprintf(stderr, "FAIL live_chat: %s\n", name);
        ++failures;
    }
}

static uint8_t sent_kid[8];
static char sent_text[RECOMP_LIVE_CHAT_TEXT_MAX + 1];
static unsigned sent_count;

static bool fake_sender(const uint8_t kid[8], const char *text)
{
    memcpy(sent_kid, kid, 8u);
    strncpy(sent_text, text, sizeof sent_text - 1u);
    sent_text[sizeof sent_text - 1u] = '\0';
    ++sent_count;
    return true;
}

/* The snapshot copies chat.typing before its draw-status return, so read the field alone. */
static bool chat_typing(void)
{
    RecompLiveChatSnapshot snap;
    (void)recomp_live_chat_snapshot(&snap, 0u);
    return snap.typing;
}

int main(void)
{
    static const uint8_t kid_a[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    static const uint8_t kid_b[8] = {9, 8, 7, 6, 5, 4, 3, 2};
    RecompLiveChatSnapshot snap;

    recomp_input_keyboard_reset();
    recomp_live_chat_reset();
    recomp_live_chat_set_sender(fake_sender);

    check("inactive draws nothing", !recomp_live_chat_should_draw(1000u));
    recomp_live_chat_set_session(true, kid_a);

    /* Open chat with T; opening 't' char must be flushed and not appear in draft. */
    recomp_input_keyboard_char('t');
    recomp_live_chat_tick(1000u, true, false);
    check("typing opened", recomp_input_keyboard_text_wanted() && recomp_live_chat_snapshot(&snap, 1000u) && snap.typing);
    check("opening t flushed", recomp_live_chat_snapshot(&snap, 1000u) && snap.draft[0] == '\0');

    /* Type message with backspace and submit with Enter. */
    recomp_live_chat_tick(1016u, false, false);
    const char *typed = "gg wpx\b!\r";
    for (const char *c = typed; *c != '\0'; ++c) recomp_input_keyboard_char((uint32_t)(unsigned char)*c);
    recomp_live_chat_tick(1032u, false, false);
    (void)recomp_live_chat_snapshot(&snap, 1032u);
    check("typing closed after enter", !recomp_input_keyboard_text_wanted() && !snap.typing);
    check("sent clean line", sent_count == 1u && memcmp(sent_kid, kid_a, 8u) == 0 && strcmp(sent_text, "gg wp!") == 0);

    /* Slur blocked client-side on submit with a local notice. */
    check("slur blocked on send", !recomp_live_chat_submit("go away n i g g e r", 1100u));
    check("blocked message not sent", sent_count == 1u);
    check("local notice shown", recomp_live_chat_snapshot(&snap, 1100u) && snap.count == 1u && snap.messages[0].xuid == 0u);

    /* Receive normal message and drop banned or mismatched-session messages. */
    recomp_live_chat_receive(kid_b, 42u, "Stranger", "wrong lobby", 1200u);
    recomp_live_chat_receive(kid_a, 42u, "BadGuy", "f a g g o t", 1200u);
    recomp_live_chat_receive(kid_a, 42u, "Hayabusa", "great hit, leroy!", 1250u);
    check("only valid message received",
        recomp_live_chat_snapshot(&snap, 1250u) && snap.count == 2u &&
        strcmp(snap.messages[1].gamertag, "Hayabusa") == 0 &&
        strcmp(snap.messages[1].text, "great hit, leroy!") == 0);

    /* Auto-fade after RECOMP_LIVE_CHAT_FADE_MS when not typing. */
    check("faded after window", !recomp_live_chat_should_draw(1250u + RECOMP_LIVE_CHAT_FADE_MS));

    /* F8 hides and unhides chat, including cancelling an open input box. */
    recomp_live_chat_receive(kid_a, 43u, "Kasumi", "rematch?", 20000u);
    check("visible before hide", recomp_live_chat_should_draw(20050u));
    recomp_live_chat_tick(20055u, true, false);
    check("typing opened before F8", recomp_input_keyboard_text_wanted() && recomp_live_chat_snapshot(&snap, 20055u) && snap.typing);
    recomp_live_chat_tick(20060u, false, true);
    (void)recomp_live_chat_snapshot(&snap, 20060u);
    check("F8 while typing cancels input and hides chat",
        !recomp_input_keyboard_text_wanted() && !snap.typing && snap.hidden && !recomp_live_chat_should_draw(20060u));
    recomp_live_chat_tick(20070u, false, false);
    recomp_live_chat_tick(20080u, false, true);
    check("shown after second F8", recomp_live_chat_should_draw(20080u));

    /* Switching session clears history. */
    recomp_live_chat_set_session(true, kid_b);
    check("session change clears history", !recomp_live_chat_should_draw(20100u));

    /* Posting with Enter or cancelling with Esc/F8 must swallow held keys from
       gamepad sampling until released, while preserving F8 hotkey polling. */
    uint8_t keys[RECOMP_INPUT_KEY_COUNT];
    recomp_input_keyboard_reset();
    recomp_live_chat_tick(20150u, false, false);
    recomp_live_chat_tick(20200u, true, false);
    check("reopened chat for swallow check", chat_typing() && recomp_input_keyboard_text_wanted());
    recomp_input_keyboard_event('S', true);
    recomp_input_keyboard_char('s');
    recomp_input_keyboard_event(0x0du, true);
    recomp_input_keyboard_char('\r');
    recomp_live_chat_tick(20216u, false, false);
    check("closed after post", !chat_typing() && !recomp_input_keyboard_text_wanted());
    recomp_input_keyboard_sample(keys);
    check("held Enter and S swallowed after post", !keys[0x0du] && !keys['S']);
    recomp_input_keyboard_event(0x0du, false);
    recomp_input_keyboard_event(0x0du, true);
    recomp_input_keyboard_sample(keys);
    check("fresh Enter works after release", keys[0x0du] == 1u && !keys['S']);
    recomp_input_keyboard_reset();

    recomp_live_chat_tick(20300u, true, false);
    recomp_input_keyboard_event(0x1bu, true);
    recomp_input_keyboard_char(0x1bu);
    recomp_live_chat_tick(20316u, false, false);
    recomp_input_keyboard_sample(keys);
    check("held Esc swallowed after cancel", !chat_typing() && !keys[0x1bu]);
    recomp_input_keyboard_reset();

    recomp_live_chat_tick(20400u, true, false);
    recomp_input_keyboard_event(0x77u, true);
    recomp_input_keyboard_sample(keys);
    check("F8 polled while typing", !keys[0x77u] && recomp_input_keyboard_poll_key(0x77u));
    recomp_live_chat_tick(20416u, false, recomp_input_keyboard_poll_key(0x77u));
    recomp_input_keyboard_sample(keys);
    check("held F8 swallowed for game but still polled for chat",
        !chat_typing() && !keys[0x77u] && recomp_input_keyboard_poll_key(0x77u));
    recomp_input_keyboard_reset();

    if (failures != 0) return 1;
    puts("PASS live chat handles typing, hotkeys, filtering, fading, and session transitions");
    return 0;
}
