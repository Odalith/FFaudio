/*
 * The application output (AU_HINT_OUTPUT "application"): hints, au_render() in real time, au_render_offline() (as
 * fast as decoding goes, the same output every run), the format coming with the render calls, the render latency.
 * Renders itself (no test device thread).
 */
#include "test_common.h"
#include "http_server.h"
#include <math.h>

#define CH 2
#define RATE 48000

typedef struct Rendered {
    float *samples;
    size_t frames;
} Rendered;

// Render offline in pieces of `piece` frames until nothing plays (at most `max_seconds`)
static Rendered render_all(const int piece, const double max_seconds) {
    Rendered r = {0};
    const size_t cap = (size_t)(max_seconds * RATE);
    r.samples = calloc(cap * CH, sizeof(float));
    REQUIRE(r.samples);
    while (r.frames < cap) {
        const int want = (int)((size_t)piece < cap - r.frames ? (size_t)piece : cap - r.frames);
        const int n = au_render_offline(r.samples + r.frames * CH, want, CH, RATE);
        REQUIRE(n >= 0);
        r.frames += (size_t)n;
        if (n < want) break;
    }
    return r;
}

static size_t first_audible(const Rendered *r) {
    for (size_t i = 0; i < r->frames; i++)
        if (fabsf(r->samples[i * CH]) > 1e-3f) return i;
    return r->frames;
}

static size_t longest_silence(const Rendered *r, const size_t from, const size_t to) {
    size_t run = 0, best = 0;
    for (size_t i = from; i < to; i++) {
        if (fabsf(r->samples[i * CH]) < 1e-3f && fabsf(r->samples[i * CH + 1]) < 1e-3f) { if (++run > best) best = run; }
        else run = 0;
    }
    return best;
}

static int init_app(const AuEventFn on_event) {
    REQUIRE(au_set_hint(AU_HINT_OUTPUT, "application") == AU_OK);
    // Not the harness's au_init(): this test renders itself (FFAUDIO_TEST_BACKEND would start a render thread too)
    const int ret = (au_init)("ffaudio-render-test", on_event, NULL);
    if (ret == AU_OK) au_set_volume(1.0f);
    return ret;
}

/* ---------- hints ---------- */

static void test_hints(void) {
    CHECK(au_set_hint(NULL, "application") == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_set_hint("FFAUDIO_NO_SUCH_HINT", "1") == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_set_hint(AU_HINT_OUTPUT, "speakers") == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_set_hint(AU_HINT_OUTPUT, NULL) == AU_OK);            // the default again
    CHECK(au_set_hint(AU_HINT_OUTPUT, "device") == AU_OK);
    REQUIRE(init_app(tc_event_cb) == AU_OK);
    CHECK(au_set_hint(AU_HINT_OUTPUT, "device") == AU_ERR_ALREADY_INITIALIZED);   // fixed for the player's lifetime
    au_shutdown();
}

/* ---------- what the application output does not have ---------- */

static void test_no_device(void) {
    float buf[64 * CH];
    CHECK(au_render(buf, 64, CH, RATE) == AU_ERR_NOT_INITIALIZED);
    CHECK(au_render_offline(buf, 64, CH, RATE) == AU_ERR_NOT_INITIALIZED);
    CHECK(au_set_render_latency(0.1) == AU_ERR_NOT_INITIALIZED);
    REQUIRE(init_app(tc_event_cb) == AU_OK);
    CHECK(au_set_device("anything") == AU_ERR_UNSUPPORTED);
    CHECK(au_set_device(NULL) == AU_ERR_UNSUPPORTED);
    CHECK(au_open_device() == AU_ERR_UNSUPPORTED);
    CHECK(au_set_output_format(2, 44100) == AU_ERR_UNSUPPORTED);
    int n = -1;
    CHECK(au_list_devices(&n) == NULL && n == 0);
    char name[64] = "x";
    CHECK(au_get_device_name(name, sizeof(name)) == 0 && name[0] == '\0');
    // Arguments
    CHECK(au_render(NULL, 64, CH, RATE) == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_render(buf, -1, CH, RATE) == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_render(buf, 64, 0, RATE) == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_render(buf, 64, 9, RATE) == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_render(buf, 64, CH, 7999) == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_render(buf, 64, CH, 400000) == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_render(buf, 0, CH, RATE) == 0);
    CHECK(au_set_render_latency(-0.1) == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_set_render_latency(11) == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_set_render_latency(NAN) == AU_ERR_INVALID_ARGUMENT);
    au_shutdown();
}

