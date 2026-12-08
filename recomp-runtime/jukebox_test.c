/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
/* Exercise the player, the names and assignments' files, and assignment
   failure paths without a game or audio device. */
#include "adx_encoder.h"
#include "jukebox.c"

static unsigned failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "jukebox: %s\n", #c); ++failures; } } while (0)

/* The toast is the runner's overlay: record what the Jukebox asks it to show. */
static unsigned toasts;
static char toast_album[32], toast_track[96];
void recomp_jukebox_toast_show(const char *album, const char *track)
{
    ++toasts;
    snprintf(toast_album, sizeof toast_album, "%s", album);
    snprintf(toast_track, sizeof toast_track, "%s", track);
}
void recomp_jukebox_toast_reset(void)
{
    toasts = 0u;
    toast_album[0] = toast_track[0] = '\0';
}

static unsigned resets;
void recomp_audio_output_reset_voice(uint32_t slot) { (void)slot; ++resets; }
void recomp_dsound_buffer_set_output_muted(bool muted) { (void)muted; }
/* The importer, faked: the page only starts it and reads how it ended. */
static RecompJukeboxImport fake_import;
static char fake_line[160];
static bool fake_available = true, fake_busy;
static unsigned import_starts;
bool recomp_jukebox_import_available(void) { return fake_available; }
bool recomp_jukebox_import_start(const char *out)
{
    (void)out;
    if (fake_busy) return false;
    ++import_starts;
    return true;
}
RecompJukeboxImport recomp_jukebox_import_poll(char *line, size_t size)
{
    snprintf(line, size, "%s", fake_line);
    const RecompJukeboxImport state = fake_import;
    if (state == RECOMP_JUKEBOX_IMPORT_DONE || state == RECOMP_JUKEBOX_IMPORT_FAILED) fake_import = RECOMP_JUKEBOX_IMPORT_IDLE;
    return state;
}
static bool allow_submit;
static uint32_t last_submit_bytes;
void recomp_audio_output_submit(uint32_t slot, const uint8_t *pcm, uint32_t bytes,
    uint32_t rate, uint32_t channels, uint32_t bits, int32_t volume)
{
    (void)slot; (void)pcm; (void)rate; (void)channels; (void)bits; (void)volume;
    if (!allow_submit) abort(); /* Unexpected audio emission. */
    last_submit_bytes = bytes;
}

static void write_file(const char *path, const void *data, size_t size)
{
    FILE *file = fopen(path, "wb");
    CHECK(file != NULL);
    if (file == NULL) return;
    CHECK(fwrite(data, 1u, size, file) == size);
    fclose(file);
}

static size_t read_text(const char *path, char *out, size_t size)
{
    out[0] = '\0';
    FILE *file = fopen(path, "rb");
    if (file == NULL) return 0u;
    const size_t got = fread(out, 1u, size - 1u, file);
    fclose(file);
    out[got] = '\0';
    return got;
}

static unsigned count_text(const char *text, const char *part)
{
    unsigned count = 0u;
    for (const char *at = strstr(text, part); at != NULL; at = strstr(at + 1, part)) ++count;
    return count;
}

/* names.txt keeps the player's own lines and only adds the missing ones. */
static void test_names(const char *base)
{
    static const char initial[] =
        "# keep me\nalbum = Player Title\none.adx = Renamed\nmystery = whatever\n";
    char path[512], text[4096], again[4096];
    make_folder(base);
    snprintf(jukebox_root, sizeof jukebox_root, "%s/names", base);
    make_folder(jukebox_root);
    snprintf(path, sizeof path, "%s/album", jukebox_root);
    make_folder(path);
    snprintf(path, sizeof path, "%s/album/names.txt", jukebox_root);
    write_file(path, initial, sizeof initial - 1u);

    Track tracks[2] = {{0}};
    snprintf(tracks[0].file, sizeof tracks[0].file, "one.adx");
    snprintf(tracks[0].name, sizeof tracks[0].name, "One");
    snprintf(tracks[1].file, sizeof tracks[1].file, "two.adx");
    snprintf(tracks[1].name, sizeof tracks[1].name, "Two");
    Album album = {0};
    album.tracks = tracks;
    album.count = 2u;
    snprintf(album.tab, sizeof album.tab, "TEST");
    snprintf(album.title, sizeof album.title, "Default");
    apply_names(&album, "album");
    CHECK(strcmp(album.title, "Player Title") == 0);
    CHECK(strcmp(tracks[0].name, "Renamed") == 0 && strcmp(tracks[1].name, "Two") == 0);
    (void)read_text(path, text, sizeof text);
    CHECK(strstr(text, "# keep me") != NULL);
    CHECK(strstr(text, "mystery = whatever") != NULL);
    CHECK(strstr(text, "album = Player Title") != NULL);
    CHECK(count_text(text, "one.adx") == 1u);
    CHECK(strstr(text, "two.adx = Two") != NULL);
    /* Complete: a second pass leaves every line where it was. */
    apply_names(&album, "album");
    CHECK(read_text(path, again, sizeof again) == strlen(text) && strcmp(text, again) == 0);

    /* A line longer than PATH_SIZE stays one line: its tail that looks like an
       entry renames nothing, and the line is kept whole. */
    static char long_comment[1100];
    memset(long_comment, 'x', 1023u);
    long_comment[0] = '#';
    snprintf(long_comment + 1023, sizeof long_comment - 1023u, "two.adx = Sneaky\n");
    write_file(path, long_comment, strlen(long_comment));
    apply_names(&album, "album");
    CHECK(strcmp(tracks[1].name, "Two") == 0);
    CHECK(read_text(path, again, sizeof again) > 0u && strstr(again, long_comment) != NULL);

    /* Its last line without a newline is kept, and gains one. */
    write_file(path, "# last", 6u);
    apply_names(&album, "album");
    (void)read_text(path, again, sizeof again);
    CHECK(strcmp(again, "# last\nalbum = Player Title\n\none.adx = Renamed\ntwo.adx = Two\n") == 0);

    /* A file that exists but cannot be read is not intact: a directory fails to
       open on Windows and fails to read elsewhere. Only an absent one is. */
    Lines lines;
    snprintf(path, sizeof path, "%s/unreadable", jukebox_root);
    make_folder(path);
    lines_open(&lines, path);
    while (lines_next(&lines)) {}
    CHECK(!lines.intact);
    lines_close(&lines);
    snprintf(path, sizeof path, "%s/absent.txt", jukebox_root);
    lines_open(&lines, path);
    while (lines_next(&lines)) {}
    CHECK(lines.intact);
    lines_close(&lines);
}

