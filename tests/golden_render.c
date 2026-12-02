/*
 * Renders a fixed playlist through SDL's disk driver and writes the audio, without the silence before and after it,
 * to a file (float32, interleaved stereo, 44100 Hz). Nothing in the playlist depends on timing: tracks are queued
 * from on_prepare_next and no API call waits for anything. Two runs of the same build give the same samples, so a
 * render from before a change, compared with one after it, shows whether the change altered what is heard.
 *
 * Not a CTest: the reference has to come from the same machine and FFmpeg build (resamplers and lossy decoders
 * differ between versions).
 *
 *   golden_render [--application] <fixture-dir> <out.f32> [reference.f32]
 *
 * With a reference, the render is compared with it; the exit status is 0 when they are identical, 3 when not.
 * --application renders through the application output with au_render_offline() instead of the disk driver: the
 * mixer is the same, so it must give the disk driver's render to within 1e-6 (a shifted start or a wrong gain is far
 * larger). Not exactly: the mixer's gain ramps are exact at the edges of 64-frame blocks that start with each chunk,
 * and the disk driver's chunks (its 2048-frame buffers) and the offline ones (1024) split a chunk that a crossfade
 * starts in differently, which moves ramp values by up to a few 1e-7.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "tc_platform.h"
#include "../lib/ffaudio.h"
#include "../lib/ffaudio_loudness.h"

typedef struct Item {
    const char *file;
    const char *filters;
} Item;

static const Item playlist[] = {
    { "join_a.flac", NULL },             // 48 kHz, resampled; gapless into the next
    { "join_b.flac", NULL },
    { "long_6s.flac", NULL },            // crossfades into the next (0.5 s, equal power)
    { "long_6s.flac", NULL },
    { "rg_tagged.flac", NULL },          // ReplayGain -6 dB
    { "s48_51.flac", NULL },             // 5.1, mixed down
    { "s44_mono.wav", NULL },
    { "s44_stereo.flac", "volume=0.5" }, // through the track's own filter graph
    { "s48_stereo.ogg", NULL },          // Vorbis
};
#define N_ITEMS ((int)(sizeof(playlist) / sizeof(playlist[0])))
#define CHANNELS 2
#define RATE 44100

static char paths[N_ITEMS][1024];
static FfAtomic next_item;   // next playlist item to queue
static FfAtomic ended, errors;

static void queue(const int i) {
    AuPlayOptions *o = au_play_options_create();
    if (o && au_play_options_set_filters(o, playlist[i].filters) != AU_OK) fprintf(stderr, "bad filters %d\n", i);
    if (i == 0) au_play(paths[i], o);
    else au_queue(paths[i], o);
    au_play_options_free(o);
}

static void on_prepare_next(int32_t handle, void *user) {
    (void)handle; (void)user;
    const int i = ffa_fetch_add(&next_item, 1);
    if (i < N_ITEMS) queue(i);
}

static void on_eof(bool skip, bool error, int32_t handle, void *user) {
    (void)skip; (void)handle; (void)user;
    if (error) ffa_fetch_add(&errors, 1);
    ffa_fetch_add(&ended, 1);
}

static void on_log(const char *message, int64_t request, enum AU_LOG_LEVEL level, void *user) {
    (void)request; (void)user;
    if (level >= AU_LOG_WARNING) fprintf(stderr, "[ffaudio %d] %s\n", (int)level, message);
}

static void on_event(const AuEvent *e, void *user) {
    switch (e->type) {
        case AU_EVENT_LOG: on_log(e->data.log.message, e->data.log.request, e->data.log.level, user); break;
        case AU_EVENT_TRACK_ENDED:
            on_eof(e->data.ended.reason == AU_END_SKIPPED, e->data.ended.reason == AU_END_ERROR, e->handle, user);
            break;
        case AU_EVENT_PREPARE_NEXT: on_prepare_next(e->handle, user); break;
        default: break;
    }
}

static void set_env(const char *name, const char *value) {
#ifdef _WIN32
    char buf[1200];
    snprintf(buf, sizeof(buf), "%s=%s", name, value);
    _putenv(buf);
#else
    setenv(name, value, 1);
#endif
}

static float *read_floats(const char *path, size_t *count) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    float *data = malloc((size_t)size + sizeof(float));
    if (data && fread(data, 1, (size_t)size, f) != (size_t)size) { free(data); data = NULL; }
    fclose(f);
    *count = (size_t)size / sizeof(float);
    return data;
}

static bool silent_frame(const float *s) {
    for (int c = 0; c < CHANNELS; c++)
        if (s[c] != 0.0f) return false;
    return true;
}

static int compare(const float *a, const size_t na, const char *ref_path, const double tolerance) {
    size_t nb = 0;
    float *b = read_floats(ref_path, &nb);
    if (!b) { fprintf(stderr, "cannot read %s\n", ref_path); return 2; }
    const size_t n = na < nb ? na : nb;
    size_t differing = 0, first = (size_t)-1, worst_at = 0;
    double worst = 0;
    for (size_t i = 0; i < n; i++) {
        const double d = fabs((double)a[i] - (double)b[i]);
        if (d > 0) {
            differing++;
            if (first == (size_t)-1) first = i;
            if (d > worst) { worst = d; worst_at = i; }
        }
    }
    printf("render %zu frames, reference %zu frames; %zu samples differ", na / CHANNELS, nb / CHANNELS, differing);
    if (differing)
        printf(" (first at %.4f s, largest %.3g at %.4f s)", (double)(first / CHANNELS) / RATE, worst,
               (double)(worst_at / CHANNELS) / RATE);
    printf("\n");
    free(b);
    if (tolerance > 0 && na == nb && worst <= tolerance) {
        printf("within the tolerance of %g\n", tolerance);
        return 0;
    }
    return na == nb && differing == 0 ? 0 : 3;
}

// Everything au_render_offline() gives until nothing plays, as a capture file would hold it
static float *render_offline_all(size_t *n_floats) {
    size_t cap = (size_t)RATE * CHANNELS * 30, n = 0;
    float *buf = malloc(cap * sizeof(float));
    for (;;) {
        if (!buf) return NULL;
        if (n + 4096 * CHANNELS > cap) {
            float *grown = realloc(buf, cap * 2 * sizeof(float));
            if (!grown) { free(buf); return NULL; }
            buf = grown;
            cap *= 2;
        }
        const int got = au_render_offline(buf + n, 4096, CHANNELS, RATE);
        if (got < 0) { free(buf); return NULL; }
        n += (size_t)got * CHANNELS;
        if (got < 4096) break;
    }
    *n_floats = n;
    return buf;
}

int main(int argc, char **argv) {
    const bool application = argc > 1 && strcmp(argv[1], "--application") == 0;
    if (application) {
        argc--;
        argv++;
    }
    if (argc < 3) {
        fprintf(stderr, "usage: %s [--application] <fixture-dir> <out.f32> [reference.f32]\n", argv[0]);
        return 2;
    }
    if (application && au_set_hint(AU_HINT_OUTPUT, "application") != AU_OK) return 2;
    char capture[1100];
    snprintf(capture, sizeof(capture), "%s.capture", argv[2]);
    remove(capture);
    set_env("SDL_AUDIODRIVER", "disk");             // SDL2
    set_env("SDL_AUDIO_DRIVER", "disk");            // SDL3
    set_env("SDL_DISKAUDIOFILE", capture);          // SDL2
    set_env("SDL_AUDIO_DISK_OUTPUT_FILE", capture); // SDL3 (sdl2-compat)
    for (int i = 0; i < N_ITEMS; i++) snprintf(paths[i], sizeof(paths[i]), "%s/%s", argv[1], playlist[i].file);

    au_gain_cache_set_file(""); // memory only: no values from (or for) the user's cache
    if (au_init("ffaudio-golden", on_event, NULL) != AU_OK) {
        fprintf(stderr, "could not start the player\n");
        return 2;
    }
    au_set_prepare_next(4);
    if (!application) au_set_output_format(CHANNELS, RATE); // the device opens in it with the first track
    const AuCrossfade xf = { .on_track_end = { .seconds = 0.5, .curve = AU_FADE_EQUAL_POWER },
                                 .min_track_seconds = 2.0 };
    au_set_crossfade(&xf);
    const AuReplayGainSettings rg = { .mode = AU_REPLAYGAIN_TRACK };
    au_set_replaygain(&rg);
    ffa_store(&next_item, 2);
    queue(0);
    queue(1);

    size_t n = 0;
    float *s = NULL;
    if (application) {
        s = render_offline_all(&n);
        const uint32_t deadline = tc_ticks() + 5000;   // the last ends are reported
        while (ffa_load(&ended) < N_ITEMS && (int32_t)(deadline - tc_ticks()) > 0) ffa_sleep_ms(5);
    }
    else {
        const uint32_t deadline = tc_ticks() + 60000;
        while (ffa_load(&ended) < N_ITEMS && (int32_t)(deadline - tc_ticks()) > 0) ffa_sleep_ms(20);
        ffa_sleep_ms(400); // the tail reaches the device
    }
    au_shutdown();
    if (ffa_load(&ended) < N_ITEMS || ffa_load(&errors)) {
        fprintf(stderr, "%d of %d tracks ended, %d with errors\n", ffa_load(&ended), N_ITEMS,
                ffa_load(&errors));
        return 2;
    }

    if (!application) {
        s = read_floats(capture, &n);
        remove(capture);
    }
    if (!s) { fprintf(stderr, "no capture\n"); return 2; }
    size_t first = 0, last = n / CHANNELS;
    while (first < last && silent_frame(s + first * CHANNELS)) first++;
    while (last > first && silent_frame(s + (last - 1) * CHANNELS)) last--;
    const float *audio = s + first * CHANNELS;
    const size_t count = (last - first) * CHANNELS;
    FILE *out = fopen(argv[2], "wb");
    if (!out || fwrite(audio, sizeof(float), count, out) != count) { fprintf(stderr, "cannot write %s\n", argv[2]); return 2; }
    fclose(out);
    printf("%s: %.3f s of audio\n", argv[2], (double)(last - first) / RATE);

    const int ret = argc > 3 ? compare(audio, count, argv[3], application ? 1e-6 : 0) : 0;
    free(s);
    return ret;
}
