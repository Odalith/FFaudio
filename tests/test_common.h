/*
 * Shared helpers for the headless ffaudio test suite.
 * Tests run with SDL_AUDIODRIVER=dummy and SDL_AUDIO_DRIVER=dummy (SDL2's and SDL3's names, set by CTest) so no
 * sound hardware is needed. With
 * FFAUDIO_TEST_BACKEND=application they run on the application output instead (see "the application output as a
 * test device" below).
 */
#ifndef FFAUDIO_TEST_COMMON_H
#define FFAUDIO_TEST_COMMON_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdarg.h>

#include "tc_platform.h"
#include "../lib/ffaudio.h"
#include "../lib/ffaudio_loudness.h"

/* ---------- assertions ---------- */

static int tc_failures = 0;

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "CHECK FAILED %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        tc_failures++; \
    } } while (0)

#define REQUIRE(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "REQUIRE FAILED %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        exit(1); \
    } } while (0)

/* ---------- fixtures ---------- */

static const char *tc_fixture_dir = NULL;
static FfMutex *tc_mutex = NULL;

static const char *fx(const char *name) {
    /* Ring of buffers so several fx() results can be used in one expression. Callbacks call this
     * from the control thread too, and the library copies the path right away, so a lock is enough. */
    static char bufs[16][1024];
    static int idx = 0;
    if (tc_mutex) ffa_mutex_lock(tc_mutex);
    char *b = bufs[idx++ & 15];
    snprintf(b, 1024, "%s/%s", tc_fixture_dir, name);
    if (tc_mutex) ffa_mutex_unlock(tc_mutex);
    return b;
}

static AuStatus tc_status(void) {
    AuStatus s;
    au_get_status(&s);
    return s;
}

/* ---------- callback event recording ---------- */

typedef struct TcEvents {
    int eof;
    int eof_error;
    int eof_skip;
    int restart;
    int restart_loop;
    int prepare_next;
    int started;
    int duration;
    int device;
    int devices_changed;
    int device_failed;                 // AU_EVENT_DEVICE with ok = false
    int opened;                        // AU_EVENT_TRACK_OPENED
    int opened_with_info;              // ... where au_track_info() already had the track's details
    double opened_duration;            // data.opened.duration of the last one
    int buffering_on, buffering_off;   // on_buffering transitions (progress calls not counted)
    int meta_count;                    // on_stream_metadata calls; the first 8 are kept, with the play time then
    char meta_title[8][96], meta_artist[8][96];
    double meta_pos[8];
    int log_error;
    int32_t last_eof_handle;
    int32_t last_started_handle;
    int started_unopened;              // AU_EVENT_TRACK_STARTED for a handle whose AU_EVENT_TRACK_OPENED had not come
    int started_while_buffering;       // AU_EVENT_TRACK_STARTED while the last AU_EVENT_BUFFERING said it waits
    int32_t opened_handles[64];        // the handles of AU_EVENT_TRACK_OPENED, the first 64
    int n_opened_handles;
    int32_t last_prepare_handle;       // AU_EVENT_PREPARE_NEXT's handle (the track that nears its end)
    int32_t last_end_error;            // data.ended.error of the last AU_EVENT_TRACK_ENDED
    char last_end_message[256];        // ... and its message ("" for none)
    double last_duration;
} TcEvents;

static FfCond *tc_cond = NULL;
static TcEvents tc_ev;
static bool tc_last_buffering;   // last on_buffering state, to count transitions
static bool tc_verbose = false;

/* Optional hooks a test can install to act from inside callbacks */
static void (*tc_on_eof_hook)(bool skip, bool error, int32_t handle) = NULL;
static void (*tc_on_prepare_next_hook)(void) = NULL;

static void tc_bump(int *field);

static void tc_bump(int *field) {
    ffa_mutex_lock(tc_mutex);
    (*field)++;
    ffa_cond_broadcast(tc_cond);
    ffa_mutex_unlock(tc_mutex);
}

// The last log line from FFmpeg (they start with "FFmpeg"), under tc_mutex
static char tc_ffmpeg_log[512];
static int tc_ffmpeg_log_level = -1;

