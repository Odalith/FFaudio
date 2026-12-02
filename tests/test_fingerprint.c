/*
 * Audio fingerprints (au_fingerprint_analyze(), au_fingerprint_compare()). The signals are written here, so no fixture
 * archive is needed: a 40 s sequence of notes with harmonics (a melody of sorts, which Chromaprint's chroma features
 * see), the same at another sample rate and after 5 s of silence, and an unrelated sequence. With fpcalc on the PATH
 * (Chromaprint's tool), ffaudio's raw fingerprint is compared with its own.
 */
#include "test_common.h"
#include "http_server.h"
#include "../lib/ffaudio_decoder.h"
#include <math.h>

static char wav_a44[1100], wav_a48[1100], wav_a_late[1100], wav_b[1100];

static void put32(FILE *f, uint32_t v) { const uint8_t b[4] = { v, v >> 8, v >> 16, v >> 24 }; fwrite(b, 1, 4, f); }
static void put16(FILE *f, uint16_t v) { const uint8_t b[2] = { v, v >> 8 }; fwrite(b, 1, 2, f); }

// 16-bit stereo WAV: `silence` seconds, then `seconds` of notes chosen by `seed` (a new note every 0.25 s)
static void write_melody(const char *path, const int rate, const double seconds, const double silence, uint32_t seed) {
    FILE *f = fopen(path, "wb");
    REQUIRE(f);
    const uint32_t frames = (uint32_t)((seconds + silence) * rate), data = frames * 4;
    fwrite("RIFF", 1, 4, f); put32(f, 36 + data); fwrite("WAVEfmt ", 1, 8, f);
    put32(f, 16); put16(f, 1); put16(f, 2); put32(f, (uint32_t)rate); put32(f, (uint32_t)rate * 4); put16(f, 4);
    put16(f, 16); fwrite("data", 1, 4, f); put32(f, data);
    const uint32_t lead = (uint32_t)(silence * rate), note_len = (uint32_t)(0.25 * rate);
    double freq = 440, phase[4] = {0};
    for (uint32_t i = 0; i < frames; i++) {
        float v = 0;
        if (i >= lead) {
            const uint32_t k = i - lead;
            if (k % note_len == 0) {
                seed = seed * 1664525u + 1013904223u;
                freq = 440.0 * pow(2.0, ((int)(seed >> 24) % 37 - 18) / 12.0);   // within 1.5 octaves of A4
            }
            const double t = (double)(k % note_len) / note_len;
            const double env = t < 0.02 ? t / 0.02 : exp(-3.0 * t);
            for (int h = 0; h < 4; h++) {
                phase[h] += 2 * M_PI * freq * (h + 1) / rate;
                v += (float)(env * sin(phase[h]) * 0.25 / (h + 1));
            }
        }
        const int16_t s = (int16_t)lrintf(v * 30000.0f);
        put16(f, (uint16_t)s);
        put16(f, (uint16_t)s);
    }
    fclose(f);
}

static const AuFingerprint *analyze(const char *path, const double max_seconds) {
    int err = 0;
    const AuFingerprint *fp = au_fingerprint_analyze(path, NULL, max_seconds, NULL, NULL, &err);
    if (!fp) fprintf(stderr, "   %s: error %d (%s)\n", path, err, au_result_string(err));
    return fp;
}

static double score_of(const AuFingerprint *a, const AuFingerprint *b, const double max_offset, double *offset) {
    double score = -1, off = 0;
    CHECK(au_fingerprint_compare(a, b, max_offset, &score, &off) == AU_OK);
    if (offset) *offset = off;
    return score;
}

