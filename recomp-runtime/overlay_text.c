/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "overlay_text.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sched.h>
#include <stdatomic.h>
#endif

static void copy_text(char *destination, size_t size, const char *source)
{
    if (source == NULL) source = "";
    size_t length = strlen(source);
    if (length >= size) length = size - 1u;
    memcpy(destination, source, length);
    destination[length] = '\0';
}

void recomp_overlay_clear(RecompOverlayText *text)
{
    if (text != NULL) memset(text, 0, sizeof *text);
}

void recomp_overlay_set_title(RecompOverlayText *text, const char *title)
{
    if (text != NULL) copy_text(text->title, sizeof text->title, title);
}

bool recomp_overlay_add_line(RecompOverlayText *text, const char *format, ...)
{
    va_list arguments;

    if (text == NULL || format == NULL || text->count >= RECOMP_OVERLAY_LINES) return false;
    va_start(arguments, format);
    vsnprintf(text->line[text->count], sizeof text->line[text->count], format, arguments);
    va_end(arguments);
    ++text->count;
    return true;
}

void recomp_overlay_set_hint(RecompOverlayText *text, const char *hint)
{
    if (text != NULL) copy_text(text->hint, sizeof text->hint, hint);
}

bool recomp_overlay_add_control(RecompOverlayText *text, unsigned row,
    const char *key, char joiner, const char *key2, const char *label)
{
    if (text == NULL || text->camera.control_count >= RECOMP_OVERLAY_CONTROLS) return false;
    RecompOverlayControl *c = &text->camera.controls[text->camera.control_count++];
    copy_text(c->key, sizeof c->key, key);
    copy_text(c->key2, sizeof c->key2, key2);
    c->joiner = key2 != NULL && key2[0] != '\0' ? joiner : '\0';
    c->row = row;
    copy_text(c->label, sizeof c->label, label);
    return true;
}

bool recomp_overlay_empty(const RecompOverlayText *text)
{
    return text == NULL ||
        (text->title[0] == '\0' && text->count == 0u && text->hint[0] == '\0' && !text->camera.active);
}

static RecompOverlayText published[RECOMP_OVERLAY_SOURCES];
/* The copy is ~1.2 KB, so a spin lock held only for it is enough between the
   game thread and a render thread. MSVC's C has no <stdatomic.h> by default,
   so Windows uses its interlocked calls. */
#ifdef _WIN32
static volatile LONG published_lock;

static void lock(void)
{
    while (InterlockedExchange(&published_lock, 1) != 0) {
        YieldProcessor();
    }
}

static void unlock(void)
{
    InterlockedExchange(&published_lock, 0);
}
#else
static atomic_flag published_lock = ATOMIC_FLAG_INIT;

static void lock(void)
{
    while (atomic_flag_test_and_set_explicit(&published_lock, memory_order_acquire)) {
#if defined(__x86_64__) || defined(__i386__)
        __asm__ volatile("pause" ::: "memory");
#elif defined(__aarch64__)
        __asm__ volatile("yield" ::: "memory");
#else
        sched_yield();
#endif
    }
}

static void unlock(void)
{
    atomic_flag_clear_explicit(&published_lock, memory_order_release);
}
#endif

void recomp_overlay_publish(RecompOverlaySource source, const RecompOverlayText *text)
{
    if (text == NULL || (unsigned)source >= RECOMP_OVERLAY_SOURCES) return;
    lock();
    published[source] = *text;
    unlock();
}

void recomp_overlay_take(RecompOverlayText *text)
{
    if (text == NULL) return;
    recomp_overlay_clear(text);
    lock();
    for (unsigned i = 0u; i < RECOMP_OVERLAY_SOURCES; ++i) {
        if (recomp_overlay_empty(&published[i])) continue;
        *text = published[i];
        break;
    }
    unlock();
}
