/*
* Copyright (c) 2025 Odalith
 *
 * ffaudio is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * ffaudio is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFaudio; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

/*
 * Lyrics (au_lyrics_read(), au_lyrics_parse()): a .lrc file next to the audio file, or the file's lyrics tags, read
 * as LRC when they have timestamps and as plain text otherwise. The result is one immutable block, like AuCueSheet.
 */

#include <ctype.h>
#include <math.h>
#include <string.h>
#include "ffaudio.h"
#include "libavformat/avformat.h"
#include "libavutil/avstring.h"
#include "libavutil/mem.h"
#include "probe.h"
#include "text_list.h"

#define MAX_LRC_BYTES (4 * 1024 * 1024)

typedef struct DraftLine {
    double time;
    char *text;
    int order;                          // the order lines came in: ties in time keep it
} DraftLine;

typedef struct Draft {
    DraftLine *lines;
    int count, cap;
    bool synced;
    double offset_s;                    // [offset:] in seconds, taken off the times
    bool failed;                        // out of memory
} Draft;

static void draft_add(Draft *d, const double time, const char *s, const char *e) {
    if (d->failed) return;
    if (d->count == d->cap) {
        const int cap = d->cap ? d->cap * 2 : 64;
        DraftLine *v = av_realloc_array(d->lines, cap, sizeof(DraftLine));
        if (!v) { d->failed = true; return; }
        d->lines = v;
        d->cap = cap;
    }
    char *text = ff_text_dup(s, e);
    if (!text) { d->failed = true; return; }
    d->lines[d->count] = (DraftLine){ time, text, d->count };
    d->count++;
}

static void draft_free(Draft *d) {
    for (int i = 0; i < d->count; i++) av_free(d->lines[i].text);
    av_free(d->lines);
}

// Digits of [*s, e) as a number; false when there are none
static bool take_digits(const char **s, const char *e, long *out, int *ndigits) {
    long v = 0;
    int n = 0;
    while (*s < e && isdigit((unsigned char)**s) && n < 9) {
        v = v * 10 + (**s - '0');
        (*s)++;
        n++;
    }
    *out = v;
    if (ndigits) *ndigits = n;
    return n > 0;
}

// A time tag's inside: mm:ss, mm:ss.xx, mm:ss.xxx or mm:ss:xx (seconds out)
static bool parse_time(const char *s, const char *e, double *out) {
    long mm, ss, frac = 0;
    int nfrac = 0;
    if (!take_digits(&s, e, &mm, NULL) || s >= e || *s != ':') return false;
    s++;
    if (!take_digits(&s, e, &ss, NULL) || ss >= 60) return false;
    if (s < e && (*s == '.' || *s == ':')) {
        s++;
        if (!take_digits(&s, e, &frac, &nfrac)) return false;
    }
    if (s != e) return false;
    *out = mm * 60.0 + ss + (nfrac ? frac / pow(10, nfrac) : 0.0);
    return true;
}

// Take <mm:ss.xx> word times out of [s, e) into a new string
static char *strip_word_times(const char *s, const char *e) {
    char *out = av_malloc(e - s + 1), *o = out;
    if (!out) return NULL;
    while (s < e) {
        if (*s == '<') {
            const char *close = memchr(s, '>', e - s);
            double t;
            if (close && parse_time(s + 1, close, &t)) {
                s = close + 1;
                continue;
            }
        }
        *o++ = *s++;
    }
    *o = '\0';
    return out;
}

static void parse_lrc_line(Draft *d, const char *s, const char *e) {
    double times[64];
    int n = 0;
    while (s < e && *s == '[') {
        const char *close = memchr(s, ']', e - s);
        if (!close) break;
        double t;
        if (parse_time(s + 1, close, &t)) {
            if (n < 64) times[n++] = t;
        }
        else if (ff_text_starts_nocase(s + 1, close, "offset:")) {
            const char *v = s + 8;
            char num[32];
            const size_t len = FFMIN((size_t)(close - v), sizeof(num) - 1);
            memcpy(num, v, len);
            num[len] = '\0';
            d->offset_s = strtol(num, NULL, 10) / 1000.0;
        }
        else if (n == 0) return;   // [ar:...], [ti:...] and other tags: not lyrics
        else break;                // a bracket in the text itself
        s = close + 1;
    }
    if (n == 0) return;            // a line without a time in synced lyrics
    d->synced = true;
    char *text = strip_word_times(s, e);
    if (!text) { d->failed = true; return; }
    const char *ts = text, *te = text + strlen(text);
    while (ts < te && isspace((unsigned char)*ts)) ts++;
    while (te > ts && isspace((unsigned char)te[-1])) te--;
    for (int i = 0; i < n; i++) draft_add(d, times[i], ts, te);
    av_free(text);
}