static void test_fingerprints(void) {
    const AuFingerprint *a44 = analyze(wav_a44, 0);
    REQUIRE(a44);
    printf("   %d values, %.2f s of %.2f s, algorithm %d, text %.40s...\n", a44->count, a44->seconds, a44->duration,
           a44->algorithm, a44->text);
    CHECK(a44->count > 250 && a44->text && strlen(a44->text) > 100);
    CHECK(fabs(a44->duration - 40.0) < 0.01 && fabs(a44->seconds - 40.0) < 0.05);

    // The same every time
    const AuFingerprint *again = analyze(wav_a44, 0);
    REQUIRE(again);
    CHECK(again->count == a44->count && memcmp(again->raw, a44->raw, (size_t)a44->count * 4) == 0);
    CHECK(strcmp(again->text, a44->text) == 0);
    au_fingerprint_release(again);

    // The same music at another rate, later, and other music
    const AuFingerprint *a48 = analyze(wav_a48, 0), *late = analyze(wav_a_late, 0), *b = analyze(wav_b, 0);
    REQUIRE(a48 && late && b);
    double offset = 0;
    const double same_rate = score_of(a44, a48, 2.0, &offset);
    printf("   44.1 vs 48 kHz: %.3f (offset %.2f s)\n", same_rate, offset);
    CHECK(same_rate > 0.9 && fabs(offset) < 0.3);
    const double shifted = score_of(a44, late, 10.0, &offset);
    printf("   5 s later: %.3f at %.2f s\n", shifted, offset);
    CHECK(shifted > 0.85 && fabs(offset - 5.0) < 0.3);
    const double other = score_of(a44, b, 10.0, NULL);
    printf("   other music: %.3f\n", other);
    CHECK(other < 0.7);
    // Arguments
    double s;
    CHECK(au_fingerprint_compare(NULL, b, 1, &s, NULL) == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_fingerprint_compare(a44, b, -1, &s, NULL) == AU_ERR_INVALID_ARGUMENT);

    // At most 10 s, and a range of the late file: the same as the start of the first one
    const AuFingerprint *first10 = analyze(wav_a44, 10);
    REQUIRE(first10);
    CHECK(fabs(first10->seconds - 10.0) < 0.05 && fabs(first10->duration - 40.0) < 0.01);
    CHECK(first10->count < a44->count / 3);
    AuDecodeOptions *o = au_decode_options_create();
    REQUIRE(o);
    REQUIRE(au_decode_options_set_range(o, 5.0, 20.0) == AU_OK);
    int err = 0;
    const AuFingerprint *ranged = au_fingerprint_analyze(wav_a_late, o, 0, NULL, NULL, &err);
    REQUIRE(ranged);
    CHECK(fabs(ranged->duration - 20.0) < 0.01);
    const double r = score_of(a44, ranged, 2.0, &offset);
    printf("   range 5 s + 20 s of the late file: %.3f at %.2f s\n", r, offset);
    CHECK(r > 0.85 && fabs(offset) < 0.3);
    au_decode_options_free(o);

    au_fingerprint_release(ranged);
    au_fingerprint_release(first10);
    au_fingerprint_release(a44);
    au_fingerprint_release(a48);
    au_fingerprint_release(late);
    au_fingerprint_release(b);
}

static int progress_calls;
static bool cancel_at_half(double fraction, void *user) {
    (void)user;
    progress_calls++;
    return fraction < 0.5;
}

static void test_progress_cancel_and_errors(void) {
    int err = 0;
    progress_calls = 0;
    CHECK(au_fingerprint_analyze(wav_a44, NULL, 0, cancel_at_half, NULL, &err) == NULL);
    CHECK(err == AU_ERR_CANCELLED && progress_calls > 5);
    CHECK(au_fingerprint_analyze(NULL, NULL, 0, NULL, NULL, &err) == NULL && err == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_fingerprint_analyze(wav_a44, NULL, -1, NULL, NULL, &err) == NULL && err == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_fingerprint_analyze(fx("does_not_exist.flac"), NULL, 0, NULL, NULL, &err) == NULL && err < 0);
    au_fingerprint_release(NULL);
}

static void test_url(void) {
    TsServer srv;
    REQUIRE(ts_start(&srv, tc_fixture_dir));
    char url[256];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/files/fp_a44.wav", srv.port);
    const AuFingerprint *remote = analyze(url, 0), *local = analyze(wav_a44, 0);
    CHECK(remote && local && remote->count == local->count &&
          memcmp(remote->raw, local->raw, (size_t)local->count * 4) == 0);
    au_fingerprint_release(remote);
    au_fingerprint_release(local);
    ts_stop(&srv);
}

typedef struct Job {
    const AuFingerprint *fp;
} Job;

static int analyze_job(void *arg) {
    ((Job *)arg)->fp = au_fingerprint_analyze(wav_a44, NULL, 15, NULL, NULL, NULL);
    return 0;
}