/* ---------- the format comes with the render ---------- */

static void test_format_from_render(void) {
    REQUIRE(init_app(tc_event_cb) == AU_OK);
    float buf[512 * 6];
    memset(buf, 0x7f, sizeof(buf));
    // Nothing plays: silence, in full
    CHECK(au_render(buf, 512, CH, RATE) == 512);
    bool silent = true;
    for (int i = 0; i < 512 * CH; i++) silent = silent && buf[i] == 0.0f;
    CHECK(silent);
    // The first render opened the output in its format
    CHECK(TC_WAIT_FIELD(device, 1, 3000));
    AuStatus st = tc_status();
    CHECK(st.sample_rate == RATE && st.channels == CH);
    // Another format: opened again in it
    for (int i = 0; i < 50 && (st.sample_rate != 44100 || st.channels != 6); i++) {
        CHECK(au_render(buf, 512, 6, 44100) == 512);
        tc_sleep_ms(10);
        st = tc_status();
    }
    CHECK(st.sample_rate == 44100 && st.channels == 6);
    // Its AU_EVENT_DEVICE comes after the status shows the new format (chaos delays once showed the gap)
    CHECK(TC_WAIT_FIELD(device, 2, 3000));
    au_shutdown();
}

/* ---------- offline ---------- */

// A file, rendered offline: its whole length, then 0
static void test_offline_whole_file(void) {
    REQUIRE(init_app(tc_event_cb) == AU_OK);
    au_play(fx("join_a.flac"), NULL);   // 1 s at 48 kHz
    Rendered r = render_all(1000, 5.0);
    printf("   %zu frames rendered\n", r.frames);
    CHECK(r.frames >= (size_t)RATE - 2 && r.frames <= (size_t)RATE + 2);
    CHECK(first_audible(&r) < 64);
    CHECK(longest_silence(&r, first_audible(&r), r.frames > 64 ? r.frames - 64 : 0) < 4);
    float buf[256 * CH];
    CHECK(au_render_offline(buf, 256, CH, RATE) == 0);   // nothing plays any more
    CHECK(TC_WAIT_FIELD(eof, 1, 3000));
    free(r.samples);
    au_shutdown();
}

// The same commands give the same output, whatever the buffer sizes
static void test_offline_deterministic(void) {
    Rendered runs[3];
    const int pieces[3] = { 4096, 777, 48000 };
    for (int k = 0; k < 3; k++) {
        REQUIRE(init_app(tc_event_cb) == AU_OK);
        au_play(fx("s44_stereo.flac"), NULL);    // resampled: soxr or swr state across chunks
        au_queue(fx("join_b.flac"), NULL);
        runs[k] = render_all(pieces[k], 10.0);
        au_shutdown();
    }
    printf("   %zu / %zu / %zu frames\n", runs[0].frames, runs[1].frames, runs[2].frames);
    for (int k = 1; k < 3; k++) {
        CHECK(runs[k].frames == runs[0].frames);
        CHECK(memcmp(runs[k].samples, runs[0].samples, runs[0].frames * CH * sizeof(float)) == 0);
    }
    for (int k = 0; k < 3; k++) free(runs[k].samples);
}

static const char *next_path = NULL;

// Queues the next track on AU_EVENT_PREPARE_NEXT, from the callback (on the control thread)
static void queue_on_prepare(const AuEvent *e, void *user) {
    tc_event_cb(e, user);
    if (e->type == AU_EVENT_PREPARE_NEXT && next_path) {
        au_queue(next_path, NULL);
        next_path = NULL;
    }
}