// Stable: by time, then the order they came in
static int compare_lines(const void *a, const void *b) {
    const DraftLine *x = a, *y = b;
    if (x->time != y->time) return x->time < y->time ? -1 : 1;
    return x->order - y->order;
}

static const AuLyrics *freeze(const Draft *d, const char *language, const int source) {
    size_t size = sizeof(AuLyrics) + (size_t)d->count * (sizeof(AuLyricsLine *) + sizeof(AuLyricsLine));
    size_t text_size = 1;
    for (int i = 0; i < d->count; i++) {
        const size_t len = strlen(d->lines[i].text);
        size += len + 1;
        text_size += len + 1;
    }
    size += text_size + strlen(language) + 1;
    uint8_t *block = av_mallocz(size);
    if (!block) return NULL;
    AuLyrics *l = (AuLyrics *)block;
    const AuLyricsLine **ptrs = (const AuLyricsLine **)(l + 1);
    AuLyricsLine *lines = (AuLyricsLine *)(ptrs + d->count);
    char *arena = (char *)(lines + d->count);
    char *text = arena;
    arena += text_size;
    char *t = text;
    for (int i = 0; i < d->count; i++) {
        const size_t len = strlen(d->lines[i].text);
        memcpy(arena, d->lines[i].text, len + 1);
        lines[i].time = d->synced ? FFMAX(0.0, d->lines[i].time - d->offset_s) : -1;
        lines[i].text = arena;
        ptrs[i] = &lines[i];
        arena += len + 1;
        memcpy(t, d->lines[i].text, len);
        t += len;
        if (i + 1 < d->count) *t++ = '\n';
    }
    *t = '\0';
    strcpy(arena, language);
    l->synced = d->synced;
    l->count = d->count;
    l->lines = ptrs;
    l->text = text;
    l->language = arena;
    l->source = source;
    return l;
}

// Lyrics from UTF-8 text: LRC when any line has a time, plain lines otherwise. NULL with *err set.
static const AuLyrics *parse_utf8(const char *text, const char *language, const int source, int *err) {
    Draft d = {0};
    const char *end = text + strlen(text);
    const char *p = text, *ls, *le;
    while (ff_text_next_line(&p, end, &ls, &le)) parse_lrc_line(&d, ls, le);
    if (!d.synced && !d.failed) {
        // Plain text: every line as it is (trailing blanks off), empty ones too, without the empty end
        draft_free(&d);
        d = (Draft){0};
        p = text;
        while (p < end && !d.failed) {
            const char *s = p, *e = p;
            while (e < end && *e != '\n') e++;
            p = e < end ? e + 1 : e;
            while (e > s && isspace((unsigned char)e[-1])) e--;
            draft_add(&d, -1, s, e);
        }
        while (d.count > 0 && !d.lines[d.count - 1].text[0]) av_free(d.lines[--d.count].text);
    }
    else if (!d.failed) qsort(d.lines, d.count, sizeof(DraftLine), compare_lines);
    const AuLyrics *l = d.failed ? NULL : freeze(&d, language, source);
    draft_free(&d);
    if (!l) *err = AU_ERR_NO_MEMORY;
    return l;
}

static const AuLyrics *parse_bytes(const char *text, const size_t length, const char *language, const int source,
                                   int *err) {
    char *utf8 = ff_list_text(text, length, err);
    if (!utf8) return NULL;
    const AuLyrics *l = parse_utf8(utf8, language, source, err);
    av_free(utf8);
    return l;
}

const AuLyrics *au_lyrics_parse(const char *text, const size_t length, int *out_error) {
    int dummy;
    int *err = out_error ? out_error : &dummy;
    *err = AU_OK;
    if (!text && length) { *err = AU_ERR_INVALID_ARGUMENT; return NULL; }
    return parse_bytes(text ? text : "", length, "", AU_LYRICS_TEXT, err);
}