/* tracks.txt may only name files beside it. */
static void test_tracks(const char *base)
{
    static const char tracks[] =
        "#title\tBad Album\n"
        "good.adx\t-2\t-2\tGood\n"
        "../evil.adx\t-2\t-2\tEvil\n"
        "sub/bad.adx\t-2\t-2\tSub\n"
        "c:abs.adx\t-2\t-2\tAbs\n"
        "\t-2\t-2\tEmpty\n"
        "back\\slash.adx\t-2\t-2\tBack\n";
    char path[512];
    make_folder(base);
    snprintf(jukebox_root, sizeof jukebox_root, "%s/folders", base);
    make_folder(jukebox_root);
    snprintf(path, sizeof path, "%s/bad", jukebox_root);
    make_folder(path);
    snprintf(path, sizeof path, "%s/bad/tracks.txt", jukebox_root);
    write_file(path, tracks, sizeof tracks - 1u);

    Album album = {0};
    album.missing = "none";
    load_folder(&album, "bad", "BAD");
    CHECK(strcmp(album.title, "Bad Album") == 0);
    CHECK(album.count == 1u);
    if (album.count == 1u) {
        CHECK(strcmp(album.tracks[0].name, "Good") == 0);
        CHECK(strcmp(album.tracks[0].file, "good.adx") == 0);
        snprintf(path, sizeof path, "%s/bad/good.adx", jukebox_root);
        CHECK(strcmp(album.tracks[0].path, path) == 0);
    }
    free(album.tracks);
}

#ifndef _WIN32
/* A known album's folder in other capitals is still that album, and is not
   listed twice. */
static void test_known_folder_case(const char *base)
{
    static const char tracks[] = "song.adx\t-2\t-2\tSong\n";
    char path[512];
    make_folder(base);
    snprintf(jukebox_root, sizeof jukebox_root, "%s/case", base);
    make_folder(jukebox_root);
    snprintf(disc_root, sizeof disc_root, "%s", base); /* no disc: DOA2U and DOA1U are empty */
    snprintf(path, sizeof path, "%s/doaxbv", jukebox_root); /* an empty exact name must not win */
    make_folder(path);
    snprintf(path, sizeof path, "%s/DOAXBV", jukebox_root);
    make_folder(path);
    snprintf(path, sizeof path, "%s/DOAXBV/song.adx", jukebox_root);
    write_file(path, "QQQQ", 4u);
    snprintf(path, sizeof path, "%s/DOAXBV/tracks.txt", jukebox_root);
    write_file(path, tracks, sizeof tracks - 1u);
    load_library();
    const int album = find_album("DOAX");
    CHECK(album >= 0 && albums[album].count == 1u);
    unsigned listed = 0u;
    for (unsigned a = 0u; a < album_count; ++a) listed += albums[a].count;
    CHECK(listed == 1u);
}
#endif

/* The player's files and the game's table name music in any case. */
static void test_target_names(void)
{
    target_count = 2u;
    memset(targets, 0, sizeof targets);
    snprintf(targets[0].file, sizeof targets[0].file, "one.adx");
    snprintf(targets[0].name, sizeof targets[0].name, "One");
    snprintf(targets[1].file, sizeof targets[1].file, "two.adx");
    snprintf(targets[1].name, sizeof targets[1].name, "Two (Remix)");
    targets[1].entry = 1;
    CHECK(find_target("one.adx") == 0);
    CHECK(find_target("ONE.ADX") == 0);
    CHECK(find_target("two.adx") == 1);
    CHECK(find_target("nope.adx") == -1);
    target_count = 0u;
}

/* Synthetic discs below write their own tables; nothing here is a retail name. */
enum {
    AFS_ENTRY = 0x800, AFS_ENTRY_SIZE = 0x800, AFS_NAMES_AT = 0x2000, ARCHIVE_SIZE = AFS_NAMES_AT + 48 * 8,
    XBE_SIZE = 0x3000, XBE_HEADERS_AT = 0x200, XBE_DATA = 0x400,
    XBE_TABLE_AT = 0x1000, XBE_LABELS_AT = 0x2000, XBE_NAMES_AT = 0x2800,
    NAME_BYTES = 64, RATE = 22050, SECONDS = 22050,
};

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

/* The 0x20-byte ADX header of an entry: one channel, RATE, a given length. */
static void put_adx(uint8_t *entry, uint32_t samples)
{
    entry[0] = 0x80u; entry[1] = 0x00u; entry[2] = 0x20u;
    entry[4] = 3u; entry[5] = 0x12u; entry[6] = 4u; entry[7] = 1u;
    put_be32(entry + 8, RATE);
    put_be32(entry + 12, samples);
}

