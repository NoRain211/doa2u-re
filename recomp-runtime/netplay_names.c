#include "netplay.h"

#include <ctype.h>
#include <string.h>

/* Slurs against race, sexuality and gender identity, and Nazi and fascist
   references. Long ones match anywhere in a name's letters; short ones,
   which hide inside ordinary words, only as a whole word, with or without a
   plural s. A run of one letter here needs at least as many of that letter
   in the name. */
static const char *const anywhere[] = {
    "nigger", "nigga", "faggot", "tranny", "trannie", "shemale", "wetback", "raghead", "towelhead",
    "jigaboo", "porchmonkey", "zipperhead", "beaner", "spearchucker", "chingchong",
    "hitler", "neonazi", "natsoc", "siegheil", "fuhrer", "fuehrer", "thirdreich", "fourthreich",
    "swastika", "sonnenrad", "totenkopf", "zyklon", "holohoax", "gasthejews", "auschwitz",
    "goebbels", "himmler", "mengele", "eichmann", "mussolini", "fascis", "facist", "whitepower",
    "whitepride", "wpww", "rahowa", "bloodandhono", "fourteenwords", "kkk",
};
static const char *const whole[] = {
    "nig", "niga", "fag", "fagot", "chink", "gook", "spic", "spick", "kike", "coon", "dyke", "paki",
    "homo", "troon", "nazi", "heil", "aryan",
};
/* White supremacist number codes, in a name's letters and digits with
   everything else dropped. */
static const char *const codes[] = {
    "1488", "14words", "hh88", "88hh", "6mwe",
};

enum { MAX_NAME = 256 };

static size_t run_length(const char *s, size_t size, size_t at)
{
    size_t end = at;
    while (end < size && s[end] == s[at]) ++end;
    return end - at;
}

/* True when term's letter runs start at text[at], each run in text at least
   as long; *end is where the match ends. */
static bool runs_at(const char *text, size_t size, size_t at, const char *term, size_t *end)
{
    const size_t term_size = strlen(term);
    for (size_t t = 0u; t < term_size;) {
        if (at >= size || text[at] != term[t]) return false;
        const size_t want = run_length(term, term_size, t), have = run_length(text, size, at);
        if (have < want) return false;
        t += want;
        at += have;
    }
    *end = at;
    return true;
}

static bool word_banned(const char *word, size_t size)
{
    for (size_t i = 0u; i < sizeof whole / sizeof *whole; ++i) {
        size_t end;
        if (runs_at(word, size, 0u, whole[i], &end) &&
            (end == size || (word[end] == 's' && end + run_length(word, size, end) == size)))
            return true;
    }
    return false;
}

static bool has_code(const char *text, bool exact)
{
    for (size_t i = 0u; i < sizeof codes / sizeof *codes; ++i)
        if (exact ? strcmp(text, codes[i]) == 0 : strstr(text, codes[i]) != NULL) return true;
    return false;
}

static bool anywhere_in_word(const char *word, size_t size)
{
    for (size_t at = 0u; at < size; at += run_length(word, size, at)) {
        for (size_t i = 0u; i < sizeof anywhere / sizeof *anywhere; ++i) {
            size_t end;
            if (runs_at(word, size, at, anywhere[i], &end)) return true;
        }
    }
    return false;
}

static size_t split_tokens(const char *text, size_t size, uint16_t *starts, uint16_t *lens)
{
    size_t count = 0u;
    for (size_t at = 0u; at < size;) {
        while (at < size && text[at] == ' ') ++at;
        const size_t start = at;
        while (at < size && text[at] != ' ') ++at;
        if (at > start) {
            starts[count] = (uint16_t)start;
            lens[count] = (uint16_t)(at - start);
            ++count;
        }
    }
    return count;
}

/* Lower-case letters of name with words split at spaces, or false when it is
   too long to check. With leet, digits and symbols that stand for letters
   become them; otherwise they split words. */
static bool normalize(const char *name, bool leet, char *out, size_t *size)
{
    static const char from[] = "0134579@$!", to[] = "oieastgasi";
    size_t n = 0u;
    for (const unsigned char *c = (const unsigned char *)name; *c != 0u; ++c) {
        if (n == MAX_NAME) return false;
        const char *mapped = leet ? strchr(from, *c) : NULL;
        // shortcut: non-ASCII letters split words, so look-alike letters pass; map them if they show up.
        out[n++] = *c < 0x80u && isalpha(*c) ? (char)tolower(*c) : mapped != NULL ? to[mapped - from] : ' ';
    }
    *size = n;
    return true;
}