static void tc_on_log(const AuEvent *e) {
    const char *message = e->data.log.message;
    if (message && !strncmp(message, "FFmpeg", 6)) {
        ffa_mutex_lock(tc_mutex);
        snprintf(tc_ffmpeg_log, sizeof(tc_ffmpeg_log), "%s", message);
        tc_ffmpeg_log_level = (int)e->data.log.level;
        ffa_mutex_unlock(tc_mutex);
    }
    if (e->data.log.level >= AU_LOG_ERROR) tc_bump(&tc_ev.log_error);
    if (tc_verbose || e->data.log.level >= AU_LOG_ERROR)
        fprintf(stderr, "[ffaudio %d] %s\n", (int)e->data.log.level, message ? message : "(null)");
}

static void tc_on_ended(const AuEvent *e) {
    const bool skip = e->data.ended.reason == AU_END_SKIPPED, error = e->data.ended.reason == AU_END_ERROR;
    ffa_mutex_lock(tc_mutex);
    tc_ev.eof++;
    if (error) tc_ev.eof_error++;
    if (skip) tc_ev.eof_skip++;
    tc_ev.last_eof_handle = e->handle;
    tc_ev.last_end_error = e->data.ended.error;
    snprintf(tc_ev.last_end_message, sizeof(tc_ev.last_end_message), "%s",
             e->data.ended.message ? e->data.ended.message : "");
    ffa_cond_broadcast(tc_cond);
    void (*eof_hook)(bool, bool, int32_t) = tc_on_eof_hook;
    ffa_mutex_unlock(tc_mutex);
    if (tc_verbose) fprintf(stderr, "ENDED handle=%d skip=%d error=%d\n", e->handle, skip, error);
    if (eof_hook) eof_hook(skip, error, e->handle);
}

static void tc_on_stream_metadata(const AuEvent *e) {
    const double pos = tc_status().position;
    ffa_mutex_lock(tc_mutex);
    const int i = tc_ev.meta_count++;
    if (i < 8) {
        snprintf(tc_ev.meta_title[i], sizeof(tc_ev.meta_title[i]), "%s", e->data.metadata.title ? e->data.metadata.title : "");
        snprintf(tc_ev.meta_artist[i], sizeof(tc_ev.meta_artist[i]), "%s", e->data.metadata.artist ? e->data.metadata.artist : "");
        tc_ev.meta_pos[i] = pos;
    }
    ffa_cond_broadcast(tc_cond);
    ffa_mutex_unlock(tc_mutex);
}