// Several threads at once (ThreadSanitizer: Chromaprint's contexts are made under a lock), each the same result
static void test_threads_at_once(void) {
    Job jobs[4] = {{0}};
    FfThread *t[4];
    for (int i = 0; i < 4; i++) REQUIRE((t[i] = ffa_thread_create(analyze_job, "fingerprint", &jobs[i])) != NULL);
    for (int i = 0; i < 4; i++) ffa_thread_join(t[i]);
    for (int i = 0; i < 4; i++) {
        CHECK(jobs[i].fp != NULL);
        if (jobs[i].fp && jobs[0].fp)
            CHECK(jobs[i].fp->count == jobs[0].fp->count &&
                  memcmp(jobs[i].fp->raw, jobs[0].fp->raw, (size_t)jobs[0].fp->count * 4) == 0);
    }
    for (int i = 0; i < 4; i++) au_fingerprint_release(jobs[i].fp);
}

// Chromaprint's own tool, when it is installed: the same fingerprint (fpcalc resamples with FFmpeg's swresample,
// ffaudio with soxr, so the raw values may differ in a few bits)
static void test_against_fpcalc(void) {
#ifdef _WIN32
    FILE *p = _popen("fpcalc -version", "r");
#else
    FILE *p = popen("fpcalc -version 2>/dev/null", "r");
#endif
    char line[256] = "";
    const bool have = p && fgets(line, sizeof(line), p) && strstr(line, "fpcalc");
#ifdef _WIN32
    if (p) _pclose(p);
#else
    if (p) pclose(p);
#endif
    if (!have) {
        printf("   (no fpcalc on the PATH: skipped)\n");
        return;
    }
    char cmd[1300];
    snprintf(cmd, sizeof(cmd), "fpcalc -raw -length 0 \"%s\"", wav_a44);
#ifdef _WIN32
    p = _popen(cmd, "r");
#else
    p = popen(cmd, "r");
#endif
    REQUIRE(p);
    static char out[1 << 20];
    const size_t n = fread(out, 1, sizeof(out) - 1, p);
    out[n] = '\0';
#ifdef _WIN32
    _pclose(p);
#else
    pclose(p);
#endif
    char *fpl = strstr(out, "FINGERPRINT=");
    REQUIRE(fpl);
    static uint32_t theirs[20000];
    int count = 0;
    for (char *c = fpl + 12; *c && *c != '\n' && count < 20000;) {
        theirs[count++] = (uint32_t)strtoul(c, &c, 10);
        if (*c == ',') c++;
    }
    const AuFingerprint *ours = analyze(wav_a44, 0);
    REQUIRE(ours);
    const int m = ours->count < count ? ours->count : count;
    int64_t bits = 0;
    for (int i = 0; i < m; i++) {
        uint32_t x = ours->raw[i] ^ theirs[i];
        while (x) { bits++; x &= x - 1; }
    }
    const double agreement = 1.0 - (double)bits / (32.0 * m);
    printf("   %s   fpcalc: %d values, ffaudio: %d; agreement %.3f\n", line, count, ours->count, agreement);
    CHECK(abs(count - ours->count) <= 2);
    CHECK(agreement > 0.95);
    au_fingerprint_release(ours);
}

int main(int argc, char **argv) {
    tc_setup(argc, argv);
    snprintf(wav_a44, sizeof(wav_a44), "%s/fp_a44.wav", tc_fixture_dir);
    snprintf(wav_a48, sizeof(wav_a48), "%s/fp_a48.wav", tc_fixture_dir);
    snprintf(wav_a_late, sizeof(wav_a_late), "%s/fp_a_late.wav", tc_fixture_dir);
    snprintf(wav_b, sizeof(wav_b), "%s/fp_b.wav", tc_fixture_dir);
    write_melody(wav_a44, 44100, 40, 0, 12345);
    write_melody(wav_a48, 48000, 40, 0, 12345);
    write_melody(wav_a_late, 44100, 35, 5, 12345);
    write_melody(wav_b, 44100, 40, 0, 777);

    int err = 0;
    const AuFingerprint *probe = au_fingerprint_analyze(wav_a44, NULL, 1, NULL, NULL, &err);
    if (!probe && err == AU_ERR_UNSUPPORTED) {
        printf("-- built without Chromaprint: au_fingerprint_analyze() says AU_ERR_UNSUPPORTED\n");
        double s;
        CHECK(au_fingerprint_compare(NULL, NULL, 1, &s, NULL) == AU_ERR_INVALID_ARGUMENT);
        return tc_finish("test_fingerprint");
    }
    au_fingerprint_release(probe);
    RUN_TEST(test_fingerprints);
    RUN_TEST(test_progress_cancel_and_errors);
    RUN_TEST(test_url);
    RUN_TEST(test_threads_at_once);
    RUN_TEST(test_against_fpcalc);
    return tc_finish("test_fingerprint");
}
