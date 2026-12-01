/*
 * Metadata tests: au_probe() without a player, tags, track/disc numbers, ReplayGain / R128 parsing,
 * and au_track_info() for a playing track.
 */
#include "test_common.h"
#include "../lib/ffaudio_loudness.h"
#include <math.h>
#include <libavutil/log.h>

#define CHECK_TAG(info, key, expected) do { \
    const char *v_ = au_media_tag((info), (key)); \
    if (!v_ || strcmp(v_, (expected)) != 0) { \
        fprintf(stderr, "CHECK FAILED %s:%d: tag %s = \"%s\", expected \"%s\"\n", __FILE__, __LINE__, \
                (key), v_ ? v_ : "(null)", (expected)); \
        tc_failures++; \
    } } while (0)

static void check_tagged(const char *file, const char *container, const char *codec, const int bits) {
    int err = 1;
    const AuMediaInfo *info = au_probe(fx(file), &err);
    REQUIRE(info);
    CHECK(err == AU_OK);
    printf("   %s: %s/%s %d Hz %d ch %d bit %.3f s %s, %d tags\n", file, info->container,
           info->codec, info->sample_rate, info->channels,
           info->bits_per_sample, info->duration, info->channel_layout,
           info->tag_count);
    CHECK(strcmp(info->container, container) == 0);
    CHECK(strcmp(info->codec, codec) == 0);
    CHECK(info->sample_rate == 48000);
    CHECK(info->channels == 2);
    CHECK(strcmp(info->channel_layout, "stereo") == 0);
    CHECK(info->bits_per_sample == bits);
    CHECK(fabs(info->duration - 1.0) < 0.06);

    CHECK_TAG(info, "title", "Test Song");
    CHECK_TAG(info, "TITLE", "Test Song");       // case-insensitive
    CHECK_TAG(info, "artist", "Test Artist");
    CHECK_TAG(info, "album", "Test Album");
    CHECK_TAG(info, "album_artist", "Various");
    CHECK_TAG(info, "albumartist", "Various");   // alias
    CHECK_TAG(info, "genre", "Rock");
    CHECK(au_media_tag(info, "date") && strncmp(au_media_tag(info, "date"), "2024", 4) == 0);
    CHECK(au_media_tag(info, "no_such_tag") == NULL);

    CHECK(info->track_number == 3 && info->track_total == 12);
    CHECK(info->disc_number == 1 && info->disc_total == 2);

    const AuReplayGain rg = info->replaygain;
    CHECK(!isnan(rg.track_gain_db) && fabs(rg.track_gain_db + 6.0) < 1e-6);
    CHECK(!isnan(rg.track_peak) && fabs(rg.track_peak - 0.125) < 1e-6);
    CHECK(!isnan(rg.album_gain_db) && fabs(rg.album_gain_db + 3.0) < 1e-6);
    CHECK(!isnan(rg.album_peak) && fabs(rg.album_peak - 0.2) < 1e-6);
    CHECK(!rg.from_r128);

    // Every tag is in the array
    int found_title = 0;
    for (int i = 0; i < info->tag_count; i++) {
        CHECK(info->tags[i].key && info->tags[i].value);
        if (strcmp(info->tags[i].value, "Test Song") == 0) found_title++;
    }
    CHECK(found_title == 1);
    au_media_info_release(info);
}

static void test_probe_flac(void) { check_tagged("rg_tagged.flac", "flac", "flac", 16); }

static void test_probe_mp3(void) { check_tagged("rg_tagged.mp3", "mp3", "mp3", 0); }

static void test_probe_r128(void) {
    const AuMediaInfo *info = au_probe(fx("rg_r128.opus"), NULL);
    REQUIRE(info);
    CHECK(strcmp(info->codec, "opus") == 0);
    CHECK_TAG(info, "title", "Opus Song");
    const AuReplayGain rg = info->replaygain;
    // -2816 / 256 = -11 dB relative to -23 LUFS = -6 dB relative to ReplayGain's -18 LUFS
    CHECK(!isnan(rg.track_gain_db) && fabs(rg.track_gain_db + 6.0) < 1e-6);
    CHECK(rg.from_r128);
    CHECK(isnan(rg.album_gain_db) && isnan(rg.track_peak));
    au_media_info_release(info);
}