// Every event of the players the tests start (on ffaudio's control thread)
static void tc_event_cb(const AuEvent *e, void *ud) {
    (void)ud;
    switch (e->type) {
        case AU_EVENT_LOG:
            tc_on_log(e);
            break;
        case AU_EVENT_TRACK_ENDED:
            tc_on_ended(e);
            break;
        case AU_EVENT_RESTARTED:
            if (tc_verbose) fprintf(stderr, "RESTART handle=%d pos=%.3f loop=%d\n", e->handle,
                                    e->data.restarted.position, e->data.restarted.from_loop);
            if (e->data.restarted.from_loop) tc_bump(&tc_ev.restart_loop);
            tc_bump(&tc_ev.restart);
            break;
        case AU_EVENT_PREPARE_NEXT: {
            if (tc_verbose) fprintf(stderr, "PREPARE_NEXT current=%d\n", e->handle);
            ffa_mutex_lock(tc_mutex);
            tc_ev.last_prepare_handle = e->handle;
            ffa_mutex_unlock(tc_mutex);
            tc_bump(&tc_ev.prepare_next);
            ffa_mutex_lock(tc_mutex);
            void (*prep_hook)(void) = tc_on_prepare_next_hook;
            ffa_mutex_unlock(tc_mutex);
            if (prep_hook) prep_hook();
            break;
        }
        case AU_EVENT_TRACK_STARTED:
            if (tc_verbose) fprintf(stderr, "STARTED handle=%d\n", e->handle);
            ffa_mutex_lock(tc_mutex);
            tc_ev.started++;
            tc_ev.last_started_handle = e->handle;
            if (tc_last_buffering) tc_ev.started_while_buffering++;
            {
                bool seen = false;
                for (int i = 0; i < tc_ev.n_opened_handles; i++) seen |= tc_ev.opened_handles[i] == e->handle;
                if (!seen && tc_ev.n_opened_handles < 64) tc_ev.started_unopened++;
            }
            ffa_cond_broadcast(tc_cond);
            ffa_mutex_unlock(tc_mutex);
            break;
        case AU_EVENT_DURATION:
            ffa_mutex_lock(tc_mutex);
            tc_ev.duration++;
            tc_ev.last_duration = e->data.duration.seconds;
            ffa_cond_broadcast(tc_cond);
            ffa_mutex_unlock(tc_mutex);
            break;
        case AU_EVENT_BUFFERING:
            ffa_mutex_lock(tc_mutex);
            if (e->data.buffering.active != tc_last_buffering) {
                if (e->data.buffering.active) tc_ev.buffering_on++;
                else tc_ev.buffering_off++;
                tc_last_buffering = e->data.buffering.active;
                ffa_cond_broadcast(tc_cond);   // for TC_WAIT_FIELD(buffering_on, ...)
            }
            ffa_mutex_unlock(tc_mutex);
            break;
        case AU_EVENT_STREAM_METADATA:
            tc_on_stream_metadata(e);
            break;
        case AU_EVENT_DEVICES_CHANGED:
            tc_bump(&tc_ev.devices_changed);
            break;
        case AU_EVENT_TRACK_OPENED: {
            const AuMediaInfo *info = au_track_info(e->handle);   // the event promises it is there now
            ffa_mutex_lock(tc_mutex);
            tc_ev.opened++;
            if (info) tc_ev.opened_with_info++;
            if (tc_ev.n_opened_handles < 64) tc_ev.opened_handles[tc_ev.n_opened_handles++] = e->handle;
            tc_ev.opened_duration = e->data.opened.duration;
            ffa_cond_broadcast(tc_cond);
            ffa_mutex_unlock(tc_mutex);
            au_media_info_release(info);
            break;
        }
        case AU_EVENT_DEVICE:
            if (!e->data.device.ok) tc_bump(&tc_ev.device_failed);
            else tc_bump(&tc_ev.device);
            break;
        default:
            break;
    }
}

static TcEvents tc_snapshot(void) {
    ffa_mutex_lock(tc_mutex);
    const TcEvents e = tc_ev;
    ffa_mutex_unlock(tc_mutex);
    return e;
}

static void tc_reset_events(void) {
    ffa_mutex_lock(tc_mutex);
    memset(&tc_ev, 0, sizeof(tc_ev));
    tc_last_buffering = false;
    ffa_mutex_unlock(tc_mutex);
}

/* Wait until `field` of the event counters reaches `target` or the timeout elapses. */
#define TC_WAIT_FIELD(field, target, timeout_ms) tc_wait_field(offsetof(TcEvents, field), (target), (timeout_ms))

#include <stddef.h>
static bool tc_wait_field(size_t offset, int target, uint32_t timeout_ms) {
    const uint32_t deadline = tc_ticks() + timeout_ms;
    bool ok = false;
    ffa_mutex_lock(tc_mutex);
    for (;;) {
        const int value = *(int *)((char *)&tc_ev + offset);
        if (value >= target) { ok = true; break; }
        const uint32_t now = tc_ticks();
        if ((int32_t)(deadline - now) <= 0) break;
        ffa_cond_wait_ms(tc_cond, tc_mutex, (int)(deadline - now));
    }
    ffa_mutex_unlock(tc_mutex);
    return ok;
}

static void tc_sleep_ms(uint32_t ms) { ffa_sleep_ms(ms); }

/* ---------- player setup ---------- */

// Output channel count and sample rate for the next tc_init_player*() call (0 = device default)
static int tc_output_channels = 0;
static int tc_output_rate = 0;

/* ---------- the application output as a test device ---------- */