// The next track arrives in reply to the event, and still follows gaplessly: from a callback, and from a polling loop
static void test_offline_prepare_next(void) {
    // Callback
    next_path = fx("join_b.flac");
    REQUIRE(init_app(queue_on_prepare) == AU_OK);
    au_set_prepare_next(0.5);
    au_play(fx("join_a.flac"), NULL);
    Rendered a = render_all(1024, 5.0);
    au_shutdown();
    printf("   callback: %zu frames, longest silence %zu\n", a.frames, longest_silence(&a, 64, a.frames - 64));
    CHECK(a.frames >= 2 * (size_t)RATE - 4 && a.frames <= 2 * (size_t)RATE + 4);
    CHECK(longest_silence(&a, 64, a.frames - 64) < 4);

    // Polling: au_poll_event() between renders
    REQUIRE(init_app(NULL) == AU_OK);
    au_set_prepare_next(0.5);
    au_play(fx("join_a.flac"), NULL);
    Rendered b = { calloc((size_t)RATE * 5 * CH, sizeof(float)), 0 };
    REQUIRE(b.samples);
    bool queued = false;
    for (;;) {
        AuEvent e;
        while (au_poll_event(&e)) {
            if (e.type == AU_EVENT_PREPARE_NEXT && !queued) {
                au_queue(fx("join_b.flac"), NULL);
                queued = true;
            }
        }
        if (b.frames + 1024 > (size_t)RATE * 5) break;
        const int n = au_render_offline(b.samples + b.frames * CH, 1024, CH, RATE);
        REQUIRE(n >= 0);
        b.frames += (size_t)n;
        if (n < 1024) break;
    }
    au_shutdown();
    printf("   polling: %zu frames\n", b.frames);
    CHECK(queued);
    CHECK(b.frames == a.frames);
    CHECK(b.frames == a.frames && memcmp(a.samples, b.samples, a.frames * CH * sizeof(float)) == 0);
    free(a.samples);
    free(b.samples);
}

// A seek applies before the next render: the position follows exactly, the same in every run
static void test_offline_seek_and_position(void) {
    double pos[2];
    for (int k = 0; k < 2; k++) {
        REQUIRE(init_app(tc_event_cb) == AU_OK);
        au_play(fx("long_6s.flac"), NULL);
        float *buf = calloc((size_t)RATE * CH, sizeof(float));
        REQUIRE(buf);
        CHECK(au_render_offline(buf, RATE / 2, CH, RATE) == RATE / 2);
        AuStatus st = tc_status();
        CHECK(fabs(st.position - 0.5) < 0.002);     // exact: rendered, no wall clock
        au_seek(3.0);
        CHECK(au_render_offline(buf, RATE / 4, CH, RATE) == RATE / 4);
        st = tc_status();
        printf("   position after the seek: %.4f\n", st.position);
        CHECK(fabs(st.position - 3.25) < 0.002);
        pos[k] = st.position;
        // A render latency: positions are what is heard
        CHECK(au_set_render_latency(0.1) == AU_OK);
        CHECK(au_render_offline(buf, RATE / 4, CH, RATE) == RATE / 4);
        st = tc_status();
        CHECK(fabs(st.position - 3.4) < 0.002);
        free(buf);
        au_shutdown();
    }
    CHECK(pos[0] == pos[1]);
}

/* ---------- real time ---------- */

typedef struct Holder {
    FfAtomic started, result, done;
} Holder;

// More than the whole 6 s file: the call can only return at the stream's end (over 10 s away at under half speed)
// or when au_stop() ends the track, so it is still waiting when the other thread tries. (1024 frames once returned
// before the check on macOS runners: the real-time renders had buffered more than that.)
static int offline_waits(void *arg) {
    Holder *h = arg;
    enum { FRAMES = 8 * RATE };
    float *buf = malloc(sizeof(float) * FRAMES * CH);
    ffa_store(&h->started, 1);
    ffa_store(&h->result, buf ? au_render_offline(buf, FRAMES, CH, RATE) : AU_ERR_NO_MEMORY);
    ffa_store(&h->done, 1);
    free(buf);
    return 0;
}