/* A synthetic bgm.afs: an entry per name, an ADX of the given samples long. */
static void make_archive(const char *path, const char *const names[], const uint32_t samples[], unsigned count)
{
    uint8_t afs[AFS_NAMES_AT + 48u * 8u];
    memset(afs, 0, sizeof afs);
    memcpy(afs, "AFS\0", 4u);
    put32(afs + 4, count);
    for (unsigned i = 0u; i < count; ++i) {
        put32(afs + 8u + 8u * i, AFS_ENTRY + AFS_ENTRY_SIZE * i);
        put32(afs + 12u + 8u * i, AFS_ENTRY_SIZE);
        memset(afs + AFS_ENTRY + AFS_ENTRY_SIZE * i, 'a', AFS_ENTRY_SIZE);
        put_adx(afs + AFS_ENTRY + AFS_ENTRY_SIZE * i, samples[i]);
        snprintf((char *)afs + AFS_NAMES_AT + 48u * i, 48u, "%s", names[i]);
    }
    put32(afs + 8u + 8u * count, AFS_NAMES_AT);
    put32(afs + 12u + 8u * count, 48u * count);
    write_file(path, afs, sizeof afs);
}

/* A synthetic executable whose data section holds a music table at table_va:
   DOA2.xbe's entries are label, unused, file, unused; Doa1.xbe's are a file
   pointer each. */
static void make_executable(const char *path, uint32_t table_va, bool labelled,
    const char *const labels[], const char *const files[], unsigned count)
{
    uint8_t xbe[XBE_SIZE];
    memset(xbe, 0, sizeof xbe);
    const uint32_t base = table_va - XBE_TABLE_AT;
    memcpy(xbe, "XBEH", 4u);
    put32(xbe + 0x104, base);
    put32(xbe + 0x11c, 2u);
    put32(xbe + 0x120, base + XBE_HEADERS_AT);
    put32(xbe + XBE_HEADERS_AT + 4u, base);
    put32(xbe + XBE_HEADERS_AT + 8u, XBE_DATA);
    put32(xbe + XBE_HEADERS_AT + 16u, XBE_DATA);
    put32(xbe + XBE_HEADERS_AT + 60u, base + XBE_DATA);
    put32(xbe + XBE_HEADERS_AT + 64u, sizeof xbe - XBE_DATA);
    put32(xbe + XBE_HEADERS_AT + 68u, XBE_DATA);
    put32(xbe + XBE_HEADERS_AT + 72u, sizeof xbe - XBE_DATA);
    for (unsigned i = 0u; i < count; ++i) {
        const uint32_t name = base + XBE_NAMES_AT + NAME_BYTES * i;
        snprintf((char *)xbe + XBE_NAMES_AT + NAME_BYTES * i, NAME_BYTES, "%s", files[i]);
        if (!labelled) {
            put32(xbe + XBE_TABLE_AT + 4u * i, name);
            continue;
        }
        put32(xbe + XBE_TABLE_AT + 16u * i, base + XBE_LABELS_AT + NAME_BYTES * i);
        put32(xbe + XBE_TABLE_AT + 16u * i + 8u, name);
        snprintf((char *)xbe + XBE_LABELS_AT + NAME_BYTES * i, NAME_BYTES, "%s", labels[i]);
    }
    write_file(path, xbe, sizeof xbe);
}

/* The music table gives the album its order and labels; its unused slot (a
   one-sample placeholder) is left out, and a file it names twice is one
   track named for both. */
static void test_music_table(const char *base)
{
    static const char *const names[] = {"one.adx", "two.adx", "unused.adx"};
    static const uint32_t samples[] = {SECONDS * 2u, SECONDS, 1u};
    static const char *const labels[] = {"Remix_Ky", "End_Ky", "Hidden", "End_Other", "NameEntry"};
    static const char *const files[] = {"one.adx", "two.adx", "unused.adx", "two.adx", "absent.adx"};
    char disc[512], path[512], text[4096];
    make_folder(base);
    snprintf(disc, sizeof disc, "%s/table-disc", base);
    make_folder(disc);
    snprintf(path, sizeof path, "%s/DOA2", disc);
    make_folder(path);
    snprintf(path, sizeof path, "%s/DOA2/bgm.afs", disc);
    make_archive(path, names, samples, 3u);
    snprintf(path, sizeof path, "%s/DOA2.xbe", disc);
    make_executable(path, DOA2U_MUSIC, true, labels, files, 5u);
    snprintf(disc_root, sizeof disc_root, "%s", disc);
    snprintf(jukebox_root, sizeof jukebox_root, "%s/jukebox", base);

    Album album = {0};
    load_doa2u(&album);
    CHECK(album.count == 2u);
    if (album.count == 2u) {
        CHECK(strcmp(album.tracks[0].file, "one.adx") == 0);
        CHECK(strcmp(album.tracks[0].name, "Ky (Remix)") == 0);
        CHECK(album.tracks[0].offset == AFS_ENTRY && album.tracks[0].size == AFS_ENTRY_SIZE);
        CHECK(strcmp(album.tracks[1].file, "two.adx") == 0);
        CHECK(strcmp(album.tracks[1].name, "Ky's Ending / Other's Ending") == 0);
        CHECK(album.tracks[1].offset == AFS_ENTRY + AFS_ENTRY_SIZE);
    }
    snprintf(path, sizeof path, "%s/doa2u/names.txt", jukebox_root);
    (void)read_text(path, text, sizeof text);
    CHECK(strstr(text, "one.adx = Ky (Remix)") != NULL);
    CHECK(strstr(text, "two.adx = Ky's Ending / Other's Ending") != NULL);
    free(album.tracks);

    /* Without the executable the album is empty rather than made up. */
    snprintf(path, sizeof path, "%s/DOA2.xbe", disc);
    remove(path);
    Album missing = {0};
    load_doa2u(&missing);
    CHECK(missing.count == 0u);
    free(missing.tracks);
}