// song.flac -> song.lrc (or song.LRC); NULL when there is none
static const AuLyrics *read_lrc(const char *path, int *err) {
    const char *slash = strrchr(path, '/');
#ifdef _WIN32
    const char *bslash = strrchr(path, '\\');
    if (bslash && (!slash || bslash > slash)) slash = bslash;
#endif
    const char *dot = strrchr(path, '.');
    const size_t stem = dot && (!slash || dot > slash) ? (size_t)(dot - path) : strlen(path);
    static const char *const ext[] = { ".lrc", ".LRC", ".Lrc" };
    for (int i = 0; i < 3; i++) {
        char *name = av_malloc(stem + 5);
        if (!name) { *err = AU_ERR_NO_MEMORY; return NULL; }
        memcpy(name, path, stem);
        strcpy(name + stem, ext[i]);
        size_t length = 0;
        int e = 0;
        char *text = ff_list_read(name, MAX_LRC_BYTES, &length, &e);
        av_free(name);
        if (!text) continue;
        const AuLyrics *l = parse_bytes(text, length, "", AU_LYRICS_LRC_FILE, err);
        av_free(text);
        return l;
    }
    return NULL;
}

// A lyrics tag key: "lyrics" (MP4, Matroska, APEv2), "lyrics-<description>-<language>" / "lyrics-<language>" (ID3
// USLT, as FFmpeg names it), "unsyncedlyrics" / "unsynced lyrics" (Vorbis comments). *language gets ID3's code.
static bool lyrics_key(const char *key, char *language, const size_t size) {
    language[0] = '\0';
    if (!av_strcasecmp(key, "lyrics") || !av_strcasecmp(key, "unsyncedlyrics") ||
        !av_strcasecmp(key, "unsynced lyrics"))
        return true;
    if (av_strncasecmp(key, "lyrics-", 7)) return false;
    const char *lang = strrchr(key, '-') + 1;
    if (strlen(lang) == 3 && isalpha((unsigned char)lang[0]) && isalpha((unsigned char)lang[1]) &&
        isalpha((unsigned char)lang[2]) && size > 3)
        av_strlcpy(language, lang, size);
    return true;
}

// The first lyrics tag of a dictionary; NULL when it has none
static const AVDictionaryEntry *find_tag(const AVDictionary *tags, char *language, const size_t size) {
    const AVDictionaryEntry *e = NULL;
    while ((e = av_dict_iterate(tags, e)))
        if (e->value && e->value[0] && lyrics_key(e->key, language, size)) return e;
    return NULL;
}

static const AuLyrics *read_tags(const char *path, int *err) {
    AVFormatContext *ic = NULL;
    if (ff_open_input(path, NULL, NULL, &ic) < 0) { *err = AU_ERR_FILE; return NULL; }
    char language[8];
    const AVDictionaryEntry *tag = find_tag(ic->metadata, language, sizeof(language));
    // Ogg and Opus keep their comments on the stream
    for (unsigned i = 0; !tag && i < ic->nb_streams; i++)
        if (ic->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
            tag = find_tag(ic->streams[i]->metadata, language, sizeof(language));
    const AuLyrics *l = NULL;
    if (!tag) *err = AU_ERR_NOTHING_TO_DO;
    else l = parse_bytes(tag->value, strlen(tag->value), language, AU_LYRICS_TAG, err);
    avformat_close_input(&ic);
    return l;
}

const AuLyrics *au_lyrics_read(const char *path_or_url, int *out_error) {
    int dummy;
    int *err = out_error ? out_error : &dummy;
    *err = AU_ERR_INVALID_ARGUMENT;
    if (!path_or_url || !path_or_url[0]) return NULL;
    *err = AU_OK;
    if (!au_is_network_url(path_or_url)) {
        const AuLyrics *l = read_lrc(path_or_url, err);
        if (l || *err != AU_OK) return l;
    }
    return read_tags(path_or_url, err);
}

int au_lyrics_line_at(const AuLyrics *l, const double seconds) {
    if (!l || !l->synced || l->count == 0 || seconds < l->lines[0]->time) return -1;
    int lo = 0, hi = l->count - 1;   // the last line with time <= seconds
    while (lo < hi) {
        const int mid = lo + (hi - lo + 1) / 2;
        if (l->lines[mid]->time <= seconds) lo = mid;
        else hi = mid - 1;
    }
    return lo;
}

void au_lyrics_release(const AuLyrics *l) {
    av_free((void *)l);
}