// A track that waits for the network: au_render() goes on with silence and never waits for it; au_render_offline()
// waits, and another thread rendering meanwhile is refused
static void test_realtime_never_waits(void) {
    TsServer srv;
    REQUIRE(ts_start(&srv, tc_fixture_dir));
    char url[256];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/files/long_6s.flac?bps=6000", srv.port);   // 82 kB for 6 s: under half speed
    const bool was_verbose = tc_verbose;
    tc_verbose = true;   // the track's events and warnings: what a slow machine did differently shows in the log
    REQUIRE(init_app(tc_event_cb) == AU_OK);
    au_play(url, NULL);
    float buf[480 * CH];
    double worst = 0;
    int audible_calls = 0;
    // 10 ms renders, every 10 ms for the first 3 s, then faster than real time until the track has played and run dry
    // mid-file (the stream arrives at under half speed): buffering, the state in which macOS runners (slow timers,
    // so playback outran the download) once found au_render_offline() returning at once
    int calls = 0, silent_run = 0;
    const double t_start = ffa_now_seconds();
    while (ffa_now_seconds() - t_start < 20.0 &&
           (ffa_now_seconds() - t_start < 3.0 || audible_calls < 20 || silent_run < 20)) {
        const double t0 = ffa_now_seconds();
        CHECK(au_render(buf, 480, CH, RATE) == 480);
        worst = fmax(worst, ffa_now_seconds() - t0);
        const bool audible = fabsf(buf[0]) > 1e-3f || fabsf(buf[400]) > 1e-3f;
        audible_calls += audible;
        silent_run = audible ? 0 : silent_run + 1;
        calls++;
        tc_sleep_ms(ffa_now_seconds() - t_start < 3.0 ? 10 : 1);
    }
    printf("   slowest render %.2f ms, %d of %d with audio, then %d silent\n", worst * 1000.0, audible_calls, calls,
           silent_run);
    CHECK(audible_calls >= 20 && audible_calls < 400 && silent_run >= 20);   // played, then ran dry before its end
    AuStatus st;
    au_get_status(&st);
    printf("   status: handle %d, buffering %d, position %.2f s\n", (int)st.handle, st.buffering, st.position);
    CHECK(st.handle != 0);
    CHECK(worst < 0.05);   // a stalled read would take seconds

    // Offline waits for the stalled stream; a second renderer is refused meanwhile
    Holder h = {{0}, {0}, {0}};
    FfThread *t = ffa_thread_create(offline_waits, "offline", &h);
    REQUIRE(t);
    while (!ffa_load(&h.started)) tc_sleep_ms(1);
    tc_sleep_ms(200);
    CHECK(au_render(buf, 480, CH, RATE) == AU_ERR_WRONG_THREAD);
    const bool still_waiting = !ffa_load(&h.done);
    au_stop();                                   // ends its wait: nothing plays
    ffa_thread_join(t);
    printf("   offline render: %s, returned %d\n", still_waiting ? "waited" : "had returned", (int)ffa_load(&h.result));
    CHECK(still_waiting);
    CHECK(ffa_load(&h.result) >= 0);
    au_shutdown();
    tc_verbose = was_verbose;
    ts_stop(&srv);
}

/* ---------- FFmpeg's biquads above Nyquist ---------- */

// An EQ band above half the output rate (FFmpeg bypasses it) and a live command to it: FFmpeg's biquads then
// dereference state they never allocated and crash the process (found by the offline soak at 22.05 kHz). ffaudio does
// not send such a command; one that brings the band into range is sent and works.
static void test_command_to_band_above_nyquist(void) {
    REQUIRE(init_app(tc_event_cb) == AU_OK);
    CHECK(au_set_filters("equalizer@hi=f=15000:t=q:w=1:g=6") == AU_OK);
    au_play(fx("long_6s.flac"), NULL);
    enum { LOW_RATE = 22050, N = 1024 };
    float buf[N * CH];
    CHECK(au_render_offline(buf, N, CH, LOW_RATE) == N);
    CHECK(au_send_filter_command(0, "equalizer@hi", "g", "3") == AU_OK);    // queued: the track skips it, with a warning
    int got = 0;
    for (int i = 0; i < 20; i++) got += au_render_offline(buf, N, CH, LOW_RATE);
    CHECK(got == 20 * N);
    CHECK(au_send_filter_command(0, "equalizer@hi", "f", "5000") == AU_OK); // into range: sent, the band works again
    got = 0;
    for (int i = 0; i < 20; i++) got += au_render_offline(buf, N, CH, LOW_RATE);
    CHECK(got == 20 * N);
    float peak = 0;
    for (int i = 0; i < N * CH; i++) peak = fmaxf(peak, fabsf(buf[i]));
    CHECK(peak > 0.01f && isfinite(peak));
    au_shutdown();
}

int main(int argc, char **argv) {
    tc_setup(argc, argv);
    RUN_TEST(test_hints);
    RUN_TEST(test_no_device);
    RUN_TEST(test_format_from_render);
    RUN_TEST(test_offline_whole_file);
    RUN_TEST(test_offline_deterministic);
    RUN_TEST(test_offline_prepare_next);
    RUN_TEST(test_offline_seek_and_position);
    RUN_TEST(test_realtime_never_waits);
    RUN_TEST(test_command_to_band_above_nyquist);
    au_set_hint(AU_HINT_OUTPUT, NULL);
    return tc_finish("test_render");
}