/* Doa1.xbe's music table lists 0x2e02f8's files in its order; the names are
   the shared fighter codes, and a file that is not ADX is left out. */
static void test_doa1u_table(const char *base)
{
    static const char *const files[] = {"aa_sng.adx", "bb_lose.adx", "cc_sng.adx"};
    static const char *const missing[] = {"aa_sng.adx"};
    char disc[512], path[512], sound[512], file[32], name[NAME_SIZE];
    make_folder(base);
    snprintf(disc, sizeof disc, "%s/doa1-disc", base);
    make_folder(disc);
    snprintf(sound, sizeof sound, "%s/DOA1", disc);
    make_folder(sound);
    snprintf(sound, sizeof sound, "%s/DOA1/Sound", disc);
    make_folder(sound);
    for (unsigned i = 0u; i < 2u; ++i) {
        uint8_t adx[64] = {0};
        put_adx(adx, SECONDS);
        snprintf(path, sizeof path, "%s/%s", sound, files[i]);
        write_file(path, adx, sizeof adx);
    }
    snprintf(path, sizeof path, "%s/%s", sound, files[2]);
    write_file(path, "no", 2u);
    snprintf(path, sizeof path, "%s/Doa1.xbe", disc);
    make_executable(path, DOA1U_MUSIC, false, NULL, files, 3u);
    snprintf(disc_root, sizeof disc_root, "%s", disc);
    snprintf(jukebox_root, sizeof jukebox_root, "%s/jukebox", base);

    Album album = {0};
    load_doa1u(&album);
    CHECK(album.count == 2u);
    if (album.count == 2u) {
        CHECK(strcmp(album.tracks[0].file, files[0]) == 0);
        CHECK(strcmp(album.tracks[0].name, "Aa Sng") == 0);
        CHECK(strcmp(album.tracks[1].file, files[1]) == 0);
        CHECK(strcmp(album.tracks[1].name, "Bb Lose") == 0);
    }
    free(album.tracks);

    /* The label follows the code the table's names use. */
    snprintf(file, sizeof file, "%s_lose2.adx", DOA1U_CODES[0].code);
    doa1u_label(file, name, sizeof name);
    CHECK(strstr(name, "(Lose 2)") != NULL);

    /* A table with no strings ends; the album is then empty. */
    snprintf(path, sizeof path, "%s/Doa1.xbe", disc);
    make_executable(path, DOA1U_MUSIC, false, NULL, missing, 0u);
    Album empty = {0};
    load_doa1u(&empty);
    CHECK(empty.count == 0u);
    free(empty.tracks);
}

/* The folders the Launcher imports keep their tabs; doaxbv is the DOAX album.
   The build's doa2u-movies and three of the player's own still fit beside them. */
static void test_known_albums(const char *base)
{
    static const char *const FOLDERS[] = {"doa3", "doa4", "doaxbv", "doa2u-movies", "mine1", "mine2", "mine3"};
    static const char *const TABS[] = {"DOA3", "DOA4", "DOAX", "DOA2U-MOVIES", "MINE1", "MINE2", "MINE3"};
    static const char tracks[] = "a.adx\t-2\t-2\tA\n";
    enum { FOLDER_COUNT = sizeof FOLDERS / sizeof FOLDERS[0] };
    char path[512];
    make_folder(base);
    snprintf(jukebox_root, sizeof jukebox_root, "%s/known", base);
    make_folder(jukebox_root);
    for (unsigned i = 0u; i < FOLDER_COUNT; ++i) {
        snprintf(path, sizeof path, "%s/%s", jukebox_root, FOLDERS[i]);
        make_folder(path);
        snprintf(path, sizeof path, "%s/%s/tracks.txt", jukebox_root, FOLDERS[i]);
        write_file(path, tracks, sizeof tracks - 1u);
    }
    snprintf(disc_root, sizeof disc_root, "%s", base); /* no disc: DOA2U and DOA1U are empty */
    load_library();
    for (unsigned i = 0u; i < FOLDER_COUNT; ++i) {
        const int album = find_album(TABS[i]);
        CHECK(album >= 0);
        if (album >= 0) {
            CHECK(strcmp(albums[album].tab, TABS[i]) == 0);
            CHECK(albums[album].count == 1u);
        }
    }
    for (unsigned a = 0u; a < album_count; ++a) free(albums[a].tracks);
    album_count = 0u;
}

static FILE *base_file;
static bool base_read(void *context, uint64_t offset, void *buffer, uint32_t length, uint32_t *read)
{
    (void)context;
    if (base_file == NULL || fseek(base_file, (long)offset, SEEK_SET) != 0) return false;
    *read = (uint32_t)fread(buffer, 1u, length, base_file);
    return true;
}

/* What the entry plays when its track starts now. */
static uint8_t entry_byte(const RecompModOverlay *overlay, uint64_t at)
{
    uint8_t probe[8] = {0};
    uint32_t got = 0u;
    if (!recomp_mod_overlay_read(overlay, base_read, NULL, at, probe, sizeof probe, &got) ||
        got != sizeof probe)
        return 0u;
    return probe[0];
}

