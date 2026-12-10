// SPDX-License-Identifier: GPL-3.0-or-later
/* Voice Chat's microphone state (voice_capture_sdl.cpp) on SDL's dummy audio
   driver: Muted is the default, On unmutes, Off turns voice off, and a
   microphone opened while muted holds no device until F7 unmutes it. The "off"
   and "on" runs have RECOMP_VOICE=0 and RECOMP_VOICE=1 (CMakeLists.txt). */
#include "voice_capture.h"

#include <SDL3/SDL.h>

#include <cstdio>
#include <cstring>

namespace {

int failures;

void expect(const char *name, bool ok)
{
    if (!ok) {
        std::fprintf(stderr, "FAIL voice_capture: %s\n", name);
        ++failures;
    }
}

unsigned source_calls;
uint32_t source(uint8_t *out, uint32_t bytes)
{
    ++source_calls;
    std::memset(out, 0x5a, bytes);
    return bytes;
}

bool enabled() { return recomp_voice_capture_enabled(); }
bool muted() { return recomp_voice_capture_muted(); }

// The dummy driver records silence in real time: wait up to half a second for a 20 ms frame.
bool hostFrame()
{
    int16_t pcm[960];
    for (int i = 0; i < 50; ++i) {
        if (recomp_voice_capture_host_read(pcm, 960u) == 960u) return true;
        SDL_Delay(10);
    }
    return false;
}

}  // namespace

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "";
    SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");
    if (std::strcmp(mode, "off") == 0) {
        recomp_voice_capture_set_chat(RECOMP_VOICE_CHAT_ON);
        expect("RECOMP_VOICE=0 outranks On", !enabled() && muted());
        expect("RECOMP_VOICE=0 opens no microphone",
            !recomp_voice_capture_host_open() && !recomp_voice_capture_open(16000u, 1u, 16u));
    } else if (std::strcmp(mode, "on") == 0) {
        recomp_voice_capture_set_chat(RECOMP_VOICE_CHAT_MUTED);
        expect("RECOMP_VOICE=1 outranks Muted", enabled() && !muted());
        recomp_voice_capture_set_chat(RECOMP_VOICE_CHAT_OFF);
        expect("RECOMP_VOICE=1 outranks Off", enabled() && !muted());
    } else {
        expect("muted before any choice", enabled() && muted());
        uint8_t pcm[64];
        recomp_voice_capture_set_source(source);
        expect("guest mic opens", recomp_voice_capture_open(16000u, 1u, 16u));
        expect("Muted reads silence", recomp_voice_capture_read(pcm, sizeof pcm) == 0u && source_calls == 0u &&
            pcm[0] == 0u && pcm[63] == 0u);
        recomp_voice_capture_set_chat(RECOMP_VOICE_CHAT_ON);
        expect("On unmutes", enabled() && !muted());
        expect("On reads the mic", recomp_voice_capture_read(pcm, sizeof pcm) == sizeof pcm && source_calls == 1u &&
            pcm[0] == 0x5au);
        recomp_voice_capture_set_chat(RECOMP_VOICE_CHAT_MUTED);
        expect("Muted mutes again", enabled() && muted() && recomp_voice_capture_read(pcm, sizeof pcm) == 0u &&
            source_calls == 1u);
        recomp_voice_capture_set_chat(RECOMP_VOICE_CHAT_OFF);
        expect("Off turns voice off", !enabled() && muted() && recomp_voice_capture_read(pcm, sizeof pcm) == 0u &&
            source_calls == 1u);
        expect("Off opens no microphone",
            !recomp_voice_capture_host_open() && !recomp_voice_capture_open(16000u, 1u, 16u));
        recomp_voice_capture_set_source(nullptr);
        recomp_voice_capture_close();

        recomp_voice_capture_set_chat(RECOMP_VOICE_CHAT_MUTED);
        expect("a mic opened muted holds no device",
            recomp_voice_capture_host_open() && !recomp_voice_capture_device_open() && !hostFrame());
        recomp_voice_capture_set_muted(false); /* F7 */
        if (!muted()) {
            expect("F7 opens and starts the mic", recomp_voice_capture_device_open() && hostFrame());
            recomp_voice_capture_set_muted(true); /* F7 */
            expect("F7 closes the device again", !recomp_voice_capture_device_open() && !hostFrame());
            recomp_voice_capture_set_muted(false);
            recomp_voice_capture_set_chat(RECOMP_VOICE_CHAT_OFF);
            expect("Off closes an open mic", !recomp_voice_capture_device_open() && !hostFrame());
        } else {
            expect("no microphone stays closed", !recomp_voice_capture_device_open());
            std::puts("voice capture: SDL's dummy driver has no microphone; unmuted capture not checked");
        }
        recomp_voice_capture_host_close();
    }
    if (failures != 0) return 1;
    std::printf("PASS voice capture (%s)\n", mode[0] != '\0' ? mode : "default");
    return 0;
}
