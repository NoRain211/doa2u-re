/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "overlay_text.h"
#include "host_spinlock.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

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
static RecompHostSpinlock published_lock = RECOMP_HOST_SPINLOCK_INIT;

void recomp_overlay_publish(RecompOverlaySource source, const RecompOverlayText *text)
{
    if (text == NULL || (unsigned)source >= RECOMP_OVERLAY_SOURCES) return;
    recomp_host_spinlock_lock(&published_lock);
    published[source] = *text;
    recomp_host_spinlock_unlock(&published_lock);
}

void recomp_overlay_take(RecompOverlayText *text)
{
    if (text == NULL) return;
    recomp_overlay_clear(text);
    recomp_host_spinlock_lock(&published_lock);
    for (unsigned i = 0u; i < RECOMP_OVERLAY_SOURCES; ++i) {
        if (recomp_overlay_empty(&published[i])) continue;
        *text = published[i];
        break;
    }
    recomp_host_spinlock_unlock(&published_lock);
}