/* Assigning keeps a failed change from losing the track that worked, and a
   reload puts a target the file no longer names back on its own music. */
static void test_assignments(const char *base)
{
    static uint8_t huge_data[7000];
    static const char tracks[] = "track.adx\t-2\t-2\tTrack\nhuge.adx\t-2\t-2\tHuge\n";
    char disc[512], mods[512], private_dir[512], path[512], text[2048];
    memset(huge_data, 'Z', sizeof huge_data);
    make_folder(base);
    snprintf(disc, sizeof disc, "%s/disc", base);
    make_folder(disc);
    snprintf(path, sizeof path, "%s/DOA2", disc);
    make_folder(path);
    snprintf(path, sizeof path, "%s/DOA2/bgm.afs", disc);
    {
        /* The third entry is a second copy of the first, as bgm.afs holds
           End_Leifang's and End_Helena's music. */
        static const char *const names[] = {"one.adx", "two.adx", "one.adx"};
        static const uint32_t samples[] = {SECONDS, SECONDS, SECONDS};
        make_archive(path, names, samples, 3u);
    }
    snprintf(path, sizeof path, "%s/DOA2.xbe", disc);
    {
        static const char *const labels[] = {"First Theme", "Second Theme", "First Again"};
        static const char *const files[] = {"one.adx", "two.adx", "one.adx"};
        make_executable(path, DOA2U_MUSIC, true, labels, files, 3u);
    }
    snprintf(mods, sizeof mods, "%s/mods", base);
    make_folder(mods);
    snprintf(jukebox_root, sizeof jukebox_root, "%s/jukebox", base);
    make_folder(jukebox_root);
    snprintf(path, sizeof path, "%s/assignments.txt", jukebox_root);
    remove(path);
    snprintf(path, sizeof path, "%s/doa2u/names.txt", jukebox_root);
    remove(path); /* an earlier run's names would rename the shared track */
    snprintf(path, sizeof path, "%s/doa3", jukebox_root);
    make_folder(path);
    snprintf(path, sizeof path, "%s/doa3/track.adx", jukebox_root);
    write_file(path, "QQQQQQ", 6u);
    snprintf(path, sizeof path, "%s/doa3/huge.adx", jukebox_root);
    write_file(path, huge_data, sizeof huge_data);
    snprintf(path, sizeof path, "%s/doa3/tracks.txt", jukebox_root);
    write_file(path, tracks, sizeof tracks - 1u);

    recomp_mod_loader_reserve(BGM, 5000u);
    CHECK(recomp_mod_loader_install(mods, disc));
    snprintf(private_dir, sizeof private_dir, "%s/private", base);
    recomp_jukebox_prepare(disc, private_dir);
    recomp_jukebox_install(false);
    CHECK(assigning);
    CHECK(target_count == 2u);
    if (target_count == 2u) {
        CHECK(strcmp(targets[0].file, "one.adx") == 0);
        CHECK(strcmp(targets[0].name, "First Theme / First Again") == 0);
        CHECK(strcmp(targets[1].file, "two.adx") == 0);
        CHECK(strcmp(targets[1].name, "Second Theme") == 0);
        CHECK(targets[0].twin == 2 && targets[1].twin == -1);
    }

    const RecompModOverlay *overlay = recomp_mod_overlay(BGM, ARCHIVE_SIZE);
    uint64_t at = 0u, second_at = 0u, twin_at = 0u;
    CHECK(overlay != NULL && recomp_mod_entry_offset(BGM, ARCHIVE_SIZE, 0u, &at) &&
        recomp_mod_entry_offset(BGM, ARCHIVE_SIZE, 1u, &second_at) &&
        recomp_mod_entry_offset(BGM, ARCHIVE_SIZE, 2u, &twin_at));
    snprintf(path, sizeof path, "%s/DOA2/bgm.afs", disc);
    base_file = fopen(path, "rb");
    CHECK(base_file != NULL);
    if (overlay == NULL || base_file == NULL) return;
    CHECK(entry_byte(overlay, at) == 0x80u);

    const int doa3 = find_album("DOA3");
    const int track = doa3 >= 0 ? find_track((unsigned)doa3, "track.adx") : -1;
    const int huge = doa3 >= 0 ? find_track((unsigned)doa3, "huge.adx") : -1;
    CHECK(track >= 0 && huge >= 0);
    if (doa3 >= 0 && track >= 0 && huge >= 0) {
        /* A track that fits plays from the slot. */
        page.album = (unsigned)doa3;
        page.track = (unsigned)track;
        page.target = 0u;
        recomp_jukebox_confirm(ROW_TARGET);
        CHECK(targets[0].album == doa3 && targets[0].track == track);
        CHECK(entry_byte(overlay, at) == 'Q');
        /* The assigned track's first read is a track start: the toast names it. */
        CHECK(toasts == 1u && strcmp(toast_album, "DOA3") == 0 && strcmp(toast_track, "Track") == 0);
        /* The second copy of the same music plays the assignment too, and is
           a track start of its own. */
        CHECK(entry_byte(overlay, twin_at) == 'Q');
        CHECK(toasts == 2u);
        CHECK(entry_byte(overlay, at) == 'Q');
        CHECK(toasts == 3u);
        toasts = 1u; /* the checks below count from the first toast */
        /* The same music reopened (a loop, a probe) is no new track. */
        CHECK(entry_byte(overlay, at) == 'Q');
        CHECK(toasts == 1u);
        /* An entry with no assignment starts no toast, but it is other music:
           the assigned one starting after it is a change again. */
        (void)entry_byte(overlay, second_at);
        CHECK(toasts == 1u);
        CHECK(entry_byte(overlay, at) == 'Q');
        CHECK(toasts == 2u);
        /* A track index past the album (a half-written assignment) names nothing. */
        const int kept = targets[0].track;
        targets[0].track = (int)albums[doa3].count;
        (void)entry_byte(overlay, second_at);
        (void)entry_byte(overlay, at);
        CHECK(toasts == 2u);
        targets[0].track = kept;
        /* Going online mid-run, the open archive plays the entry's own track,
           and going offline again brings the assignment back. */
        recomp_jukebox_set_online(true);
        CHECK(!assigning && entry_byte(overlay, at) == 0x80u);
        CHECK(entry_byte(overlay, twin_at) == 0x80u);
        CHECK(toasts == 2u); /* slots off: the game's own track, no toast */
        recomp_jukebox_set_online(false);
        CHECK(assigning && entry_byte(overlay, at) == 'Q');
        CHECK(toasts == 3u);
        CHECK(entry_byte(overlay, twin_at) == 'Q');
        /* Online, the page plays nothing over the game. */
        recomp_jukebox_set_online(true);
        recomp_jukebox_confirm(ROW_TRACK);
        CHECK(!player.playing && strstr(page.note, "online") != NULL);
        recomp_jukebox_set_online(false);
        /* A boot installed online keeps its slots off after logoff, but
           previews, which read their own files, are not refused. */
        recomp_jukebox_install(true);
        recomp_jukebox_set_online(false);
        CHECK(!assigning && entry_byte(overlay, at) == 0x80u);
        recomp_jukebox_confirm(ROW_TRACK);
        CHECK(strstr(page.note, "online") == NULL);
        recomp_jukebox_install(false);
        CHECK(assigning && entry_byte(overlay, at) == 'Q');
        snprintf(path, sizeof path, "%s/assignments.txt", jukebox_root);
        (void)read_text(path, text, sizeof text);
        CHECK(strstr(text, "one.adx\tDOA3\ttrack.adx") != NULL);

        /* The page reload keeps an assignment that still resolves. */
        recomp_jukebox_page_opened();
        CHECK(targets[0].album == doa3 && targets[0].track == track);
        CHECK(entry_byte(overlay, at) == 'Q');

        /* The saved names match in any case. */
        static const char upper[] = "ONE.ADX\tdoa3\tTRACK.ADX\n";
        write_file(path, upper, sizeof upper - 1u);
        recomp_jukebox_page_opened();
        CHECK(targets[0].album == doa3 && targets[0].track == track);
        CHECK(entry_byte(overlay, at) == 'Q');

        /* A track too big for the slot fails and leaves the working one. */
        page.album = (unsigned)doa3;
        page.track = (unsigned)huge;
        page.target = 0u;
        recomp_jukebox_confirm(ROW_TARGET);
        CHECK(targets[0].album == doa3 && targets[0].track == track);
        CHECK(entry_byte(overlay, at) == 'Q');

        /* A save keeps the lines it cannot place: an album that is missing for
           now, a music entry this build does not list, and a player's comment. */
        static const char held[] =
            "# The Jukebox's assignments: the game's music<TAB>album<TAB>track file. Set in game.\n"
            "# A comment the player keeps.\n"
            "one.adx\tDOA4\tkept.adx\nghost.adx\tDOA3\ttrack.adx\n";
        write_file(path, held, sizeof held - 1u);
        recomp_jukebox_page_opened();
        CHECK(targets[0].album == -1 && targets[0].track == -1);
        page.album = (unsigned)doa3;
        page.track = (unsigned)track;
        page.target = 1u;
        recomp_jukebox_confirm(ROW_TARGET);
        CHECK(targets[1].album == doa3 && targets[1].track == track);
        CHECK(entry_byte(overlay, second_at) == 'Q');
        (void)read_text(path, text, sizeof text);
        CHECK(strstr(text, "two.adx\tDOA3\ttrack.adx") != NULL);
        CHECK(strstr(text, "one.adx\tDOA4\tkept.adx") != NULL);
        CHECK(strstr(text, "ghost.adx\tDOA3\ttrack.adx") != NULL);
        CHECK(strstr(text, "# A comment the player keeps.") != NULL);
        /* The save's own header is written once, not kept and written again. */
        CHECK(count_text(text, "# The Jukebox's assignments:") == 1u);
        CHECK(count_text(text, "one.adx") == 1u);

        /* A comment longer than the reader's 512-byte buffer: its tail looks
           like an assignment, but it stays one comment line and assigns nothing. */
        static char long_comment[640];
        memset(long_comment, 'x', 511u);
        long_comment[0] = '#';
        snprintf(long_comment + 511, sizeof long_comment - 511u, "two.adx\tDOA3\ttrack.adx\n");
        write_file(path, long_comment, strlen(long_comment));
        recomp_jukebox_page_opened();
        CHECK(targets[1].album == -1 && targets[1].track == -1);
        page.target = 0u;
        recomp_jukebox_confirm(ROW_TARGET);
        (void)read_text(path, text, sizeof text);
        CHECK(strstr(text, long_comment) != NULL);

        /* A line of the player's longer than that buffer, and no assignment,
           is kept whole too; a last line without a newline gets one. */
        static char player_text[720], expected[720];
        memset(player_text, 'y', 600u);
        memcpy(player_text + 600, "\n# last, no newline", 19u);
        write_file(path, player_text, 619u);
        page.target = 0u;
        recomp_jukebox_confirm(ROW_TARGET);
        (void)read_text(path, text, sizeof text);
        memset(expected, 'y', 600u);
        memcpy(expected + 600, "\n# last, no newline\n", 20u);
        CHECK(strstr(text, expected) != NULL);

        /* A target the reloaded file no longer names plays its own music. */
        remove(path);
        recomp_jukebox_page_opened();
        CHECK(targets[0].album == -1 && targets[0].track == -1);
        CHECK(targets[1].album == -1 && targets[1].track == -1);
        CHECK(entry_byte(overlay, at) == 0x80u);
        CHECK(entry_byte(overlay, second_at) == 0x80u);
        CHECK(entry_byte(overlay, twin_at) == 0x80u);

        /* IMPORT DISC starts the importer, or says where to import without one. */
        fake_available = false;
        recomp_jukebox_confirm(ROW_IMPORT);
        CHECK(import_starts == 0u && strstr(page.note, "launcher") != NULL);
        fake_available = true;
        recomp_jukebox_confirm(ROW_IMPORT);
        CHECK(import_starts == 1u && strstr(page.note, "disc image") != NULL);
        fake_busy = true;
        recomp_jukebox_confirm(ROW_IMPORT);
        CHECK(import_starts == 1u && strstr(page.note, "Wait") != NULL);
        fake_busy = false;
        CHECK(strcmp(recomp_jukebox_label(ROW_IMPORT), "IMPORT DISC") == 0);

        /* An import that ends reads the albums again: the new one is listed,
           the page stays on its album, and an assignment keeps its track. */
        page.album = (unsigned)doa3;
        page.track = (unsigned)track;
        page.target = 0u;
        recomp_jukebox_confirm(ROW_TARGET);
        CHECK(entry_byte(overlay, at) == 'Q');
        static const char doa4_tracks[] = "song.adx\t-2\t-2\tSong\n";
        snprintf(path, sizeof path, "%s/doa4", jukebox_root);
        make_folder(path);
        snprintf(path, sizeof path, "%s/doa4/song.adx", jukebox_root);
        write_file(path, "RRRR", 4u);
        snprintf(path, sizeof path, "%s/doa4/tracks.txt", jukebox_root);
        write_file(path, doa4_tracks, sizeof doa4_tracks - 1u);
        const int doa4_before = find_album("DOA4");
        CHECK(doa4_before >= 0 && albums[doa4_before].count == 0u);
        fake_import = RECOMP_JUKEBOX_IMPORT_DONE;
        snprintf(fake_line, sizeof fake_line, "Dead or Alive 4: 1 tracks in jukebox/doa4");
        recomp_jukebox_pump();
        const int doa4 = find_album("DOA4");
        CHECK(doa4 >= 0 && albums[doa4].count == 1u);
        CHECK(page.album == (unsigned)find_album("DOA3"));
        CHECK(targets[0].album == find_album("DOA3") && targets[0].track == track);
        CHECK(entry_byte(overlay, at) == 'Q');
        CHECK(strstr(page.note, "Imported") != NULL && strstr(page.note, "Dead or Alive 4") != NULL);
        /* The result stays on the row after the page's note is gone. */
        recomp_jukebox_page_opened();
        CHECK(strcmp(recomp_jukebox_value(ROW_IMPORT), "Imported") == 0);
        CHECK(strstr(recomp_jukebox_help(ROW_IMPORT), "Dead or Alive 4") != NULL);
        /* One that fails says why and changes nothing. */
        fake_import = RECOMP_JUKEBOX_IMPORT_FAILED;
        snprintf(fake_line, sizeof fake_line, "Not a Dead or Alive 3 or Dead or Alive 4 disc.");
        recomp_jukebox_pump();
        CHECK(strstr(page.note, "Not imported") != NULL && strstr(page.note, "Not a Dead") != NULL);
        recomp_jukebox_page_opened();
        CHECK(strcmp(recomp_jukebox_value(ROW_IMPORT), "Not imported") == 0);
        CHECK(strstr(recomp_jukebox_help(ROW_IMPORT), "Not a Dead") != NULL);
        /* A new import clears it. */
        recomp_jukebox_confirm(ROW_IMPORT);
        CHECK(strcmp(recomp_jukebox_value(ROW_IMPORT), "Choose a disc image") == 0);
        CHECK(targets[0].album == find_album("DOA3") && entry_byte(overlay, at) == 'Q');
        /* Row labels and help say what each row does, in the assigned and original states. */
        CHECK(strcmp(recomp_jukebox_label(ROW_TARGET), "MUSIC SLOT") == 0);
        CHECK(strcmp(recomp_jukebox_label(ROW_ASSIGNED), "SLOT PLAYS") == 0);
        recomp_jukebox_choose(ROW_TARGET, 0u); /* clears the page note */
        CHECK(strstr(recomp_jukebox_help(ROW_ALBUM), "DOA3/DOA4/DOAX") != NULL);
        CHECK(strstr(recomp_jukebox_help(ROW_TRACK), "pick a slot below to assign") != NULL);
        CHECK(strstr(recomp_jukebox_help(ROW_MODE), "Repeat One loops this track") != NULL);
        CHECK(strstr(recomp_jukebox_help(ROW_TARGET), "to assign this track here") != NULL);
        CHECK(strstr(recomp_jukebox_help(ROW_ASSIGNED), "Custom track set") != NULL);
        CHECK(strstr(recomp_jukebox_help(ROW_ASSIGNED), "restore original music") != NULL);
        recomp_jukebox_confirm(ROW_ASSIGNED);
        recomp_jukebox_choose(ROW_TARGET, 0u);
        CHECK(targets[0].album < 0);
        CHECK(strstr(recomp_jukebox_help(ROW_ASSIGNED), "original music") != NULL);
        CHECK(strstr(recomp_jukebox_help(ROW_ASSIGNED), "Custom") == NULL);
        /* The next run starts with DOA4 empty again. */
        snprintf(path, sizeof path, "%s/doa4/song.adx", jukebox_root);
        remove(path);
        snprintf(path, sizeof path, "%s/doa4/tracks.txt", jukebox_root);
        remove(path);
    }
    fclose(base_file);
    base_file = NULL;
    recomp_mod_loader_shutdown();
    recomp_mod_loader_reserve(NULL, 0u);
}