// Chained Ogg files (parts one after another): FFmpeg reports only the last part's length (2 s, 1 s); ffaudio adds the
// parts up, for au_probe() and for the player
static void test_chained_ogg_duration(void) {
    const struct { const char *file; double seconds; } cases[] = { { "chained.ogg", 4.0 }, { "chained.opus", 3.0 } };
    for (int i = 0; i < 2; i++) {
        const AuMediaInfo *info = au_probe(fx(cases[i].file), NULL);
        REQUIRE(info);
        printf("   %s: %.3f s\n", cases[i].file, info->duration);
        CHECK(fabs(info->duration - cases[i].seconds) < 0.03);
        CHECK(!info->seekable);   // FFmpeg can not seek past the first part
        au_media_info_release(info);
    }
    const AuMediaInfo *single = au_probe(fx("chain_a.ogg"), NULL);   // one part: FFmpeg's value, unchanged
    REQUIRE(single);
    CHECK(fabs(single->duration - 2.0) < 0.03 && single->seekable);
    au_media_info_release(single);
    // Two streams at once whose last pages are the longer one's: not chained (it was taken for chained, and its seeks
    // were ignored)
    const AuMediaInfo *muxed = au_probe(fx("muxed.ogg"), NULL);
    REQUIRE(muxed);
    printf("   muxed.ogg: %.3f s, seekable %d\n", muxed->duration, muxed->seekable);
    CHECK(muxed->seekable);
    au_media_info_release(muxed);

    REQUIRE(tc_init_player(0) == 0);
    au_play(fx("chained.ogg"), NULL);
    CHECK(TC_WAIT_FIELD(opened, 1, 5000));
    CHECK(fabs(tc_snapshot().opened_duration - 4.0) < 0.03);
    au_seek(3.0);                                 // ignored, like on a live stream
    tc_sleep_ms(500);
    CHECK(tc_snapshot().restart == 0);
    au_stop();
    CHECK(TC_WAIT_FIELD(eof, 1, 3000));
    tc_reset_events();
    au_play(fx("muxed.ogg"), NULL);
    CHECK(TC_WAIT_FIELD(started, 1, 5000));
    au_seek(1.0);
    CHECK(TC_WAIT_FIELD(restart, 1, 3000));        // a real seek
    au_shutdown();
}

// Embedded pictures: types, MIME types, sizes from the container or the image header, the description
static void test_pictures(void) {
    const AuMediaInfo *info = au_probe(fx("art.flac"), NULL);
    REQUIRE(info);
    CHECK(info->picture_count == 2);
    au_media_info_release(info);

    int err = 1;
    const AuPicture *front = au_media_picture(fx("art.flac"), AU_PICTURE_ANY, &err);
    REQUIRE(front);
    CHECK(err == AU_OK && front->type == AU_PICTURE_FRONT_COVER && !strcmp(front->mime, "image/png"));
    CHECK(front->width == 64 && front->height == 48 && !strcmp(front->description, "Front"));
    CHECK(front->size > 8 && !memcmp(front->data, "\x89PNG", 4));
    printf("   art.flac front: %s %dx%d, %zu bytes\n", front->mime, front->width, front->height, front->size);
    au_picture_release(front);

    const AuPicture *back = au_media_picture(fx("art.flac"), AU_PICTURE_BACK_COVER, &err);
    REQUIRE(back);
    CHECK(back->type == AU_PICTURE_BACK_COVER && !strcmp(back->mime, "image/jpeg"));
    CHECK(back->width == 40 && back->height == 30 && !strcmp(back->description, ""));
    CHECK(back->data[0] == 0xFF && back->data[1] == 0xD8);
    au_picture_release(back);
    CHECK(au_media_picture(fx("art.flac"), AU_PICTURE_ARTIST, &err) == NULL && err == AU_ERR_NOTHING_TO_DO);

    const char *others[] = { "art.mp3", "art.m4a" };
    for (int i = 0; i < 2; i++) {
        info = au_probe(fx(others[i]), NULL);
        REQUIRE(info);
        CHECK(info->picture_count == 1);
        au_media_info_release(info);
        const AuPicture *p = au_media_picture(fx(others[i]), AU_PICTURE_ANY, &err);
        REQUIRE(p);
        printf("   %s: type %d, %s %dx%d\n", others[i], p->type, p->mime, p->width, p->height);
        CHECK(p->type == AU_PICTURE_FRONT_COVER && !strcmp(p->mime, "image/png") && p->width == 64 && p->height == 48);
        au_picture_release(p);
    }

    CHECK(au_media_picture(fx("s44_stereo.flac"), AU_PICTURE_ANY, &err) == NULL && err == AU_ERR_NOTHING_TO_DO);
    CHECK(au_media_picture(fx("does_not_exist.flac"), AU_PICTURE_ANY, &err) == NULL && err == AU_ERR_FILE);
    CHECK(au_media_picture(fx("art.flac"), 21, &err) == NULL && err == AU_ERR_INVALID_ARGUMENT);
    au_picture_release(NULL);

    // A playing track's info counts them too, and the pictures do not get in the way of playback
    REQUIRE(tc_init_player(0) == 0);
    const int32_t h = au_play(fx("art.flac"), NULL);
    CHECK(TC_WAIT_FIELD(opened, 1, 5000));
    info = au_track_info(h);
    CHECK(info && info->picture_count == 2);
    au_media_info_release(info);
    CHECK(TC_WAIT_FIELD(eof, 1, 5000));
    CHECK(tc_snapshot().eof_error == 0);
    au_shutdown();
}

