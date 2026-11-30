/*
 * Background measurement queue tests: requests, de-duplication, priorities, albums, cancelling, errors,
 * worker configuration, and the player's measure_missing / measure_wait_ms.
 */
#include "test_common.h"
#include "../lib/ffaudio_loudness.h"
#include <math.h>

/* ---------- recording the callback ---------- */

#define MAX_DONE 256
static SDL_mutex *done_lock;
static char *done_path[MAX_DONE];
static int done_result[MAX_DONE];
static SDL_threadID done_thread[MAX_DONE];   // the worker that reported it
static int done_n = 0;

static void on_cached(const char *path, int result, const AuReplayGain *rg, void *user) {
    (void)user;
    SDL_LockMutex(done_lock);
    if (done_n < MAX_DONE) {
        done_path[done_n] = strdup(path);
        done_result[done_n] = result;
        done_thread[done_n] = SDL_ThreadID();
        done_n++;
    }
    SDL_UnlockMutex(done_lock);
    if (result == AU_OK && !rg) tc_failures++;
}

static void reset_done(void) {
    SDL_LockMutex(done_lock);
    for (int i = 0; i < done_n; i++) free(done_path[i]);
    done_n = 0;
    SDL_UnlockMutex(done_lock);
}

static int done_count(void) {
    SDL_LockMutex(done_lock);
    const int n = done_n;
    SDL_UnlockMutex(done_lock);
    return n;
}

// Position of `file` among the callbacks, -1 if absent
static int done_index(const char *file) {
    int at = -1;
    SDL_LockMutex(done_lock);
    for (int i = 0; i < done_n && at < 0; i++)
        if (strstr(done_path[i], file)) at = i;
    SDL_UnlockMutex(done_lock);
    return at;
}

static bool wait_idle(uint32_t timeout_ms) {
    const uint32_t end = SDL_GetTicks() + timeout_ms;
    while (au_gain_scan_pending() > 0) {
        if ((int32_t)(end - SDL_GetTicks()) <= 0) return false;
        SDL_Delay(5);
    }
    return true;
}

static void configure(int threads) {
    const AuGainScanSettings cfg = { .threads = threads, .on_cached = on_cached };
    REQUIRE(au_set_gain_scan(&cfg) == AU_OK);
}

static const char *scan_file(int i) {
    static char names[32][32];
    snprintf(names[i & 31], sizeof(names[0]), "scan_%02d.flac", i);
    return fx(names[i & 31]);
}

/* ---------- tests ---------- */

static void test_request(void) {
    reset_done();
    configure(1);
    const char *paths[3] = { scan_file(1), scan_file(2), scan_file(3) };
    CHECK(au_gain_scan_request(paths, 3, AU_SCAN_PREFETCH) == 3);
    CHECK(wait_idle(10000));
    CHECK(done_count() == 3);
    for (int i = 0; i < 3; i++) {
        AuReplayGain rg;
        CHECK(au_gain_cache_get(paths[i], &rg) && fabs(rg.track_gain_db - 5.0) < 0.1);
    }
    CHECK(done_result[0] == AU_OK && done_result[1] == AU_OK && done_result[2] == AU_OK);
}

static void test_dedup(void) {
    reset_done();
    const char *again[3] = { scan_file(1), scan_file(2), scan_file(3) };
    CHECK(au_gain_scan_request(again, 3, AU_SCAN_PREFETCH) == 0);   // all cached
    const char *dup[4] = { scan_file(4), scan_file(4), scan_file(5), NULL };
    CHECK(au_gain_scan_request(dup, 4, AU_SCAN_PREFETCH) == 2);     // duplicate and NULL skipped
    CHECK(au_gain_scan_request(dup, 3, AU_SCAN_PREFETCH) <= 2);     // queued or being measured: skipped
    CHECK(wait_idle(10000));
    CHECK(done_count() == 2);
    CHECK(au_gain_scan_request(NULL, 3, AU_SCAN_PREFETCH) == 0);
}

static void test_urgent_goes_first(void) {
    reset_done();
    configure(1);
    for (int i = 6; i <= 12; i++) {
        const char *p = scan_file(i);
        au_gain_scan_request(&p, 1, AU_SCAN_PREFETCH);
    }
    const char *last = scan_file(12);
    au_gain_scan_request(&last, 1, AU_SCAN_URGENT);                 // already queued: moved to the front
    CHECK(wait_idle(10000));
    printf("   scan_12 finished at position %d of %d\n", done_index("scan_12"), done_count());
    CHECK(done_count() == 7);
    CHECK(done_index("scan_12") >= 0 && done_index("scan_12") <= 1); // at most the one already running is first
}