bool recomp_netplay_name_banned(const char *name)
{
    char code[MAX_NAME + 1u];
    size_t code_size = 0u;
    for (const unsigned char *c = (const unsigned char *)name; *c != 0u && code_size < MAX_NAME; ++c)
        if (*c < 0x80u && isalnum(*c)) code[code_size++] = (char)tolower(*c);
    code[code_size] = 0;
    if (has_code(code, false)) return true;
    for (int leet = 0; leet < 2; ++leet) {
        char text[MAX_NAME], letters[MAX_NAME];
        size_t size, joined = 0u;
        if (!normalize(name, leet != 0, text, &size)) return true;
        for (size_t at = 0u; at < size;) {
            size_t end = at;
            while (end < size && text[end] != ' ') letters[joined++] = text[end++];
            if (end > at && word_banned(text + at, end - at)) return true;
            at = end + 1u;
        }
        // Letters spaced apart still spell a word.
        if (word_banned(letters, joined) || anywhere_in_word(letters, joined)) return true;
    }
    return false;
}

static bool chat_codes_banned(const char *message)
{
    char lower[MAX_NAME];
    size_t len = 0u;
    for (const unsigned char *c = (const unsigned char *)message; *c != 0u; ++c) {
        if (len == MAX_NAME) return true;
        lower[len++] = *c < 0x80u && isalnum(*c) ? (char)tolower(*c) : ' ';
    }
    uint16_t starts[MAX_NAME], lens[MAX_NAME];
    const size_t ntok = split_tokens(lower, len, starts, lens);
    char buf[MAX_NAME + 1u];
    for (size_t i = 0u; i < ntok; ++i) {
        memcpy(buf, lower + starts[i], lens[i]);
        buf[lens[i]] = '\0';
        if (has_code(buf, false)) return true;
        /* Across word boundaries require an exact code match so numbers like
           "round 14, 880 damage" pass while "14 88", "14 words" and "1 4 8 8" fail. */
        size_t joined = lens[i];
        for (size_t j = i + 1u; j < ntok && j < i + 4u && joined + lens[j] <= 16u; ++j) {
            memcpy(buf + joined, lower + starts[j], lens[j]);
            joined += lens[j];
            buf[joined] = '\0';
            if (has_code(buf, true)) return true;
        }
    }
    return false;
}

bool recomp_netplay_chat_banned(const char *message)
{
    if (message == NULL) return false;
    if (chat_codes_banned(message)) return true;
    for (int leet = 0; leet < 2; ++leet) {
        char text[MAX_NAME];
        uint16_t wstart[MAX_NAME], wlen[MAX_NAME];
        size_t size;
        if (!normalize(message, leet != 0, text, &size)) return true;
        const size_t nw = split_tokens(text, size, wstart, wlen);
        for (size_t i = 0u; i < nw; ++i) {
            if (word_banned(text + wstart[i], wlen[i]) || anywhere_in_word(text + wstart[i], wlen[i]))
                return true;
            char joined[32];
            size_t end_pos[16], jlen = 0u, count = 0u;
            for (size_t j = i; j < nw && count < 16u && jlen + wlen[j] <= sizeof joined; ++j) {
                memcpy(joined + jlen, text + wstart[j], wlen[j]);
                jlen += wlen[j];
                end_pos[count++] = jlen;
                if (j > i && j - i < 4u && word_banned(joined, jlen)) return true;
            }
            if (count < 2u) continue;
            for (size_t k = 0u; k < sizeof anywhere / sizeof *anywhere; ++k) {
                const size_t tlen = strlen(anywhere[k]);
                /* Scan offset 0 for all terms, and inner starts inside the first
                   token for 5+ char slurs ("xni gg er") without flagging "ok k k". */
                const size_t max_at = tlen >= 5u ? wlen[i] : 1u;
                for (size_t at = 0u; at < max_at; at += run_length(joined, jlen, at)) {
                    size_t end;
                    if (!runs_at(joined, jlen, at, anywhere[k], &end)) continue;
                    for (size_t m = 0u; m < count; ++m) {
                        if (end == end_pos[m]) return true;
                        if (end < end_pos[m] && joined[end] == 's' &&
                            end + run_length(joined, jlen, end) == end_pos[m])
                            return true;
                        /* Prefix stems like "bloodandhono" allow 1-2 trailing chars ("r"/"ur"). */
                        if (tlen >= 10u && end < end_pos[m] && end_pos[m] - end <= 2u) return true;
                    }
                }
            }
        }
    }
    return false;
}
