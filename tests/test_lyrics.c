/*
 * Lyrics (au_lyrics_read(), au_lyrics_parse(), au_lyrics_line_at()): LRC and plain text, .lrc files next to audio
 * files, and the lyrics tags of FLAC, Opus, MP4 and MP3 (the lyr_* fixtures, since fixtures-v2).
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "test_common.h"

static const AuLyrics *parse(const char *text) {
    int err = -99;
    const AuLyrics *l = au_lyrics_parse(text, strlen(text), &err);
    CHECK(l != NULL && err == AU_OK);
    return l;
}

static bool line_is(const AuLyrics *l, int i, double time, const char *text) {
    if (!l || i >= l->count) return false;
    const bool ok = fabs(l->lines[i]->time - time) < 1e-9 && !strcmp(l->lines[i]->text, text);
    if (!ok) fprintf(stderr, "   line %d: %.3f \"%s\", want %.3f \"%s\"\n", i, l->lines[i]->time, l->lines[i]->text,
                     time, text);
    return ok;
}

static void test_lrc(void) {
    // Tags before the lyrics, two times on one line, out of order, word times, CRLF, a BOM, an empty line
    const AuLyrics *l = parse("\xEF\xBB\xBF[ar:Artist]\r\n[ti:Title]\r\n[00:12.00][01:02.50]Chorus  \r\n"
                              "[00:05.123]<00:05.123>First <00:06.00>words\r\n[00:20:50]\r\n[00:01]Intro\r\n"
                              "no time here\r\n");
    REQUIRE(l);
    CHECK(l->synced && l->count == 5 && l->source == AU_LYRICS_TEXT && !strcmp(l->language, ""));
    CHECK(line_is(l, 0, 1.0, "Intro"));
    CHECK(line_is(l, 1, 5.123, "First words"));
    CHECK(line_is(l, 2, 12.0, "Chorus"));
    CHECK(line_is(l, 3, 20.5, ""));
    CHECK(line_is(l, 4, 62.5, "Chorus"));
    CHECK(!strcmp(l->text, "Intro\nFirst words\nChorus\n\nChorus"));
    CHECK(au_lyrics_line_at(l, 0.5) == -1);
    CHECK(au_lyrics_line_at(l, 1.0) == 0);
    CHECK(au_lyrics_line_at(l, 11.99) == 1);
    CHECK(au_lyrics_line_at(l, 30) == 3);
    CHECK(au_lyrics_line_at(l, 1000) == 4);
    au_lyrics_release(l);

    // [offset:] in milliseconds, positive = earlier; never before 0
    l = parse("[offset:+500]\n[00:00.20]a\n[00:02.00]b\n");
    REQUIRE(l);
    CHECK(line_is(l, 0, 0.0, "a") && line_is(l, 1, 1.5, "b"));
    au_lyrics_release(l);
    l = parse("[offset:-250]\n[00:01.000]a\n");
    CHECK(l && line_is(l, 0, 1.25, "a"));
    au_lyrics_release(l);

    // Same time: the order they came in
    l = parse("[00:01.00]one\n[00:01.00]two\n");
    CHECK(l && line_is(l, 0, 1, "one") && line_is(l, 1, 1, "two"));
    au_lyrics_release(l);
}

static void test_plain(void) {
    const AuLyrics *l = parse("Verse one\r\nline two  \n\nVerse two\n\n\n");
    REQUIRE(l);
    CHECK(!l->synced && l->count == 4);
    CHECK(line_is(l, 0, -1, "Verse one") && line_is(l, 1, -1, "line two") && line_is(l, 2, -1, "") &&
          line_is(l, 3, -1, "Verse two"));
    CHECK(!strcmp(l->text, "Verse one\nline two\n\nVerse two"));
    CHECK(au_lyrics_line_at(l, 5) == -1);
    au_lyrics_release(l);

    // Not a time: plain text (brackets are just text)
    l = parse("[Chorus]\nla la\n");
    CHECK(l && !l->synced && l->count == 2 && line_is(l, 0, -1, "[Chorus]"));
    au_lyrics_release(l);

    // Windows-1252
    l = parse("[00:01.00]Caf\xe9 \x93" "olé\x94\n");
    CHECK(l && line_is(l, 0, 1, "Caf\xc3\xa9 \xe2\x80\x9c" "ol\xc3\x83\xc2\xa9\xe2\x80\x9d"));
    au_lyrics_release(l);

    int err = 0;
    l = au_lyrics_parse("", 0, &err);
    CHECK(l && l->count == 0 && err == AU_OK);
    au_lyrics_release(l);
    CHECK(au_lyrics_parse(NULL, 5, &err) == NULL && err == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_lyrics_parse("a\0b", 3, &err) == NULL && err == AU_ERR_FILE);   // not text
    au_lyrics_release(NULL);
    CHECK(au_lyrics_line_at(NULL, 1) == -1);
}

// A .lrc next to the file wins over its tags; the audio file itself is not needed for it
static void test_lrc_file(void) {
    char lrc[1024], audio[1024];
    snprintf(lrc, sizeof(lrc), "%s", fx("lyr_side.lrc"));
    snprintf(audio, sizeof(audio), "%s", fx("lyr_side.flac"));
    FILE *f = fopen(lrc, "wb");
    REQUIRE(f);
    fputs("[00:03.00]From the side file\n", f);
    fclose(f);
    int err = -99;
    const AuLyrics *l = au_lyrics_read(audio, &err);
    CHECK(l && err == AU_OK && l->source == AU_LYRICS_LRC_FILE && line_is(l, 0, 3, "From the side file"));
    au_lyrics_release(l);
    remove(lrc);

    // No lyrics anywhere, a file that is not there
    CHECK(au_lyrics_read(fx("s44_stereo.flac"), &err) == NULL && err == AU_ERR_NOTHING_TO_DO);
    CHECK(au_lyrics_read(fx("no_such_file.flac"), &err) == NULL && err == AU_ERR_FILE);
    CHECK(au_lyrics_read(NULL, &err) == NULL && err == AU_ERR_INVALID_ARGUMENT);
}

static bool have(const char *name) {
    FILE *f = fopen(fx(name), "rb");
    if (f) fclose(f);
    else printf("   no %s (fixtures before v2): skipped\n", name);
    return f != NULL;
}

static void test_tags(void) {
    int err;
    const AuLyrics *l;
    if (have("lyr_plain.flac")) {
        l = au_lyrics_read(fx("lyr_plain.flac"), &err);
        CHECK(l && l->source == AU_LYRICS_TAG && !l->synced && l->count == 2 && line_is(l, 1, -1, "Plain two"));
        au_lyrics_release(l);
    }
    if (have("lyr_synced.flac")) {
        l = au_lyrics_read(fx("lyr_synced.flac"), &err);
        CHECK(l && l->synced && l->count == 2 && line_is(l, 0, 0.25, "Quarter") && line_is(l, 1, 0.5, "Half"));
        au_lyrics_release(l);
    }
    if (have("lyr_tag.opus")) {   // on the stream, not the container
        l = au_lyrics_read(fx("lyr_tag.opus"), &err);
        CHECK(l && l->count == 1 && line_is(l, 0, -1, "Opus words"));
        au_lyrics_release(l);
    }
    if (have("lyr_tag.m4a")) {
        l = au_lyrics_read(fx("lyr_tag.m4a"), &err);
        CHECK(l && l->count == 1 && line_is(l, 0, -1, "MP4 words"));
        au_lyrics_release(l);
    }
    if (have("lyr_uslt.mp3")) {
        l = au_lyrics_read(fx("lyr_uslt.mp3"), &err);
        CHECK(l && l->count == 2 && line_is(l, 1, -1, "Second line") && !strcmp(l->language, "deu"));
        au_lyrics_release(l);
    }
}

int main(int argc, char **argv) {
    tc_setup(argc, argv);
    RUN_TEST(test_lrc);
    RUN_TEST(test_plain);
    RUN_TEST(test_lrc_file);
    RUN_TEST(test_tags);
    return tc_finish("test_lyrics");
}