// One request's files are shared by the workers (a request used to be one job, measured by one worker)
static void test_request_uses_every_worker(void) {
    reset_done();
    configure(2);
    const char *paths[5] = { scan_file(20), scan_file(21), scan_file(22), scan_file(23), scan_file(24) };
    CHECK(au_gain_scan_request(paths, 5, AU_SCAN_PREFETCH) == 5);
    CHECK(wait_idle(10000));
    CHECK(done_count() == 5);
    int threads = 0;
    SDL_LockMutex(done_lock);
    for (int i = 0; i < done_n; i++) {
        bool seen = false;
        for (int k = 0; k < i && !seen; k++) seen = done_thread[k] == done_thread[i];
        threads += !seen;
    }
    SDL_UnlockMutex(done_lock);
    printf("   5 files of one request measured on %d threads\n", threads);
    CHECK(threads == 2);
    configure(1);
    for (int i = 0; i < 5; i++) au_gain_cache_remove(paths[i]); // the later tests use these files too
}

static void test_cancel(void) {
    reset_done();
    configure(1);
    for (int i = 13; i <= 19; i++) {
        const char *p = scan_file(i);
        au_gain_scan_request(&p, 1, AU_SCAN_PREFETCH);
    }
    au_gain_scan_cancel();
    CHECK(wait_idle(3000));
    CHECK(au_gain_scan_pending() == 0);
    printf("   %d callbacks after cancelling 7 requests\n", done_count());
    CHECK(done_count() <= 1);                                        // only the one already running
    int cached = 0;
    for (int i = 13; i <= 19; i++) cached += au_gain_cache_get(scan_file(i), NULL);
    CHECK(cached <= 1);
}

static void test_album(void) {
    reset_done();
    const char *album[2] = { fx("ld_m23_48k.flac"), fx("ld_m33_48k.flac") };
    CHECK(au_gain_scan_request_album(album, 2, AU_SCAN_PREFETCH) == 2);
    CHECK(wait_idle(10000));
    AuReplayGain a, b;
    CHECK(au_gain_cache_get(album[0], &a) && au_gain_cache_get(album[1], &b));
    CHECK(fabs(a.track_gain_db - 5.0) < 0.1 && fabs(b.track_gain_db - 15.0) < 0.1);
    // Album loudness over both tracks: -25.6 LUFS -> +7.6 dB
    CHECK(!isnan(a.album_gain_db) && fabs(a.album_gain_db - 7.6) < 0.1);
    CHECK(!isnan(b.album_gain_db) && a.album_gain_db == b.album_gain_db);
    CHECK(au_gain_scan_request_album(album, 2, AU_SCAN_PREFETCH) == 0); // album values present: skipped
}

static void test_errors(void) {
    reset_done();
    const char *bad[2] = { fx("does_not_exist.flac"), fx("text.mp3") };
    CHECK(au_gain_scan_request(bad, 2, AU_SCAN_URGENT) == 2);
    CHECK(wait_idle(5000));
    CHECK(done_count() == 2);
    CHECK(done_result[0] == AU_ERR_FILE && done_result[1] == AU_ERR_FILE);
    CHECK(!au_gain_cache_get(bad[0], NULL) && !au_gain_cache_get(bad[1], NULL));

    // They are remembered: asking again queues nothing (playlists used to re-read them on every track change)
    reset_done();
    CHECK(au_gain_scan_request(bad, 2, AU_SCAN_PREFETCH) == 0);
    CHECK(wait_idle(1000));
    CHECK(done_count() == 0);
}

static void write_text(const char *path, const char *text) {
    FILE *f = fopen(path, "wb");
    REQUIRE(f);
    fputs(text, f);
    fclose(f);
}