/* A preview's own start names its album and track too. */
static void test_preview_toast(void)
{
    const char *path = "jukebox-test-preview.adx";
    int16_t pcm[2u * 64u] = {0};
    size_t size = 0u;
    uint8_t *adx = recomp_adx_encode(pcm, 64u, 2u, 8000u, -1, -1, &size);
    CHECK(adx != NULL);
    if (adx == NULL) return;
    write_file(path, adx, size);
    free(adx);
    static Track track;
    static Album album;
    memset(&track, 0, sizeof track);
    memset(&album, 0, sizeof album);
    snprintf(track.path, sizeof track.path, "%s", path);
    snprintf(track.name, sizeof track.name, "Preview Song");
    album.tracks = &track;
    album.count = 1u;
    snprintf(album.tab, sizeof album.tab, "DOA3");
    albums[0] = album;
    album_count = 1u;
    toasts = 0u;
    play(0u, 0u);
    CHECK(player.playing && toasts == 1u);
    CHECK(strcmp(toast_album, "DOA3") == 0 && strcmp(toast_track, "Preview Song") == 0);
    stop();
    memset(&albums[0], 0, sizeof albums[0]);
    album_count = 0u;
    remove(path);
}

/* A large feed catch-up stays within audio_output's 160,000-byte submit cap. */
static void test_feed_cap(void)
{
    const char *path = "jukebox-test-feed-cap.adx";
    const uint32_t total_frames = 45000u;
    int16_t *pcm = calloc((size_t)total_frames * 2u, sizeof *pcm);
    CHECK(pcm != NULL);
    if (pcm == NULL) return;
    size_t size = 0u;
    uint8_t *adx = recomp_adx_encode(pcm, total_frames, 2u, 48000u, -1, -1, &size);
    free(pcm);
    CHECK(adx != NULL);
    if (adx == NULL) return;
    write_file(path, adx, size);
    free(adx);
    static Track track;
    static Album album;
    memset(&track, 0, sizeof track);
    memset(&album, 0, sizeof album);
    snprintf(track.path, sizeof track.path, "%s", path);
    snprintf(track.name, sizeof track.name, "Long Track");
    album.tracks = &track;
    album.count = 1u;
    snprintf(album.tab, sizeof album.tab, "DOA3");
    albums[0] = album;
    album_count = 1u;
    play(0u, 0u);
    CHECK(player.playing);
    /* 750 ms elapsed + 120 ms lead = 41,760 frames (> 40,000, leaving 130 ms before 1 s stall reset). */
    player.start_ms -= 750.0;
    allow_submit = true;
    last_submit_bytes = 0u;
    feed();
    allow_submit = false;
    CHECK(last_submit_bytes == 40000u * 4u && player.sent == 40000u);
    stop();
    memset(&albums[0], 0, sizeof albums[0]);
    album_count = 0u;
    remove(path);
}

