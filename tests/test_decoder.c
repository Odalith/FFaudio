/*
 * The decoder helper (ffaudio_decoder.h): exact ranges and seeks on the counter fixtures (sample n holds
 * (n + 1) / 2^23 on the left and its negative on the right), format conversion, filters, network files from the
 * local HTTP server, interrupting a stalled read, live streams and chained Ogg files.
 */
#include <math.h>
#include "ffaudio_decoder.h"
#include "test_common.h"
#include "http_server.h"

#define SCALE 8388608.0f
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define COUNTER_FRAMES 192000   // 4 s at 48 kHz

static TsServer srv;

static const char *url(const char *path) {
    static char bufs[4][512];
    static int i = 0;
    char *b = bufs[i++ & 3];
    snprintf(b, sizeof(bufs[0]), "http://127.0.0.1:%d%s", srv.port, path);
    return b;
}

// Decode everything (up to max frames) into a new buffer; *frames gets the count. NULL on errors (*err set).
static float *decode_all(AuDecoder *d, int max, int *frames, int *err) {
    const int ch = au_decoder_channels(d);
    float *buf = malloc((size_t)max * ch * sizeof(float));
    int n = 0, r = 0;
    *err = AU_OK;
    while (buf && n < max && (r = au_decoder_read(d, buf + (size_t)n * ch, MIN(4096, max - n))) > 0) n += r;
    if (r < 0) *err = r;
    *frames = n;
    return buf;
}

static AuDecoder *open_range(const char *path, double start, double length) {
    AuDecodeOptions *o = au_decode_options_create();
    au_decode_options_set_range(o, start, length);
    AuDecoder *d = au_decoder_open(path, o, NULL);
    au_decode_options_free(o);
    return d;
}

// Frames [first, first + n) of a counter decode are exactly the counter from sample `first_sample` on
static bool is_counter(const float *buf, int n, int64_t first_sample) {
    for (int i = 0; i < n; i++) {
        const float want = (float)(first_sample + i + 1) / SCALE;
        if (buf[2 * i] != want || buf[2 * i + 1] != -want) {
            fprintf(stderr, "   frame %d: %.9g %.9g, want sample %lld\n", i, buf[2 * i], buf[2 * i + 1],
                    (long long)(first_sample + i));
            return false;
        }
    }
    return true;
}

static void test_whole_file(void) {
    const char *names[] = { "counter_48k.wav", "counter_48k.flac" };
    for (int k = 0; k < 2; k++) {
        int err = -99;
        AuDecoder *d = au_decoder_open(fx(names[k]), NULL, &err);
        REQUIRE(d && err == AU_OK);
        CHECK(au_decoder_channels(d) == 2 && au_decoder_sample_rate(d) == 48000);
        CHECK(fabs(au_decoder_duration(d) - 4.0) < 1e-3);
        int n;
        float *buf = decode_all(d, COUNTER_FRAMES + 1000, &n, &err);
        CHECK(err == AU_OK && n == COUNTER_FRAMES);
        CHECK(is_counter(buf, n, 0));
        CHECK(fabs(au_decoder_position(d) - 4.0) < 1e-6);
        CHECK(au_decoder_read(d, buf, 16) == 0);   // still the end
        const AuMediaInfo *info = au_decoder_info(d);
        CHECK(info && info->sample_rate == 48000 && info->channels == 2);
        au_media_info_release(info);
        free(buf);
        au_decoder_close(d);
    }
}

// Consecutive ranges, each from its own decoder, give the whole file: nothing missing or doubled
static void test_ranges_join(void) {
    const double b[] = { 0, 0.123456789, 1.0 / 3.0, 1.0000104, 2.5, 4.0 };
    const char *names[] = { "counter_48k.wav", "counter_48k.flac" };
    for (int k = 0; k < 2; k++) {
        int64_t expected_first = 0;
        for (int i = 0; i + 1 < 6; i++) {
            const bool last = i + 2 == 6;
            AuDecoder *d = open_range(fx(names[k]), b[i], last ? 0 : b[i + 1] - b[i]);
            REQUIRE(d);
            const int64_t s0 = llround(b[i] * 48000), s1 = llround(b[i + 1] * 48000);
            CHECK(s0 == expected_first);
            CHECK(fabs(au_decoder_duration(d) - (double)(s1 - s0) / 48000) < 1e-6);
            int n, err;
            float *buf = decode_all(d, COUNTER_FRAMES, &n, &err);
            CHECK(err == AU_OK && n == s1 - s0);
            CHECK(is_counter(buf, n, s0));
            expected_first = s0 + n;
            free(buf);
            au_decoder_close(d);
        }
        CHECK(expected_first == COUNTER_FRAMES);
    }
}