static void test_changed_failure_is_measured_again(void) {
    char path[1100];
    snprintf(path, sizeof(path), "%s/scan_changing.bin", tc_fixture_dir);
    write_text(path, "not audio yet");
    const char *p[1] = { path };

    reset_done();
    CHECK(au_gain_scan_request(p, 1, AU_SCAN_URGENT) == 1);
    CHECK(wait_idle(5000));
    CHECK(done_count() == 1 && done_result[0] == AU_ERR_FILE);
    CHECK(au_gain_scan_request(p, 1, AU_SCAN_URGENT) == 0); // unchanged: skipped

    // The file changes (here: its size), so it is tried again
    write_text(path, "still not audio, but longer now");
    reset_done();
    CHECK(au_gain_scan_request(p, 1, AU_SCAN_URGENT) == 1);
    CHECK(wait_idle(5000));
    CHECK(done_count() == 1 && done_result[0] == AU_ERR_FILE);

    // au_gain_scan_stop() forgets the failures
    au_gain_scan_stop();
    CHECK(au_gain_scan_request(p, 1, AU_SCAN_URGENT) == 1);
    CHECK(wait_idle(5000));
    remove(path);
}

static void test_configure_and_stop(void) {
    reset_done();
    configure(4);
    const char *paths[3] = { scan_file(20), scan_file(21), scan_file(22) };
    CHECK(au_gain_scan_request(paths, 3, AU_SCAN_PREFETCH) == 3);
    configure(1);                                                    // extra workers leave after their job
    CHECK(wait_idle(10000));
    CHECK(done_count() == 3);

    // Idle workers must also leave when the count is lowered (they used to keep waiting, and configure hung)
    configure(4);
    const char *more[4] = { scan_file(9), scan_file(10), scan_file(11), scan_file(12) };
    au_gain_cache_remove(more[0]); au_gain_cache_remove(more[1]);
    au_gain_cache_remove(more[2]); au_gain_cache_remove(more[3]);
    for (int i = 0; i < 4; i++) au_gain_scan_request(&more[i], 1, AU_SCAN_PREFETCH);
    CHECK(wait_idle(10000));
    tc_sleep_ms(50);                                                 // all four workers are idle now
    const uint32_t t0 = SDL_GetTicks();
    configure(1);
    printf("   lowering 4 idle workers to 1 took %u ms\n", SDL_GetTicks() - t0);
    CHECK(SDL_GetTicks() - t0 < 2000);
    au_gain_scan_stop();
    const AuGainScanSettings bad = { .threads = 99 };
    CHECK(au_set_gain_scan(&bad) == AU_ERR_INVALID_ARGUMENT);
    // Workers start again on the next request
    const char *p = scan_file(23);
    CHECK(au_gain_scan_request(&p, 1, AU_SCAN_PREFETCH) == 1);
    CHECK(wait_idle(10000));
    CHECK(au_gain_cache_get(p, NULL));
}

/* ---------- the player ---------- */

// Settings from inside on_cached (a scan worker): lowering the count there used to join the calling worker itself, and
// au_gain_scan_stop() joined every worker including its caller. Lowering now never waits; stopping from there is refused.
static SDL_atomic_t from_callback_calls;
static Uint32 from_callback_ms;

static void on_cached_reconfigures(const char *path, int result, const AuReplayGain *rg, void *user) {
    on_cached(path, result, rg, user);
    if (SDL_AtomicIncRef(&from_callback_calls) != 0) return;   // the first callback only
    const Uint32 t0 = SDL_GetTicks();
    const AuGainScanSettings one = { .threads = 1, .on_cached = on_cached_reconfigures };
    CHECK(au_set_gain_scan(&one) == AU_OK);
    CHECK(au_gain_scan_stop() == AU_ERR_WRONG_THREAD);          // refused: it would wait for this thread
    from_callback_ms = SDL_GetTicks() - t0;
}

static void test_configure_from_callback(void) {
    reset_done();
    SDL_AtomicSet(&from_callback_calls, 0);
    const AuGainScanSettings four = { .threads = 4, .on_cached = on_cached_reconfigures };
    REQUIRE(au_set_gain_scan(&four) == AU_OK);
    const char *paths[4] = { scan_file(13), scan_file(14), scan_file(15), scan_file(16) };
    for (int i = 0; i < 4; i++) au_gain_cache_remove(paths[i]);
    CHECK(au_gain_scan_request(paths, 4, AU_SCAN_PREFETCH) == 4);
    CHECK(wait_idle(10000));
    printf("   configure + stop from on_cached took %u ms\n", from_callback_ms);
    CHECK(SDL_AtomicGet(&from_callback_calls) >= 1 && from_callback_ms < 1000);
    CHECK(done_count() == 4);
    // Lowered to 1 while the others were measuring; raising again reuses their slots once they have left
    configure(4);
    const char *more[3] = { scan_file(17), scan_file(18), scan_file(19) };
    for (int i = 0; i < 3; i++) au_gain_cache_remove(more[i]);
    CHECK(au_gain_scan_request(more, 3, AU_SCAN_PREFETCH) == 3);
    CHECK(wait_idle(10000));
    CHECK(done_count() == 7);
    au_gain_scan_stop();
}

