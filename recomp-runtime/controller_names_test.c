/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "controller_names.h"

#include <stdio.h>
#include <string.h>

static int failures;

static void expect(const char *what, const char *name, bool shown, const char *text)
{
    char out[RECOMP_CONTROLLER_NAME_MAX + 1];
    memset(out, 'x', sizeof out);
    const bool got = recomp_controller_name(name, out);
    if (got != shown || (shown && strcmp(out, text) != 0) || (!shown && out[0] != '\0')) {
        fprintf(stderr, "FAIL %s: shown %d '%s'\n", what, got, out);
        ++failures;
    }
}

int main(void)
{
    expect("plain", "Xbox Wireless Controller", true, "Xbox Wireless Controller");
    expect("missing", NULL, false, "");
    expect("empty", "", false, "");
    expect("blank", " \t ", false, "");
    expect("del and no-break space", "Xbox\x7f\xc2\xa0" "Pad", true, "Xbox Pad");
    expect("whitespace", "  Xbox \t Wireless\r\nController  ", true, "Xbox Wireless Controller");
    expect("cut at a word", "DualSense Wireless Controller", true, "DualSense Wireless...");
    expect("exactly full", "ABCDEFGHIJKLMNOPQRSTUVWXYZ", true, "ABCDEFGHIJKLMNOPQRSTUVWXYZ");
    expect("one too long", "ABCDEFGHIJKLMNOPQRSTUVWXYZ0", true, "ABCDEFGHIJKLMNOPQRSTUVW...");
    expect("cut at the last word", "Nintendo Switch Pro Controller", true, "Nintendo Switch Pro...");
    expect("cut mid word", "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123", true, "ABCDEFGHIJKLMNOPQRSTUVW...");
    expect("short first word", "Pad ABCDEFGHIJKLMNOPQRSTUVWXYZ", true, "Pad ABCDEFGHIJKLMNOPQRS...");
    expect("cut drops a hanging space", "ABCDEFGHIJKLMNOPQRSTUV WXYZ12345", true, "ABCDEFGHIJKLMNOPQRSTUV...");
    expect("cut after a full name", "ABCDEFGHIJKLMNOPQRSTUVWXYZ 1", true, "ABCDEFGHIJKLMNOPQRSTUVW...");
    expect("accents", "Manette Sp\xc3\xa9" "ciale", true, "Manette Sp?ciale");
    expect("trademark", "Xbox\xc2\xae" " Controller", true, "Xbox? Controller");
    expect("astral", "Pad \xf0\x9f\x8e\xae" "1", true, "Pad ?1");
    expect("invalid utf-8", "Pad \xff\xfe 2", true, "Pad ?? 2");
    expect("no letters", "\xe3\x82\xb3\xe3\x83\xb3\xe3\x83\x88", false, "");
    expect("punctuation only", "()-", false, "");
    expect("digits", "360", true, "360");
    expect("letter only past the cut", "--------------------------A", false, "");
    if (failures == 0) puts("controller names ok");
    return failures == 0 ? 0 : 1;
}
