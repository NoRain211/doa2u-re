/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_JUKEBOX_IMPORT_H
#define DOA2U_RECOMP_JUKEBOX_IMPORT_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The Jukebox page's IMPORT DISC row: the system's file picker chooses a disc
   image, and tools/import_soundtrack.py, the launcher's importer, imports it
   into the Jukebox in the background. tools/run_game.py names the Python it
   runs under (RECOMP_PYTHON) and the importer (RECOMP_SOUNDTRACK_IMPORT).
   Called on the game thread; the picker answers on any thread. */

typedef enum RecompJukeboxImport {
    RECOMP_JUKEBOX_IMPORT_IDLE,
    RECOMP_JUKEBOX_IMPORT_PICKING,  /* the picker is open */
    RECOMP_JUKEBOX_IMPORT_RUNNING,  /* the importer runs; line is its last line */
    RECOMP_JUKEBOX_IMPORT_DONE,     /* once, when it ends well: reload the albums */
    RECOMP_JUKEBOX_IMPORT_FAILED,   /* once, when it ends badly; line says why */
} RecompJukeboxImport;

/* False when the run names no importer (a runner started by hand). */
bool recomp_jukebox_import_available(void);
/* Opens the picker for an import into out (the Jukebox's folder). False when
   unavailable or an import is already picking or running. */
bool recomp_jukebox_import_start(const char *out);
/* Once a frame: the import's state, and its last line of output. */
RecompJukeboxImport recomp_jukebox_import_poll(char *line, size_t size);

#ifdef __cplusplus
}
#endif

#endif