// Tags in a legacy encoding (a WAV INFO title in Windows-1252) come out as UTF-8, as AuMediaInfo promises: they used to
// be passed on as raw bytes
static void test_legacy_tag_encoding(void) {
    const AuMediaInfo *info = au_probe(fx("legacy_tag.wav"), NULL);
    REQUIRE(info);
    const char *title = au_media_tag(info, "title");
    printf("   title: %s\n", title ? title : "(none)");
    CHECK(title && !strcmp(title, "Caf\xc3\xa9 \xe2\x80\x9cLive\xe2\x80\x9d"));
    au_media_info_release(info);
}

static void test_probe_untagged_and_bad(void) {
    const AuMediaInfo *info = au_probe(fx("rg_untagged.flac"), NULL);
    REQUIRE(info);
    const AuReplayGain rg = info->replaygain;
    CHECK(isnan(rg.track_gain_db) && isnan(rg.album_gain_db) && isnan(rg.track_peak) && isnan(rg.album_peak));
    CHECK(info->track_number == 0 && info->track_total == 0);
    au_media_info_release(info);

    int err = 0;
    CHECK(au_probe(fx("text.mp3"), &err) == NULL && err != AU_OK);
    CHECK(au_probe(fx("video_only.mkv"), &err) == NULL && err != AU_OK);
    CHECK(au_probe(fx("does_not_exist.flac"), &err) == NULL && err != AU_OK);
    CHECK(au_probe(NULL, &err) == NULL && err == AU_ERR_INVALID_ARGUMENT);

    // NULL info is harmless everywhere
    CHECK(au_media_tag(NULL, "title") == NULL);
    au_media_info_release(NULL);
}

// An override with no values is no override: the file's tags still count (before 4.2 they were switched off)
static void test_replaygain_none_override(void) {
    REQUIRE(tc_init_player(0) == 0);
    const AuReplayGainSettings rg = { .mode = AU_REPLAYGAIN_TRACK };
    CHECK(au_set_replaygain(&rg) == AU_OK);
    AuPlayOptions *o = au_play_options_create();
    REQUIRE(o != NULL);
    const AuReplayGain none = AU_REPLAYGAIN_NONE;
    CHECK(au_play_options_set_replaygain(o, &none) == AU_OK);
    int32_t h = au_play(fx("rg_long.flac"), o);
    CHECK(TC_WAIT_FIELD(opened, 1, 5000));
    tc_sleep_ms(100);
    double gain = 99;
    CHECK(au_track_gain_db(h, &gain) == AU_OK && fabs(gain + 6.0) < 0.01);   // the tag's -6 dB

    const AuReplayGain own = { -3.0f, NAN, NAN, NAN, false };                  // partly known: used as given
    CHECK(au_play_options_set_replaygain(o, &own) == AU_OK);
    h = au_play(fx("rg_long.flac"), o);
    CHECK(TC_WAIT_FIELD(opened, 2, 5000));
    tc_sleep_ms(100);
    CHECK(au_track_gain_db(h, &gain) == AU_OK && fabs(gain + 3.0) < 0.01);
    au_play_options_free(o);
    au_shutdown();
}