static void test_seek(void) {
    AuDecoder *d = au_decoder_open(fx("counter_48k.flac"), NULL, NULL);
    REQUIRE(d);
    float buf[2 * 512];
    CHECK(au_decoder_read(d, buf, 512) == 512 && is_counter(buf, 512, 0));
    CHECK(au_decoder_seek(d, 1.5) == AU_OK);
    CHECK(fabs(au_decoder_position(d) - 1.5) < 1e-9);
    CHECK(au_decoder_read(d, buf, 512) == 512 && is_counter(buf, 512, 72000));
    CHECK(au_decoder_seek(d, 0.25) == AU_OK);   // backwards
    CHECK(au_decoder_read(d, buf, 512) == 512 && is_counter(buf, 512, 12000));
    CHECK(au_decoder_seek(d, 99) == AU_OK);     // clamped to the end
    CHECK(au_decoder_read(d, buf, 512) == 0);
    CHECK(au_decoder_seek(d, NAN) == AU_ERR_INVALID_ARGUMENT);
    au_decoder_close(d);

    // In a range, seeks count from its start
    d = open_range(fx("counter_48k.wav"), 1.0, 2.0);
    REQUIRE(d);
    CHECK(au_decoder_seek(d, 0.5) == AU_OK);
    int n, err;
    float *all = decode_all(d, COUNTER_FRAMES, &n, &err);
    CHECK(err == AU_OK && n == 72000 && is_counter(all, n, 72000));
    free(all);
    au_decoder_close(d);
}

// A range of a lossy file is the same audio as that part of the whole file (the decoder settles in the preroll)
static void test_lossy_range(void) {
    const char *names[] = { "chirp_48k.mp3", "chirp_48k.opus" };
    for (int k = 0; k < 2; k++) {
        AuDecoder *w = au_decoder_open(fx(names[k]), NULL, NULL);
        AuDecoder *r = open_range(fx(names[k]), 1.0, 1.0);
        REQUIRE(w && r);
        int nw, nr, err;
        float *whole = decode_all(w, COUNTER_FRAMES, &nw, &err);
        float *part = decode_all(r, COUNTER_FRAMES, &nr, &err);
        CHECK(nr == 48000 && nw >= 96000);
        double max_err = 0;
        for (int i = 0; i < 2 * MIN(nr, 48000) && nw >= 96000; i++)
            max_err = MAX(max_err, fabs(part[i] - whole[2 * 48000 + i]));
        printf("   %s: range vs whole file, largest difference %.2e\n", names[k], max_err);
        CHECK(max_err < 1e-3);
        free(whole);
        free(part);
        au_decoder_close(w);
        au_decoder_close(r);
    }
}

static void test_format(void) {
    AuDecodeOptions *o = au_decode_options_create();
    REQUIRE(o);
    CHECK(au_decode_options_set_format(o, 9, 0) == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_decode_options_set_format(o, 2, 4000) == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_decode_options_set_range(o, -1, 0) == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_decode_options_set_filters(o, "nosuchfilter=1") == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_decode_options_set_format(NULL, 2, 0) == AU_ERR_INVALID_ARGUMENT);

    // 44.1 kHz stereo to 48 kHz mono
    CHECK(au_decode_options_set_format(o, 1, 48000) == AU_OK);
    AuDecoder *d = au_decoder_open(fx("s44_stereo.flac"), o, NULL);
    REQUIRE(d);
    CHECK(au_decoder_channels(d) == 1 && au_decoder_sample_rate(d) == 48000);
    const double dur = au_decoder_duration(d);
    int n, err;
    float *buf = decode_all(d, 48000 * 30, &n, &err);
    printf("   s44_stereo.flac to 48 kHz mono: %d frames for %.3f s\n", n, dur);
    CHECK(err == AU_OK && llabs(n - llround(dur * 48000)) < 64);
    double peak = 0;
    for (int i = n / 4; i < 3 * n / 4; i++) peak = MAX(peak, fabs(buf[i]));
    CHECK(peak > 0.1);   // audio, not silence
    free(buf);
    au_decoder_close(d);

    // Filters run after the conversion: half the counter
    CHECK(au_decode_options_set_format(o, 0, 0) == AU_OK);
    CHECK(au_decode_options_set_filters(o, "volume=0.5") == AU_OK);
    d = au_decoder_open(fx("counter_48k.wav"), o, NULL);
    au_decode_options_free(o);   // the decoder has its own copy
    REQUIRE(d);
    float b[2 * 256];
    CHECK(au_decoder_read(d, b, 256) == 256);
    CHECK(fabsf(b[200] - 0.5f * 101 / SCALE) < 1e-9f && fabsf(b[201] + 0.5f * 101 / SCALE) < 1e-9f);
    au_decoder_close(d);

    // 5.1 to the file's own format keeps the channels
    d = au_decoder_open(fx("s48_51.flac"), NULL, NULL);
    REQUIRE(d);
    CHECK(au_decoder_channels(d) == 6);
    au_decoder_close(d);
}