// An album with a file that can not be measured (cover art in the folder) is done once its other tracks have album
// values: every request used to measure the whole album again
static void test_album_with_unmeasurable_file(void) {
    reset_done();
    configure(2);
    const char *album[3] = { scan_file(5), scan_file(6), fx("not_audio.bin") };
    au_gain_cache_remove(album[0]);
    au_gain_cache_remove(album[1]);
    CHECK(au_gain_scan_request_album(album, 3, AU_SCAN_PREFETCH) >= 2);   // the bad file may be known already
    CHECK(wait_idle(10000));
    AuReplayGain rg;
    CHECK(au_gain_cache_get(album[0], &rg) && !isnan(rg.album_gain_db));
    CHECK(au_gain_scan_request_album(album, 3, AU_SCAN_PREFETCH) == 0);   // nothing left to measure
}

static double gain_when_open(const int32_t handle) {
    double db = -999;
    for (int i = 0; i < 200; i++) {
        if (au_track_gain_db(handle, &db) == AU_OK) break;
        SDL_Delay(5);
    }
    return db;
}

// Asked for again from inside its own on_cached, after its entry was removed: measured again. The job has stored
// its value by then, so it must not count as being measured any more (before 4.1.1 the request was skipped as a
// duplicate, and the value never came back)
static const char *again_path = NULL;   // remove this one and ask for it again, once (guarded by done_lock)
static bool again_album = false;
static int again_queued = -1;           // what that request returned

static void on_cached_again(const char *path, int result, const AuReplayGain *rg, void *user) {
    on_cached(path, result, rg, user);
    SDL_LockMutex(done_lock);
    const bool mine = again_path && !strcmp(path, again_path) && result == AU_OK;
    if (mine) again_path = NULL;
    SDL_UnlockMutex(done_lock);
    if (!mine) return;
    au_gain_cache_remove(path);
    int queued;
    if (again_album) {
        const char *album[2] = { fx("ld_m23_48k.flac"), fx("ld_m33_48k.flac") };
        queued = au_gain_scan_request_album(album, 2, AU_SCAN_PREFETCH);
    }
    else {
        queued = au_gain_scan_request(&path, 1, AU_SCAN_PREFETCH);
    }
    SDL_LockMutex(done_lock);
    again_queued = queued;
    SDL_UnlockMutex(done_lock);
}

static bool wait_done(const int n, const uint32_t timeout_ms) {
    const uint32_t end = SDL_GetTicks() + timeout_ms;
    while (done_count() < n || au_gain_scan_pending() > 0) {
        if ((int32_t)(end - SDL_GetTicks()) <= 0) return false;
        SDL_Delay(5);
    }
    return true;
}

static void test_request_again_from_callback(void) {
    const AuGainScanSettings cfg = { .threads = 1, .on_cached = on_cached_again };
    REQUIRE(au_set_gain_scan(&cfg) == AU_OK);

    // One file
    const char *f = scan_file(20);
    au_gain_cache_remove(f);
    reset_done();
    SDL_LockMutex(done_lock);
    again_path = f;
    again_album = false;
    again_queued = -1;
    SDL_UnlockMutex(done_lock);
    CHECK(au_gain_scan_request(&f, 1, AU_SCAN_PREFETCH) == 1);
    CHECK(wait_done(2, 10000));
    SDL_LockMutex(done_lock);
    const int file_queued = again_queued;
    SDL_UnlockMutex(done_lock);
    printf("   file asked for again from its callback: %d queued, %d callbacks\n", file_queued, done_count());
    CHECK(file_queued == 1);
    CHECK(done_count() == 2);
    CHECK(au_gain_cache_get(f, NULL));

    // An album: its tracks are stored together, then their callbacks come
    const char *album[2] = { fx("ld_m23_48k.flac"), fx("ld_m33_48k.flac") };
    au_gain_cache_remove(album[0]);
    au_gain_cache_remove(album[1]);
    reset_done();
    SDL_LockMutex(done_lock);
    again_path = album[0];
    again_album = true;
    again_queued = -1;
    SDL_UnlockMutex(done_lock);
    CHECK(au_gain_scan_request_album(album, 2, AU_SCAN_PREFETCH) == 2);
    CHECK(wait_done(4, 20000));
    SDL_LockMutex(done_lock);
    const int album_queued = again_queued;
    SDL_UnlockMutex(done_lock);
    printf("   album asked for again from its first callback: %d queued, %d callbacks\n", album_queued, done_count());
    CHECK(album_queued == 2);
    CHECK(done_count() == 4);
    AuReplayGain a;
    CHECK(au_gain_cache_get(album[0], &a) && !isnan(a.album_gain_db));

    configure(1);
}