static void test_track_info_while_playing(void) {
    REQUIRE(tc_init_player(0) == 0);
    CHECK(au_track_info(0) == NULL); // nothing playing
    const int32_t h = au_play(fx("rg_long.flac"), NULL);
    CHECK(TC_WAIT_FIELD(opened, 1, 5000));               // no waiting call: the event says when
    TcEvents e = tc_snapshot();
    CHECK(e.opened_with_info == 1 && fabs(e.opened_duration - 3.0) < 0.06);
    CHECK(TC_WAIT_FIELD(started, 1, 5000));              // handle 0 is the audible track

    const AuMediaInfo *info = au_track_info(0);
    CHECK(info != NULL);
    if (info) {
        CHECK_TAG(info, "title", "Test Song");
        CHECK(fabs(info->duration - 3.0) < 0.06);
        au_media_info_release(info);
    }
    info = au_track_info(h);
    CHECK(info != NULL);
    const AuMediaInfo *same = au_track_info(h);   // the player's own block, shared: no copy
    CHECK(same == info);
    au_media_info_release(same);
    const AuMediaInfo *kept = au_track_info(h);   // outlives the player (checked after au_shutdown())
    au_media_info_release(info);
    CHECK(au_track_info(h + 1000) == NULL);

    double gain = 99;
    CHECK(au_track_gain_db(h, &gain) == AU_OK && gain == 0.0); // ReplayGain is off by default
    const AuReplayGainSettings rg = { .mode = AU_REPLAYGAIN_TRACK };
    CHECK(au_set_replaygain(&rg) == AU_OK);
    tc_sleep_ms(100);
    CHECK(au_track_gain_db(0, &gain) == AU_OK && fabs(gain + 6.0) < 0.01);
    CHECK(au_track_gain_db(h + 1000, &gain) == AU_ERR_NOTHING_TO_DO);

    const AuReplayGainSettings bad = { .mode = AU_REPLAYGAIN_TRACK, .preamp_db = 40 };
    CHECK(au_set_replaygain(&bad) == AU_ERR_INVALID_ARGUMENT);

    au_stop();
    CHECK(TC_WAIT_FIELD(eof, 1, 3000));
    CHECK(au_track_info(h) == NULL);                     // gone with the track
    CHECK(au_track_gain_db(h, &gain) == AU_ERR_NOTHING_TO_DO);
    au_shutdown();
    CHECK(au_track_info(0) == NULL && au_track_gain_db(0, &gain) == AU_ERR_NOT_INITIALIZED);
    CHECK(kept && strstr(kept->path, "rg_long.flac") && kept->tag_count > 0);
    CHECK_TAG(kept, "title", "Test Song");
    au_media_info_release(kept);
}

/* ---------- non-audio data must fail without running video decoders ---------- */

// Messages of FFmpeg decoders (warning and worse), from any thread
static SDL_atomic_t decoder_messages;

static void watch_ffmpeg_log(void *ptr, int level, const char *fmt, va_list vl) {
    if (ptr && level <= AV_LOG_WARNING) {
        const AVClass *avc = *(const AVClass **)ptr;
        const AVClassCategory cat = avc && avc->get_category ? avc->get_category(ptr) : avc ? avc->category : 0;
        if (cat == AV_CLASS_CATEGORY_DECODER) SDL_AtomicIncRef(&decoder_messages);
    }
    av_log_default_callback(ptr, level, fmt, vl);
}

// FFmpeg's messages come as AU_EVENT_LOG while a player exists, one level down, named by their component
static const char *probe_item_name(void *ctx) { (void)ctx; return "probe"; }
static const AVClass probe_class = { .class_name = "probe", .item_name = probe_item_name,
                                     .version = LIBAVUTIL_VERSION_INT };

