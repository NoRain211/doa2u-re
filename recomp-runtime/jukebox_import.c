/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "jukebox_import.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { PATH_SIZE = 1024, LINE_SIZE = 160 };

static struct {
    RecompJukeboxImport state;
    char out[PATH_SIZE];
    char line[LINE_SIZE];     /* the importer's last whole line */
    char partial[LINE_SIZE];  /* the line it is writing */
    size_t partial_size;
    SDL_Process *process;
} import;

/* The picker's answer, written on whatever thread it answers on: 0 none yet,
   1 a file in picked, 2 none chosen. */
static SDL_AtomicInt answered;
static char picked[PATH_SIZE];

static void SDLCALL on_picked(void *userdata, const char *const *files, int filter)
{
    (void)userdata;
    (void)filter;
    if (files != NULL && files[0] != NULL && strlen(files[0]) < sizeof picked) {
        memcpy(picked, files[0], strlen(files[0]) + 1u);
        SDL_SetAtomicInt(&answered, 1);
        return;
    }
    if (files == NULL) fprintf(stderr, "recomp jukebox import: the picker failed: %s\n", SDL_GetError());
    SDL_SetAtomicInt(&answered, 2);
}

static const char *python(void) { return getenv("RECOMP_PYTHON"); }
static const char *importer(void) { return getenv("RECOMP_SOUNDTRACK_IMPORT"); }

bool recomp_jukebox_import_available(void)
{
    return python() != NULL && *python() != '\0' && importer() != NULL && *importer() != '\0';
}

bool recomp_jukebox_import_start(const char *out)
{
    if (!recomp_jukebox_import_available() || out == NULL || strlen(out) >= sizeof import.out) return false;
    if (import.state == RECOMP_JUKEBOX_IMPORT_PICKING || import.state == RECOMP_JUKEBOX_IMPORT_RUNNING) return false;
    snprintf(import.out, sizeof import.out, "%s", out);
    import.line[0] = '\0';
    SDL_SetAtomicInt(&answered, 0);
    import.state = RECOMP_JUKEBOX_IMPORT_PICKING;
    static const SDL_DialogFileFilter FILTERS[] = {{"Disc images", "iso;xiso"}, {"All files", "*"}};
    SDL_ShowOpenFileDialog(on_picked, NULL, NULL, FILTERS, 2, NULL, false);
    return true;
}

/* Keeps the last line the importer finished, and logs each. */
static void take_line(void)
{
    import.partial[import.partial_size] = '\0';
    if (import.partial_size > 0u) {
        const char *text = import.partial;
        while (*text == ' ') ++text;
        snprintf(import.line, sizeof import.line, "%s", text);
        fprintf(stderr, "recomp jukebox import: %s\n", import.partial);
    }
    import.partial_size = 0u;
}

static void feed(const char *bytes, size_t count)
{
    for (size_t i = 0u; i < count; ++i) {
        if (bytes[i] == '\n' || bytes[i] == '\r') take_line();
        else if (import.partial_size + 1u < sizeof import.partial) import.partial[import.partial_size++] = bytes[i];
    }
}

static void read_output(void)
{
    SDL_IOStream *output = SDL_GetProcessOutput(import.process);
    char buffer[512];
    size_t count;
    while (output != NULL && (count = SDL_ReadIO(output, buffer, sizeof buffer)) > 0u) feed(buffer, count);
}

static RecompJukeboxImport launch(void)
{
    const char *args[] = {python(), "-u", importer(), picked, "--out", import.out, NULL};
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, (void *)args);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDIN_NUMBER, SDL_PROCESS_STDIO_NULL);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_APP);
    SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_STDERR_TO_STDOUT_BOOLEAN, true);
    import.process = SDL_CreateProcessWithProperties(props);
    SDL_DestroyProperties(props);
    if (import.process == NULL) {
        fprintf(stderr, "recomp jukebox import: cannot start the importer: %s\n", SDL_GetError());
        snprintf(import.line, sizeof import.line, "The importer could not start.");
        return RECOMP_JUKEBOX_IMPORT_FAILED;
    }
    import.partial_size = 0u;
    fprintf(stderr, "recomp jukebox import: importing a disc\n");
    return RECOMP_JUKEBOX_IMPORT_RUNNING;
}

RecompJukeboxImport recomp_jukebox_import_poll(char *line, size_t size)
{
    switch (import.state) {
    case RECOMP_JUKEBOX_IMPORT_PICKING: {
        const int answer = SDL_GetAtomicInt(&answered);
        if (answer == 0) break;
        import.state = answer == 1 ? launch() : RECOMP_JUKEBOX_IMPORT_IDLE;
        break;
    }
    case RECOMP_JUKEBOX_IMPORT_RUNNING: {
        read_output();
        int code = 1;
        if (!SDL_WaitProcess(import.process, false, &code)) break;
        read_output(); /* what it wrote before it ended */
        take_line();
        SDL_DestroyProcess(import.process);
        import.process = NULL;
        fprintf(stderr, "recomp jukebox import: ended with %d\n", code);
        if (code != 0 && import.line[0] == '\0') snprintf(import.line, sizeof import.line, "The import failed.");
        import.state = code == 0 ? RECOMP_JUKEBOX_IMPORT_DONE : RECOMP_JUKEBOX_IMPORT_FAILED;
        break;
    }
    default: break;
    }
    if (line != NULL && size > 0u) snprintf(line, size, "%s", import.line);
    const RecompJukeboxImport state = import.state;
    /* DONE and FAILED are told once. */
    if (state == RECOMP_JUKEBOX_IMPORT_DONE || state == RECOMP_JUKEBOX_IMPORT_FAILED) import.state = RECOMP_JUKEBOX_IMPORT_IDLE;
    return state;
}
