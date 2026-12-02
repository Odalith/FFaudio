/*
 * Regression tests for races between ffaudio's threads (docs/threading.md, "History of races found"). Built only with
 * -DFFAUDIO_CHAOS=ON: each case runs as its own CTest with FFAUDIO_CHAOS_AT forcing a delay at the chaos point that
 * opens the race's window, so the order that once went wrong happens every time.
 *
 *   test_races <fixture-dir> <case>
 */
#include "test_common.h"
#include "http_server.h"

// The worker must not publish a track's details before the track is registered for au_track_info(): a delay
// between starting the worker and registering the track made AU_EVENT_TRACK_OPENED come with nothing to read
// (FFAUDIO_CHAOS_AT=create_track: worker started=…)
static void race_registration(void) {
    for (int i = 0; i < 3; i++) {
        tc_reset_events();
        const int32_t h = au_play(fx("s44_stereo.flac"), NULL);
        REQUIRE(h > 0);
        CHECK(TC_WAIT_FIELD(opened, 1, 3000));
        const TcEvents e = tc_snapshot();
        CHECK(e.opened_with_info == e.opened);
        double db = 0;
        const int gain = au_track_gain_db(h, &db);
        CHECK(gain == AU_OK || tc_snapshot().eof > 0); // a short file may have ended meanwhile
        au_stop();
        CHECK(TC_WAIT_FIELD(eof, 1, 3000));
    }
}

// AU_EVENT_TRACK_OPENED comes before the track's AU_EVENT_TRACK_STARTED also when the control thread wakes late
// (FFAUDIO_CHAOS_AT=control_thread woke=…): it handles the mixer's events before the messages it took with them, so
// MIX_EV_TRACK_STARTED overtook MSG_TRACK_OPENED. Found on GitHub's macOS runners (the C# bindings' test).
static void race_opened_before_started(void) {
    for (int i = 0; i < 3; i++) {
        tc_reset_events();
        REQUIRE(au_play(fx("s44_stereo.flac"), NULL) > 0);
        CHECK(TC_WAIT_FIELD(started, 1, 8000));
        const TcEvents e = tc_snapshot();
        CHECK(e.opened == 1);
        CHECK(e.started_unopened == 0);
        au_stop();
        CHECK(TC_WAIT_FIELD(eof, 1, 5000));
    }
}

// A broken file as the only track must give AU_EVENT_PREPARE_NEXT whichever of its two ends reaches the control
// thread first: the mixer's (FFAUDIO_CHAOS_AT=eos stored, failure not posted=…, the failure message is late) or the
// failure message (FFAUDIO_CHAOS_AT=mixer_render=…, the callback notices the end late)
static void race_failed_track(void) {
    for (int i = 0; i < 3; i++) {
        tc_reset_events();
        au_play(fx("not_audio.bin"), NULL);
        CHECK(TC_WAIT_FIELD(eof, 1, 5000));
        CHECK(TC_WAIT_FIELD(prepare_next, 1, 2000));
        CHECK(tc_snapshot().eof_error == 1);
    }
}

// au_pause(true) right after an au_queue() that starts a track (and unpauses) must stick, also when the control
// thread handles the queue late (FFAUDIO_CHAOS_AT=cmd_set_next=…): its own unpause must not undo the newer pause
static void race_pause_after_queue(void) {
    au_pause(true);
    tc_sleep_ms(100);
    const int32_t h = au_queue(fx("long_6s.flac"), NULL);
    REQUIRE(h > 0);
    au_pause(true);
    tc_sleep_ms(500);
    CHECK(tc_status().paused);
    const double p1 = tc_status().position;
    tc_sleep_ms(400);
    CHECK(tc_status().position == p1); // really paused, not only reported so
    au_pause(false);
    au_stop();
    CHECK(TC_WAIT_FIELD(eof, 1, 3000));
}

// A track queued right after au_play() is the next one, also when the control thread handles the play late and the
// played file is open before the queue is handled (FFAUDIO_CHAOS_AT=au_queue=…|ensure_device=…: the device open overlaps the
// file open since 4.0). No AU_EVENT_PREPARE_NEXT may ask for a successor of the played track meanwhile: an
// application that queues on it would replace the track it queued already.
static void race_play_then_queue(void) {
    const int32_t a = au_play(fx("join_a.flac"), NULL);
    const int32_t b = au_queue(fx("join_b.flac"), NULL);
    REQUIRE(a > 0 && b > 0);
    CHECK(TC_WAIT_FIELD(eof, 2, 8000));
    const TcEvents e = tc_snapshot();
    CHECK(e.started == 2 && e.eof_error == 0);
    CHECK(e.prepare_next == 1 && e.last_prepare_handle == b); // only for b, the last one
}

// A stream stopped right after it opened, before its decoder started its packet queue (FFAUDIO_CHAOS_AT=track_thread:
// opened, queue not started=…): starting the queue undid the stop's abort, the reader left at once, and the decoder
// waited for packets forever, so au_shutdown() waited for it forever. Found by test_render under ThreadSanitizer.
static void race_stop_during_open(void) {
    TsServer srv;
    REQUIRE(ts_start(&srv, tc_fixture_dir));
    char url[256];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/files/long_6s.flac", srv.port);
    for (int i = 0; i < 2; i++) {
        tc_reset_events();
        REQUIRE(au_play(url, NULL) > 0);
        CHECK(TC_WAIT_FIELD(opened, 1, 10000));
        au_stop();                                // while the worker waits at the forced point
        CHECK(TC_WAIT_FIELD(eof, 1, 5000));
    }
    au_shutdown();                                // hangs without the fix: CTest's timeout fails the test
    REQUIRE(tc_init_player(0) == 0);              // main() shuts down a player
    ts_stop(&srv);
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <fixture-dir> registration|failed_track|pause_after_queue|play_then_queue\n", argv[0]);
        return 2;
    }
    tc_setup(argc, argv);
    REQUIRE(tc_init_player(0) == 0);
    const char *which = argv[2];
    if (!strcmp(which, "registration")) RUN_TEST(race_registration);
    else if (!strcmp(which, "failed_track")) RUN_TEST(race_failed_track);
    else if (!strcmp(which, "pause_after_queue")) RUN_TEST(race_pause_after_queue);
    else if (!strcmp(which, "play_then_queue")) RUN_TEST(race_play_then_queue);
    else if (!strcmp(which, "opened_before_started")) RUN_TEST(race_opened_before_started);
    else if (!strcmp(which, "stop_during_open")) RUN_TEST(race_stop_during_open);
    else { fprintf(stderr, "unknown case '%s'\n", which); return 2; }
    au_shutdown();
    return tc_finish(which);
}