static void test_ffmpeg_log_routed(void) {
    REQUIRE(tc_init_player(0) == 0);
    const AVClass *ctx = &probe_class;
    av_log(&ctx, AV_LOG_ERROR, "something failed %d\n", 42);
    av_log(&ctx, AV_LOG_WARNING, "below the level: not passed on\n");
    bool got = false;
    char msg[512] = "";
    int level = -1;
    for (int i = 0; i < 100 && !got; i++) {
        SDL_LockMutex(tc_mutex);
        got = tc_ffmpeg_log_level >= 0;
        snprintf(msg, sizeof(msg), "%s", tc_ffmpeg_log);
        level = tc_ffmpeg_log_level;
        SDL_UnlockMutex(tc_mutex);
        if (!got) tc_sleep_ms(20);
    }
    printf("   routed: [%d] %s\n", level, msg);
    CHECK(got && !strcmp(msg, "FFmpeg probe: something failed 42") && level == AU_LOG_WARNING);
    au_shutdown();
}

// FFmpeg logs from threads that are not the player's (gain-scan workers, au_probe() on an application thread, the
// application's own FFmpeg) while au_shutdown() frees the player: ff_log() used to read the player without the
// lifecycle lock and could post to freed memory (ASan, TSan)
static SDL_atomic_t logger_stop;

static int logger_main(void *arg) {
    (void)arg;
    const AVClass *ctx = &probe_class;
    while (!SDL_AtomicGet(&logger_stop)) {
        av_log(&ctx, AV_LOG_ERROR, "from another thread\n");
        SDL_Delay(1);
    }
    return 0;
}

static void test_ffmpeg_log_during_shutdown(void) {
    SDL_AtomicSet(&logger_stop, 0);
    SDL_Thread *logger = SDL_CreateThread(logger_main, "logger", NULL);
    REQUIRE(logger);
    for (int i = 0; i < 30; i++) {
        REQUIRE(tc_init_player(0) == 0);
        tc_sleep_ms(5);
        au_shutdown();
    }
    SDL_AtomicSet(&logger_stop, 1);
    SDL_WaitThread(logger, NULL);
}

static void test_non_audio_opens_no_decoder(void) {
    // not_audio.bin is damaged JPEG data, detected as a raw video stream like encrypted cache files often are.
    // Probing it used to open the video decoder, which printed warnings ("[vvc] SPS id 9 not available", ...).
    SDL_AtomicSet(&decoder_messages, 0);
    av_log_set_callback(watch_ffmpeg_log);
    av_log_set_level(AV_LOG_WARNING);

    int err = 0;
    CHECK(au_probe(fx("not_audio.bin"), &err) == NULL && err == AU_ERR_FILE);
    AuLoudness l;
    CHECK(au_loudness_analyze(fx("not_audio.bin"), NULL, &l) == AU_ERR_FILE);

    REQUIRE(tc_init_player(0) == 0);
    av_log_set_level(AV_LOG_WARNING); // au_init() sets AV_LOG_ERROR
    av_log_set_callback(watch_ffmpeg_log); // and routes FFmpeg's messages into AU_EVENT_LOG
    au_play(fx("not_audio.bin"), NULL);
    CHECK(TC_WAIT_FIELD(eof, 1, 3000));
    CHECK(tc_snapshot().eof_error == 1);
    au_shutdown();

    printf("   decoder messages: %d\n", SDL_AtomicGet(&decoder_messages));
    CHECK(SDL_AtomicGet(&decoder_messages) == 0);
    av_log_set_callback(av_log_default_callback);
    av_log_set_level(AV_LOG_ERROR);
}

int main(int argc, char **argv) {
    tc_setup(argc, argv);
    RUN_TEST(test_probe_flac);
    RUN_TEST(test_probe_mp3);
    RUN_TEST(test_probe_r128);
    RUN_TEST(test_probe_untagged_and_bad);
    RUN_TEST(test_chained_ogg_duration);
    RUN_TEST(test_legacy_tag_encoding);
    RUN_TEST(test_pictures);
    RUN_TEST(test_track_info_while_playing);
    RUN_TEST(test_replaygain_none_override);
    RUN_TEST(test_ffmpeg_log_routed);
    RUN_TEST(test_ffmpeg_log_during_shutdown);
    RUN_TEST(test_non_audio_opens_no_decoder);
    return tc_finish("test_metadata");
}