int main(void)
{
    const char *root = "jukebox-test";
    album_count = 1u;
    player.playing = true;
    player.data = malloc(1u);
    player.album = 3u;
    advance();
    CHECK(!player.playing && resets == 1u);
    player.playing = true;
    player.data = malloc(1u);
    player.album = 0u;
    mode = MODE_SHUFFLE;
    advance();
    CHECK(!player.playing && resets == 2u);

    Track missing = {0};
    snprintf(missing.path, sizeof missing.path, "jukebox-test-missing-track.adx");
    snprintf(missing.name, sizeof missing.name, "Missing");
    albums[0].tracks = &missing;
    albums[0].count = 1u;
    Target target = {"original.adx", "Original", 0, -1, 0, 0};
    /* A failed change leaves the target's assignment to its caller. */
    CHECK(!apply(&target) && target.album == 0 && target.track == 0);
    albums[0].tracks = NULL;
    albums[0].count = 0u;
    album_count = 0u;

    char out[96];
    const char *name = "abcdefghijklmnopqrstuvwx\xc3\xa9\xc3\xa9";
    CHECK(strcmp(fit(out, sizeof out, name), name) == 0);
    fit(out, sizeof out, "abcdefghijklmnopqrstuv\xe6\x97\xa5\xc3\xa9\xc3\xa9-more");
    CHECK(strcmp(out, "abcdefghijklmnopqrstuv\xe6\x97\xa5...") == 0);
    char tiny[5];
    fit(tiny, sizeof tiny, "\xe6\x97\xa5\xe6\x97\xa5");
    CHECK(strcmp(tiny, "...") == 0);

    test_names(root);
    test_tracks(root);
#ifndef _WIN32
    test_known_folder_case(root); /* Windows folders match in any case themselves */
#endif
    test_target_names();
    test_music_table("jukebox-test-table");
    test_doa1u_table("jukebox-test-doa1");
    test_known_albums("jukebox-test-known");
    test_preview_toast();
    test_feed_cap();
    test_assignments(root);
    return failures != 0u;
}