// FFAUDIO_TEST_BACKEND=application runs the suite on the application output (AU_HINT_OUTPUT "application"): a thread
// takes the mix with au_render() at real-time pace, as SDL's dummy driver plays, and writes it to
// SDL_AUDIO_DISK_OUTPUT_FILE when the disk driver is asked for, as SDL's disk driver does (the tests that capture the
// output read that file). It starts with every au_init() and stops before every au_shutdown() (the macros below).
static bool tc_app_backend = false;
static FfThread *tc_device_thread = NULL;
static FfAtomic tc_device_stop;
static int tc_device_channels = 2, tc_device_rate = 48000;

// The tests that need a real device (device lists, au_set_device(), driver failures, au_set_output_format()) skip
// themselves on the application output
#define TC_DEVICE_ONLY() do { \
    if (tc_app_backend) { printf("   (skipped: the application output has no device)\n"); return; } \
} while (0)

// Either name says "disk" (SDL3's or SDL2's; sdl2-compat copies SDL2's to SDL3's when it loads, so the other one can
// still say what the environment said before a test chose the disk driver)
static bool tc_disk_driver(void) {
    const char *a = getenv("SDL_AUDIO_DRIVER"), *b = getenv("SDL_AUDIODRIVER");
    return (a && strcmp(a, "disk") == 0) || (b && strcmp(b, "disk") == 0);
}

static int tc_device_main(void *arg) {
    (void)arg;
    const int frames = 1024, ch = tc_device_channels, rate = tc_device_rate;
    float *buf = malloc(sizeof(float) * (size_t)frames * (size_t)ch);
    const char *path = getenv("SDL_AUDIO_DISK_OUTPUT_FILE");
    if (!path) path = getenv("SDL_DISKAUDIOFILE");
    FILE *f = tc_disk_driver() && path ? fopen(path, "wb") : NULL;
    const char *ts = getenv("SDL_AUDIO_DISK_TIMESCALE");
    const double scale = ts && atof(ts) > 0 ? atof(ts) : 1.0;
    const double period = (double)frames / rate * scale;
    double next = ffa_now_seconds();
    while (buf && !ffa_load(&tc_device_stop)) {
        if (au_render(buf, frames, ch, rate) == frames && f) fwrite(buf, sizeof(float) * (size_t)ch, (size_t)frames, f);
        next += period;
        const double wait = next - ffa_now_seconds();
        if (wait > 0) ffa_sleep_ms((int)(wait * 1000.0 + 0.5));
        else if (wait < -0.5) next = ffa_now_seconds();   // far behind (a stopped debugger): no catching up
    }
    if (f) fclose(f);
    free(buf);
    return 0;
}

static void tc_device_start(void) {
    if (!tc_app_backend || tc_device_thread) return;
    tc_device_channels = tc_output_channels > 0 ? tc_output_channels : 2;
    tc_device_rate = tc_output_rate > 0 ? tc_output_rate : 48000;
    ffa_store(&tc_device_stop, 0);
    tc_device_thread = ffa_thread_create(tc_device_main, "tc_device", NULL);
    REQUIRE(tc_device_thread);
}

static void tc_device_stop_thread(void) {
    if (!tc_device_thread) return;
    ffa_store(&tc_device_stop, 1);
    ffa_thread_join(tc_device_thread);
    tc_device_thread = NULL;
}

static int tc_au_init(const char *app_name, const AuEventFn on_event, void *user_data) {
    const int ret = (au_init)(app_name, on_event, user_data);
    if (ret == AU_OK) tc_device_start();
    return ret;
}

// No render may run during au_shutdown(): the device stops first (and comes back if the call was refused)
static int tc_au_shutdown(void) {
    const bool had = tc_device_thread != NULL;
    tc_device_stop_thread();
    const int ret = (au_shutdown)();
    if (ret != AU_OK && had) tc_device_start();
    return ret;
}

#define au_init(app_name, on_event, user_data) tc_au_init(app_name, on_event, user_data)
#define au_shutdown() tc_au_shutdown()