static void test_player_measures_missing(void) {
    reset_done();
    configure(1);
    REQUIRE(tc_init_player(0) == 0);
    AuReplayGainSettings rg = { .mode = AU_REPLAYGAIN_TRACK, .fallback_gain_db = -6, .measure_missing = true };
    CHECK(au_set_replaygain(&rg) == AU_OK);

    // Untagged and not cached: measured before it starts (well within the default 500 ms)
    const uint32_t t0 = SDL_GetTicks();
    const char *fresh = scan_file(24);
    int32_t h = au_play(fresh, NULL);
    const double first = gain_when_open(h);
    printf("   measured before start: %+.2f dB after %u ms\n", first, SDL_GetTicks() - t0);
    CHECK(fabs(first - 5.0) < 0.1);
    CHECK(au_gain_cache_get(fresh, NULL));

    // No waiting: starts at the fallback gain, the measured value follows
    au_gain_cache_remove(fresh);
    rg.measure_wait_seconds = -1;
    CHECK(au_set_replaygain(&rg) == AU_OK);
    tc_sleep_ms(50);
    h = au_play(fresh, NULL);
    const double start = gain_when_open(h);
    printf("   without waiting: starts at %+.2f dB\n", start);
    CHECK(fabs(start + 6.0) < 0.01 || fabs(start - 5.0) < 0.1); // the scan may still win the race
    double later = -999;
    for (int i = 0; i < 100 && fabs(later - 5.0) > 0.1; i++) {
        tc_sleep_ms(20);
        au_track_gain_db(h, &later);
    }
    CHECK(fabs(later - 5.0) < 0.1);

    // Tagged files are never measured. By this file's own callbacks: the scan above stores its value (which the loop
    // saw) before it calls on_cached, so that callback can still come now (the chaos build's "notify" point)
    reset_done();
    h = au_play(fx("rg_tagged.flac"), NULL);
    CHECK(fabs(gain_when_open(h) + 6.0) < 0.01);
    tc_sleep_ms(200);
    CHECK(done_index("rg_tagged.flac") < 0);
    CHECK(!au_gain_cache_get(fx("rg_tagged.flac"), NULL));

    // measure_missing off: nothing is requested
    rg.measure_missing = false;
    CHECK(au_set_replaygain(&rg) == AU_OK);
    tc_sleep_ms(50);
    h = au_play(fx("rg_untagged.flac"), NULL);
    CHECK(fabs(gain_when_open(h) + 6.0) < 0.01);
    tc_sleep_ms(200);
    CHECK(!au_gain_cache_get(fx("rg_untagged.flac"), NULL));

    const AuReplayGainSettings too_long = { .mode = AU_REPLAYGAIN_TRACK, .measure_wait_seconds = 20 };
    CHECK(au_set_replaygain(&too_long) == AU_ERR_INVALID_ARGUMENT);

    au_stop();
    tc_sleep_ms(200);
    au_shutdown();
}

int main(int argc, char **argv) {
    tc_setup(argc, argv);
    done_lock = SDL_CreateMutex();
    char cache[1100];
    snprintf(cache, sizeof(cache), "%s/test_gain_scan.cache", tc_fixture_dir);
    remove(cache);
    REQUIRE(au_gain_cache_set_file(cache) == AU_OK);

    RUN_TEST(test_request);
    RUN_TEST(test_dedup);
    RUN_TEST(test_urgent_goes_first);
    RUN_TEST(test_request_uses_every_worker);
    RUN_TEST(test_cancel);
    RUN_TEST(test_album);
    RUN_TEST(test_errors);
    RUN_TEST(test_changed_failure_is_measured_again);
    RUN_TEST(test_configure_and_stop);
    RUN_TEST(test_configure_from_callback);
    RUN_TEST(test_album_with_unmeasurable_file);
    RUN_TEST(test_request_again_from_callback);
    RUN_TEST(test_player_measures_missing);

    au_gain_scan_stop();
    reset_done();
    return tc_finish("test_gain_scan");
}