static void test_errors(void) {
    int err = 0;
    CHECK(au_decoder_open(fx("no_such_file.flac"), NULL, &err) == NULL && err == AU_ERR_FILE);
    CHECK(au_decoder_open(fx("not_audio.bin"), NULL, &err) == NULL && err == AU_ERR_FILE);
    CHECK(au_decoder_open(fx("video_only.mkv"), NULL, &err) == NULL && err == AU_ERR_FILE);
    CHECK(au_decoder_open(NULL, NULL, &err) == NULL && err == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_decoder_read(NULL, NULL, 1) == AU_ERR_INVALID_ARGUMENT);
    au_decoder_close(NULL);
    // A range past the end: nothing, not an error
    AuDecoder *d = open_range(fx("counter_48k.wav"), 10, 1);
    REQUIRE(d);
    float b[64];
    CHECK(au_decoder_read(d, b, 32) == 0);
    au_decoder_close(d);
}

// A chained Ogg file whose parts differ in format comes out in one format, all of it
static void test_chained(void) {
    const AuMediaInfo *info = au_probe(fx("chained.ogg"), NULL);
    REQUIRE(info);
    const double dur = info->duration;
    au_media_info_release(info);
    AuDecoder *d = au_decoder_open(fx("chained.ogg"), NULL, NULL);
    REQUIRE(d);
    const int rate = au_decoder_sample_rate(d);
    int n, err;
    float *buf = decode_all(d, rate * 60, &n, &err);
    printf("   chained.ogg: %d frames at %d Hz for %.3f s\n", n, rate, dur);
    CHECK(err == AU_OK && fabs((double)n / rate - dur) < 0.1);
    CHECK(au_decoder_seek(d, 0) == AU_ERR_UNSUPPORTED);   // chained files only play through
    free(buf);
    au_decoder_close(d);
}

static void test_network_file(void) {
    AuDecoder *d = au_decoder_open(url("/files/counter_48k.flac"), NULL, NULL);
    REQUIRE(d);
    int n, err;
    float *buf = decode_all(d, COUNTER_FRAMES, &n, &err);
    CHECK(err == AU_OK && n == COUNTER_FRAMES && is_counter(buf, n, 0));
    CHECK(au_decoder_seek(d, 2.0) == AU_OK);   // range requests
    float b[2 * 64];
    CHECK(au_decoder_read(d, b, 64) == 64 && is_counter(b, 64, 96000));
    free(buf);
    au_decoder_close(d);
}

static void test_live(void) {
    int err = 0;
    AuDecoder *d = au_decoder_open(url("/live/live.mp3"), NULL, &err);
    REQUIRE(d && err == AU_OK);
    CHECK(au_decoder_duration(d) < 0);
    CHECK(au_decoder_seek(d, 1) == AU_ERR_UNSUPPORTED);
    float b[2 * 4096];
    CHECK(au_decoder_read(d, b, 4096) > 0);
    au_decoder_close(d);
    CHECK(open_range(url("/live/live.mp3?n=r"), 1, 1) == NULL);
    AuDecodeOptions *o = au_decode_options_create();
    au_decode_options_set_range(o, 1, 0);
    CHECK(au_decoder_open(url("/live/live.mp3?n=r2"), o, &err) == NULL && err == AU_ERR_UNSUPPORTED);
    au_decode_options_free(o);
}

static int interrupt_later(void *d) {
    SDL_Delay(300);
    au_decoder_interrupt(d);
    return 0;
}

// A read that waits for a slow server ends soon after au_decoder_interrupt() from another thread
static void test_interrupt(void) {
    AuDecoder *d = au_decoder_open(url("/files/long_6s.flac?bps=60000"), NULL, NULL);
    REQUIRE(d);
    const int max = 48000 * 6;
    float *buf = malloc((size_t)max * 2 * sizeof(float));
    SDL_Thread *t = SDL_CreateThread(interrupt_later, "interrupt", d);
    const Uint32 t0 = SDL_GetTicks();
    int r = 0, n = 0;
    while ((r = au_decoder_read(d, buf + 2 * n, max - n)) > 0) n += r;
    const Uint32 took = SDL_GetTicks() - t0;
    printf("   interrupted after %u ms (%d frames read)\n", took, n);
    CHECK(r == AU_ERR_CANCELLED);
    CHECK(took < 3000);
    CHECK(au_decoder_read(d, buf, 16) == AU_ERR_CANCELLED);
    CHECK(au_decoder_seek(d, 0) == AU_ERR_CANCELLED);
    SDL_WaitThread(t, NULL);
    free(buf);
    au_decoder_close(d);
}