// Start a player with the tests' settings, and open the system default device in the format asked for (one
// AU_EVENT_DEVICE)
static int tc_initialize(int loop_count, double prepare_next_seconds) {
    const int ret = au_init("ffaudio-tests", tc_event_cb, NULL);
    if (ret != AU_OK) return ret;
    au_set_volume(0.5f);
    au_set_loop_count(loop_count);
    if (prepare_next_seconds > 0) au_set_prepare_next(prepare_next_seconds);
    if (tc_app_backend) return AU_OK;   // the test device's first render opens the output in its format
    if (au_set_output_format(tc_output_channels, tc_output_rate) != AU_OK) return AU_ERR_INVALID_ARGUMENT;
    return au_open_device();
}

// A player with its device open: waits for the first AU_EVENT_DEVICE (the tests count from a known state)
static int tc_init_player_cfg(int loop_count, double prepare_next_seconds) {
    const int ret = tc_initialize(loop_count, prepare_next_seconds);
    if (ret != 0) return ret;
    if (!TC_WAIT_FIELD(device, 1, 5000)) return AU_ERR_DEVICE;
    return AU_OK;
}

static int tc_init_player(int loop_count) {
    return tc_init_player_cfg(loop_count, 0);
}

// A play-options object with a range (0, 0 = the whole file) and filters (NULL = none). au_play() and au_queue()
// copy it: tc_play()/tc_queue() free it right after the call.
static AuPlayOptions *tc_options(double start_seconds, double length_seconds, const char *filters) {
    AuPlayOptions *o = au_play_options_create();
    REQUIRE(o);
    REQUIRE(au_play_options_set_range(o, start_seconds, length_seconds) == AU_OK);
    REQUIRE(au_play_options_set_filters(o, filters) == AU_OK);
    return o;
}

static int32_t tc_play(const char *path, AuPlayOptions *options) {
    const int32_t h = au_play(path, options);
    au_play_options_free(options);
    return h;
}

static int32_t tc_queue(const char *path, AuPlayOptions *options) {
    const int32_t h = au_queue(path, options);
    au_play_options_free(options);
    return h;
}

static void tc_setup(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <fixture-dir>\n", argv[0]);
        exit(2);
    }
    tc_fixture_dir = argv[1];
    tc_verbose = getenv("FFAUDIO_TEST_VERBOSE") != NULL;
    const char *backend = getenv("FFAUDIO_TEST_BACKEND");
    if (backend && strcmp(backend, "application") == 0) {
        tc_app_backend = true;
        REQUIRE(au_set_hint(AU_HINT_OUTPUT, "application") == AU_OK);
        printf("(on the application output)\n");
    }
    if (!getenv("SDL_AUDIODRIVER")) tc_setenv("SDL_AUDIODRIVER", "dummy");     // SDL2
    if (!getenv("SDL_AUDIO_DRIVER")) tc_setenv("SDL_AUDIO_DRIVER", "dummy");   // SDL3
    // The dummy and disk drivers sleep once per period, so a late timer slows their clock by its lateness per period:
    // SDL2's period here was 2048 frames (ffaudio asked for it), SDL3's default is 1024, which made the clock on
    // GitHub's macOS VMs (5 ms sleeps ~13 ms late) twice as slow as with SDL2. Ignored by SDL2 and the application
    // output
    if (!getenv("SDL_AUDIO_DEVICE_SAMPLE_FRAMES")) tc_setenv("SDL_AUDIO_DEVICE_SAMPLE_FRAMES", "2048");
    tc_mutex = ffa_mutex_create();
    tc_cond = ffa_cond_create();
    REQUIRE(tc_mutex && tc_cond);
}

static int tc_finish(const char *name) {
    // Nothing may call back into the harness any more: scan workers outlive the player, and call on_cached
    au_gain_scan_stop();
    ffa_cond_destroy(tc_cond);
    ffa_mutex_destroy(tc_mutex);
    tc_cond = NULL;
    tc_mutex = NULL;
    if (tc_failures) {
        fprintf(stderr, "%s: %d check(s) failed\n", name, tc_failures);
        return 1;
    }
    printf("%s: OK\n", name);
    return 0;
}

#define RUN_TEST(fn) do { \
    printf("-- %s\n", #fn); fflush(stdout); \
    tc_reset_events(); \
    fn(); \
} while (0)

#endif // FFAUDIO_TEST_COMMON_H