//+-----------------------------------------------------+
//| Waveform                                            |
//+-----------------------------------------------------+

static int progress_calls;
static double progress_last;
static bool progress_ok;

static bool on_progress(double fraction, void *user) {
    progress_calls++;
    if (fraction < progress_last - 1e-9) progress_ok = false;   // never goes back
    progress_last = fraction;
    return user == NULL || progress_calls < *(int *)user;
}

static void test_waveform(void) {
    int err = -99;
    progress_calls = 0;
    progress_last = 0;
    progress_ok = true;
    const AuWaveform *w = au_waveform_analyze(fx("sine_1k_half.wav"), NULL, 100, on_progress, NULL, &err);
    REQUIRE(w && err == AU_OK);
    CHECK(w->count == 100 && fabs(w->duration - 4.0) < 1e-6 && fabs(w->seconds_per_point - 0.04) < 1e-9);
    double worst = 0;
    for (int i = 0; i < w->count; i++)
        worst = MAX(worst, MAX(fabs(w->max[i] - 0.5), MAX(fabs(w->min[i] + 0.5), fabs(w->rms[i] - 0.5 / sqrt(2)))));
    printf("   sine 0.5: largest error of min/max/rms %.2e; %d progress calls\n", worst, progress_calls);
    CHECK(worst < 1e-3);
    CHECK(progress_ok && progress_calls >= 10 && progress_last == 1.0);
    au_waveform_release(w);

    // The counter is +x left and -x right: combined it has both, mixed to mono it is silence
    w = au_waveform_analyze(fx("counter_48k.wav"), NULL, 4, NULL, NULL, &err);
    REQUIRE(w);
    CHECK(fabsf(w->max[3] - 192000 / SCALE) < 1e-9f && fabsf(w->min[3] + 192000 / SCALE) < 1e-9f);
    CHECK(fabsf(w->max[0] - 48000 / SCALE) < 1e-9f);
    au_waveform_release(w);
    AuDecodeOptions *o = au_decode_options_create();
    au_decode_options_set_format(o, 1, 0);
    w = au_waveform_analyze(fx("counter_48k.wav"), o, 4, NULL, NULL, &err);
    REQUIRE(w);
    CHECK(fabsf(w->max[3]) < 1e-6f && fabsf(w->min[3]) < 1e-6f);
    au_waveform_release(w);

    // A range: one second, from 1 s on
    au_decode_options_set_format(o, 0, 0);
    au_decode_options_set_range(o, 1.0, 1.0);
    w = au_waveform_analyze(fx("counter_48k.wav"), o, 10, NULL, NULL, &err);
    REQUIRE(w);
    CHECK(fabs(w->duration - 1.0) < 1e-9 && fabsf(w->max[9] - 96000 / SCALE) < 1e-9f &&
          fabsf(w->min[9] + 96000 / SCALE) < 1e-9f && fabsf(w->max[0] - 52800 / SCALE) < 1e-9f);
    au_waveform_release(w);

    // More points than samples: every point still has a value
    au_decode_options_set_range(o, 1.0, 5.0 / 48000);
    w = au_waveform_analyze(fx("counter_48k.wav"), o, 100, NULL, NULL, &err);
    REQUIRE(w);
    bool all = true;
    for (int i = 0; i < w->count; i++) all = all && w->max[i] > 0;
    CHECK(w->count == 100 && all);
    au_waveform_release(w);
    au_decode_options_free(o);

    // Cancelled, bad arguments, a live stream
    const int stop_after = 3;
    CHECK(au_waveform_analyze(fx("long_6s.flac"), NULL, 50, on_progress, (void *)&stop_after, &err) == NULL &&
          err == AU_ERR_CANCELLED);
    CHECK(au_waveform_analyze(fx("long_6s.flac"), NULL, 0, NULL, NULL, &err) == NULL && err == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_waveform_analyze(fx("no_such.flac"), NULL, 10, NULL, NULL, &err) == NULL && err == AU_ERR_FILE);
    CHECK(au_waveform_analyze(url("/live/live.mp3?n=w"), NULL, 10, NULL, NULL, &err) == NULL &&
          err == AU_ERR_UNSUPPORTED);
}

int main(int argc, char **argv) {
    tc_setup(argc, argv);
    REQUIRE(ts_start(&srv, tc_fixture_dir));
    RUN_TEST(test_whole_file);
    RUN_TEST(test_ranges_join);
    RUN_TEST(test_seek);
    RUN_TEST(test_lossy_range);
    RUN_TEST(test_format);
    RUN_TEST(test_errors);
    RUN_TEST(test_chained);
    RUN_TEST(test_network_file);
    RUN_TEST(test_live);
    RUN_TEST(test_interrupt);
    RUN_TEST(test_waveform);
    ts_stop(&srv);
    return tc_finish("test_decoder");
}
