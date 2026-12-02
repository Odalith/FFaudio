/*
 * Playlists (AuPlaylist) and the play queue (AuPlayQueue): ids and copies, inserting, sorting, the order of what
 * plays (up next, the playlist in order or shuffled, repeat), the history and previous, edits while shuffled, and a
 * queue played through by the player from its events.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "ffaudio_playlist.h"
#include "test_common.h"

static AuPlaylist *make_list(int n) {
    AuPlaylist *pl = au_playlist_create();
    REQUIRE(pl);
    for (int i = 0; i < n; i++) {
        char path[64], title[32];
        snprintf(path, sizeof(path), "/music/%02d.flac", i);
        snprintf(title, sizeof(title), "t%d", i);
        const int64_t id = au_playlist_add(pl, -1, path);
        REQUIRE(id > 0);
        REQUIRE(au_playlist_set_title(pl, id, title) == AU_OK);
    }
    return pl;
}

static int64_t id_at(const AuPlaylist *pl, int i) {
    const AuPlaylistEntry *e = au_playlist_at(pl, i);
    return e ? e->id : 0;
}

static const char *title_of(const AuPlaylistEntry *e) { return e ? e->title : "(none)"; }

//+-----------------------------------------------------+
//| Playlists                                           |
//+-----------------------------------------------------+

static void test_ids_and_copies(void) {
    AuPlaylist *a = make_list(3);
    const int64_t a0 = id_at(a, 0), a1 = id_at(a, 1), a2 = id_at(a, 2);
    CHECK(a0 > 0 && a1 > a0 && a2 > a1);
    CHECK(au_playlist_index_of(a, a1) == 1 && au_playlist_index_of(a, 12345678) == AU_ERR_INVALID_ARGUMENT);
    const AuPlaylistEntry *e = au_playlist_find(a, a2);
    CHECK(e && !strcmp(e->path, "/music/02.flac") && !strcmp(e->title, "t2") && e->duration == -1 &&
          e->start_seconds == 0 && e->length_seconds == 0 && isnan(e->replaygain.track_gain_db) && !strcmp(e->user_key, ""));

    AuPlaylist *b = au_playlist_copy(a);   // same ids
    REQUIRE(b);
    CHECK(au_playlist_count(b) == 3 && id_at(b, 0) == a0 && id_at(b, 2) == a2);
    AuPlaylist *c = au_playlist_create();
    CHECK(au_playlist_add_from(c, -1, a, a1) == a1);              // kept: c does not have it
    CHECK(au_playlist_add_from(c, -1, a, a1) > a2);               // c has it now: a new one
    CHECK(au_playlist_add_from(c, 0, a, 999999999) == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_playlist_add_list(b, -1, b) == 3);                   // a list into itself: new ids
    CHECK(au_playlist_count(b) == 6 && id_at(b, 3) != a0 && !strcmp(au_playlist_at(b, 3)->title, "t0"));

    // Positions: before an index, -1 at the end; out of range refused
    const int64_t x = au_playlist_add(a, 0, "/first.flac"), y = au_playlist_add(a, 2, "/middle.flac");
    CHECK(id_at(a, 0) == x && id_at(a, 2) == y && id_at(a, 4) == a2);
    CHECK(au_playlist_add(a, 6, "/x") == AU_ERR_INVALID_ARGUMENT && au_playlist_add(a, -2, "/x") == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_playlist_add(a, -1, "") == AU_ERR_INVALID_ARGUMENT && au_playlist_add(NULL, -1, "/x") == AU_ERR_INVALID_ARGUMENT);

    // Remove, move, set_order
    CHECK(au_playlist_remove(a, y) == AU_OK && au_playlist_count(a) == 4 && au_playlist_remove(a, y) == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_playlist_move(a, x, 3) == AU_OK && id_at(a, 3) == x && id_at(a, 0) == a0);
    CHECK(au_playlist_move(a, x, 4) == AU_ERR_INVALID_ARGUMENT);
    const int64_t order[4] = { a2, x, a1, a0 }, dup[4] = { a2, a2, a1, a0 }, missing[3] = { a2, x, a1 };
    CHECK(au_playlist_set_order(a, dup, 4) == AU_ERR_INVALID_ARGUMENT && id_at(a, 0) == a0);
    CHECK(au_playlist_set_order(a, missing, 3) == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_playlist_set_order(a, order, 4) == AU_OK && id_at(a, 0) == a2 && id_at(a, 3) == a0);
    CHECK(au_playlist_index_of(a, a1) == 2);

    // Values
    const AuReplayGain rg = { -4.5f, 0.9f, NAN, NAN, false };
    CHECK(au_playlist_set_range(a, a1, 10, 20) == AU_OK && au_playlist_set_replaygain(a, a1, &rg) == AU_OK &&
          au_playlist_set_user_key(a, a1, "row-17") == AU_OK && au_playlist_set_duration(a, a1, 20) == AU_OK);
    e = au_playlist_find(a, a1);
    CHECK(e && e->start_seconds == 10 && e->length_seconds == 20 && e->replaygain.track_gain_db == -4.5f &&
          !strcmp(e->user_key, "row-17") && e->duration == 20 && e->id == a1 && !strcmp(e->title, "t1"));
    CHECK(au_playlist_set_range(a, a1, -1, 0) == AU_ERR_INVALID_ARGUMENT && au_playlist_set_duration(a, a1, -3) == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_playlist_set_title(a, 424242, "x") == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_playlist_set_title(a, a1, NULL) == AU_OK && !strcmp(au_playlist_find(a, a1)->title, ""));
    CHECK(au_playlist_set_replaygain(a, a1, NULL) == AU_OK && isnan(au_playlist_find(a, a1)->replaygain.track_gain_db));

    CHECK(au_playlist_clear(a) == AU_OK && au_playlist_count(a) == 0 && au_playlist_at(a, 0) == NULL);
    au_playlist_free(a);
    au_playlist_free(b);
    au_playlist_free(c);
    au_playlist_free(NULL);
}

static int by_key_length(const AuPlaylistEntry *a, const AuPlaylistEntry *b, void *user) {
    (*(int *)user)++;
    return (int)strlen(a->user_key) - (int)strlen(b->user_key);
}

static void test_sort(void) {
    AuPlaylist *pl = au_playlist_create();
    const char *titles[] = { "Track 10", "track 2", "", "Track 2", "alpha" };
    int64_t ids[5];
    for (int i = 0; i < 5; i++) {
        char path[64];
        snprintf(path, sizeof(path), i == 2 ? "/m/zz Track 3.flac" : "/m/%d.flac", 9 - i);
        ids[i] = au_playlist_add(pl, -1, path);
        au_playlist_set_title(pl, ids[i], titles[i]);
        au_playlist_set_duration(pl, ids[i], i == 4 ? -1 : 100 - i);
        au_playlist_set_user_key(pl, ids[i], i % 2 ? "kk" : "k");
    }
    CHECK(au_playlist_sort(pl, AU_SORT_TITLE, false) == AU_OK);
    // alpha, track 2, Track 2 (equal ignoring case: they keep their order), Track 10, zz Track 3 (the file name)
    CHECK(id_at(pl, 0) == ids[4] && id_at(pl, 1) == ids[1] && id_at(pl, 2) == ids[3] && id_at(pl, 3) == ids[0] &&
          id_at(pl, 4) == ids[2]);
    CHECK(au_playlist_sort(pl, AU_SORT_TITLE, true) == AU_OK && id_at(pl, 0) == ids[2] && id_at(pl, 1) == ids[0] &&
          id_at(pl, 2) == ids[1] && id_at(pl, 3) == ids[3] && id_at(pl, 4) == ids[4]);
    CHECK(au_playlist_sort(pl, AU_SORT_ADDED, false) == AU_OK);
    for (int i = 0; i < 5; i++) CHECK(id_at(pl, i) == ids[i]);
    CHECK(au_playlist_sort(pl, AU_SORT_DURATION, false) == AU_OK && id_at(pl, 0) == ids[4] && id_at(pl, 1) == ids[3]);
    CHECK(au_playlist_sort(pl, AU_SORT_PATH, false) == AU_OK && id_at(pl, 0) == ids[4] && id_at(pl, 4) == ids[2]);
    CHECK(au_playlist_sort(pl, AU_SORT_ADDED, false) == AU_OK);
    int calls = 0;
    CHECK(au_playlist_sort_with(pl, by_key_length, &calls) == AU_OK && calls > 0);
    CHECK(id_at(pl, 0) == ids[0] && id_at(pl, 1) == ids[2] && id_at(pl, 2) == ids[4] && id_at(pl, 3) == ids[1]);
    CHECK(au_playlist_sort(pl, 99, false) == AU_ERR_INVALID_ARGUMENT && au_playlist_sort_with(pl, NULL, NULL) == AU_ERR_INVALID_ARGUMENT);
    au_playlist_free(pl);

    // Many entries: adding, sorting and finding stay quick
    pl = au_playlist_create();
    const Uint32 t0 = SDL_GetTicks();
    for (int i = 0; i < 100000; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/music/song %d.flac", (i * 7919) % 100000);
        au_playlist_add(pl, -1, path);
    }
    CHECK(au_playlist_sort(pl, AU_SORT_TITLE, false) == AU_OK);
    bool found = true;
    for (int i = 0; i < 100000; i += 7) found = found && au_playlist_index_of(pl, id_at(pl, i)) == i;
    const Uint32 took = SDL_GetTicks() - t0;
    printf("   100000 entries added, sorted and found in %u ms\n", took);
    CHECK(found && !strcmp(au_playlist_at(pl, 2)->path, "/music/song 2.flac") && took < 5000);
    au_playlist_free(pl);
}

static void test_import(void) {
    const char *m3u = "#EXTM3U\n#EXTINF:215,First\na.flac\nb.flac\n";
    const AuPlaylistFile *f = au_playlist_parse(m3u, strlen(m3u), "/music/list.m3u", NULL);
    REQUIRE(f);
    CHECK(f->entries[0]->id == 0 && !strcmp(f->entries[0]->user_key, "") && isnan(f->entries[0]->replaygain.album_peak));
    const char *cue = "FILE \"album.flac\" WAVE\n  TRACK 01 AUDIO\n    TITLE \"One\"\n    REM REPLAYGAIN_TRACK_GAIN -3.00 dB\n"
                      "    INDEX 01 00:00:00\n  TRACK 02 AUDIO\n    TITLE \"Two\"\n    INDEX 01 01:00:00\n";
    const AuCueSheet *s = au_cue_parse(cue, strlen(cue), "/music/album.cue", NULL);
    REQUIRE(s);
    AuPlaylist *pl = au_playlist_create();
    CHECK(au_playlist_add_file(pl, -1, f) == 2);
    CHECK(au_playlist_add_cue(pl, 1, s) == 2);   // between the two files
    const AuPlaylistEntry *e0 = au_playlist_at(pl, 0), *e1 = au_playlist_at(pl, 1), *e2 = au_playlist_at(pl, 2);
    CHECK(e0 && !strcmp(e0->title, "First") && e0->duration == 215 && !strcmp(e0->path, "/music/a.flac"));
    CHECK(e1 && !strcmp(e1->title, "One") && e1->start_seconds == 0 && fabs(e1->length_seconds - 60) < 1e-9 &&
          fabs(e1->duration - 60) < 1e-9 && e1->replaygain.track_gain_db == -3.0f);
    CHECK(e2 && !strcmp(e2->title, "Two") && e2->start_seconds == 60 && e2->length_seconds == 0 && e2->duration == -1);
    CHECK(!strcmp(au_playlist_at(pl, 3)->path, "/music/b.flac"));
    au_playlist_file_release(f);
    au_cue_release(s);
    au_playlist_free(pl);
}

//+-----------------------------------------------------+
//| Play queue                                          |
//+-----------------------------------------------------+

static AuPlayQueue *make_queue(const AuPlaylist *pl, int64_t start) {
    AuPlayQueue *q = au_play_queue_create();
    REQUIRE(q);
    au_play_queue_set_shuffle_seed(q, 42);
    REQUIRE(au_play_queue_set_playlist(q, pl, start) == AU_OK);
    return q;
}

static void test_in_order(void) {
    AuPlaylist *pl = make_list(3);
    AuPlayQueue *q = make_queue(pl, 0);
    CHECK(au_play_queue_current(q) == NULL && au_play_queue_order_position(q) == -1);
    CHECK(!strcmp(title_of(au_play_queue_peek_next(q)), "t0"));
    CHECK(au_play_queue_playlist(q) != pl && id_at(au_play_queue_playlist(q), 1) == id_at(pl, 1));   // a copy, same ids
    CHECK(!strcmp(title_of(au_play_queue_next(q)), "t0") && !strcmp(title_of(au_play_queue_next(q)), "t1"));
    CHECK(!strcmp(title_of(au_play_queue_current(q)), "t1") && au_play_queue_order_position(q) == 1);
    CHECK(!strcmp(title_of(au_play_queue_next(q)), "t2"));
    CHECK(au_play_queue_peek_next(q) == NULL && au_play_queue_next(q) == NULL);   // the end: nothing changes
    CHECK(!strcmp(title_of(au_play_queue_current(q)), "t2"));
    CHECK(au_play_queue_set_repeat(q, AU_REPEAT_ALL) == AU_OK && !strcmp(title_of(au_play_queue_peek_next(q)), "t0"));
    CHECK(au_play_queue_set_repeat(q, AU_REPEAT_ONE) == AU_OK && !strcmp(title_of(au_play_queue_peek_next(q)), "t2"));
    CHECK(au_play_queue_next(q) == NULL);   // repeat one: next moves on, and there is nothing after the last
    CHECK(au_play_queue_set_repeat(q, 7) == AU_ERR_INVALID_ARGUMENT);
    au_play_queue_set_repeat(q, AU_REPEAT_OFF);

    // History: most recent first
    CHECK(au_play_queue_history_count(q) == 2 && !strcmp(title_of(au_play_queue_history_at(q, 0)), "t1") &&
          !strcmp(title_of(au_play_queue_history_at(q, 1)), "t0") && au_play_queue_history_at(q, 2) == NULL);

    // A jump within the playlist, a live title
    CHECK(au_play_queue_set_current(q, id_at(pl, 0)) == AU_OK && !strcmp(title_of(au_play_queue_peek_next(q)), "t1"));
    au_playlist_set_title(au_play_queue_playlist(q), id_at(pl, 0), "renamed");
    CHECK(!strcmp(title_of(au_play_queue_current(q)), "renamed"));
    CHECK(au_play_queue_set_current(q, 987654321) == AU_ERR_INVALID_ARGUMENT);
    // Removed while playing: it stays current, the next one stays next
    CHECK(au_playlist_remove(au_play_queue_playlist(q), id_at(pl, 0)) == AU_OK);
    CHECK(!strcmp(title_of(au_play_queue_current(q)), "renamed") && !strcmp(title_of(au_play_queue_peek_next(q)), "t1"));
    au_play_queue_free(q);
    au_playlist_free(pl);
}

static void test_up_next(void) {
    AuPlaylist *pl = make_list(4);
    AuPlayQueue *q = make_queue(pl, id_at(pl, 0));
    CHECK(!strcmp(title_of(au_play_queue_current(q)), "t0"));
    AuPlaylist *up = au_play_queue_up_next(q);
    const int64_t pick = au_playlist_add_from(up, -1, pl, id_at(pl, 3));   // "add to queue" a song of the playlist
    CHECK(pick > 0 && pick != id_at(pl, 3));                               // a new row: a new id
    const int64_t first = au_playlist_add(up, 0, "/other.flac");           // "play next"
    CHECK(id_at(up, 0) == first && id_at(up, 1) == pick);
    CHECK(au_play_queue_peek_next(q)->id == first);
    CHECK(au_play_queue_next(q)->id == first && au_playlist_count(up) == 1);   // it left up next
    CHECK(!strcmp(title_of(au_play_queue_next(q)), "t3") && au_playlist_count(up) == 0);
    CHECK(!strcmp(title_of(au_play_queue_next(q)), "t1"));                   // then the playlist goes on after t0
    au_play_queue_move(q, id_at(pl, 3), 0);                                   // moves in the playlist (not shuffled)
    CHECK(id_at(au_play_queue_playlist(q), 0) == id_at(pl, 3));
    au_playlist_free(up);   // the queue's own list: nothing happens
    CHECK(au_playlist_count(au_play_queue_up_next(q)) == 0);

    // previous: back through what played; a pick goes back to the front of up next
    au_play_queue_free(q);
    q = make_queue(pl, 0);
    up = au_play_queue_up_next(q);
    au_play_queue_next(q);                                  // t0
    au_play_queue_next(q);                                  // t1
    const int64_t u = au_playlist_add(up, 0, "/pick.flac");
    CHECK(au_play_queue_next(q)->id == u);                  // the pick
    CHECK(!strcmp(title_of(au_play_queue_previous(q)), "t1") && id_at(up, 0) == u);
    CHECK(au_play_queue_peek_next(q)->id == u);
    CHECK(!strcmp(title_of(au_play_queue_previous(q)), "t0") && au_play_queue_order_position(q) == 0);
    CHECK(au_play_queue_previous(q) == NULL);               // the history is empty, and t0 is the first

    // Started in the middle: with nothing heard before, back goes through the playlist's order (and on back)
    AuPlayQueue *m = make_queue(pl, id_at(pl, 3));
    CHECK(!strcmp(title_of(au_play_queue_previous(m)), "t2") && !strcmp(title_of(au_play_queue_previous(m)), "t1"));
    CHECK(au_play_queue_history_count(m) == 0 && !strcmp(title_of(au_play_queue_peek_next(m)), "t2"));
    au_play_queue_free(m);
    CHECK(au_play_queue_next(q)->id == u && !strcmp(title_of(au_play_queue_next(q)), "t1"));

    // History size and clearing
    au_play_queue_set_history_size(q, 1);
    CHECK(au_play_queue_history_count(q) == 1);
    CHECK(au_play_queue_clear_history(q) == AU_OK && au_play_queue_history_count(q) == 0);
    au_play_queue_set_history_size(q, 0);
    au_play_queue_next(q);
    CHECK(au_play_queue_history_count(q) == 0);
    au_play_queue_free(q);
    au_playlist_free(pl);
}

static bool is_permutation_of(const AuPlayQueue *q, int n) {
    if (au_play_queue_order_count(q) != n) return false;
    for (int i = 0; i < n; i++)
        for (int j = i + 1; j < n; j++)
            if (au_play_queue_order_at(q, i)->id == au_play_queue_order_at(q, j)->id) return false;
    return true;
}

static void test_shuffle(void) {
    AuPlaylist *pl = make_list(20);
    AuPlayQueue *q = make_queue(pl, 0);
    au_play_queue_next(q);
    au_play_queue_next(q);                                  // t1 plays
    CHECK(au_play_queue_set_shuffle(q, true) == AU_OK && au_play_queue_shuffled(q));
    CHECK(is_permutation_of(q, 20) && !strcmp(title_of(au_play_queue_order_at(q, 0)), "t1") &&
          au_play_queue_order_position(q) == 0);
    bool in_order = true;
    for (int i = 0; i < 20; i++) in_order = in_order && au_play_queue_order_at(q, i)->id == id_at(pl, i);
    CHECK(!in_order);
    // Playing through: every other entry once
    int64_t seen[20] = { 0 };
    int n = 0;
    const AuPlaylistEntry *e;
    while ((e = au_play_queue_next(q))) seen[n++] = e->id;
    CHECK(n == 19);
    for (int i = 0; i < n; i++) for (int j = i + 1; j < n; j++) CHECK(seen[i] != seen[j]);
    // Repeat all: the same order again
    au_play_queue_set_repeat(q, AU_REPEAT_ALL);
    CHECK(au_play_queue_peek_next(q)->id == au_play_queue_order_at(q, 0)->id);
    au_play_queue_set_repeat(q, AU_REPEAT_OFF);
    // Shuffle off: the playlist's own order, from the entry played last
    const int64_t last = au_play_queue_current(q)->id;
    CHECK(au_play_queue_set_shuffle(q, false) == AU_OK && au_play_queue_order_position(q) == au_playlist_index_of(pl, last));

    // Edits while shuffled
    au_play_queue_set_current(q, id_at(pl, 5));
    au_play_queue_set_shuffle(q, true);                     // t5 first
    AuPlaylist *qp = au_play_queue_playlist(q);
    for (int i = 0; i < 3; i++) au_play_queue_next(q);      // position 3
    const int64_t next_before = au_play_queue_peek_next(q)->id;
    const int64_t added = au_playlist_add(qp, 0, "/new.flac");
    const int at = (int)(au_play_queue_order_count(q));
    int added_pos = -1;
    for (int i = 0; i < at; i++) if (au_play_queue_order_at(q, i)->id == added) added_pos = i;
    CHECK(is_permutation_of(q, 21) && added_pos > au_play_queue_order_position(q));   // among the unplayed
    CHECK(au_playlist_index_of(qp, added) == 0);            // and at the index given in the playlist itself
    // Removing the position entry: the next one stays next
    const int64_t pos_id = au_play_queue_order_at(q, au_play_queue_order_position(q))->id;
    const int64_t next_now = au_play_queue_peek_next(q)->id;
    CHECK(au_playlist_remove(qp, pos_id) == AU_OK && au_play_queue_peek_next(q)->id == next_now);
    CHECK(is_permutation_of(q, 20));
    (void)next_before;
    // Sorting the playlist keeps the shuffled order
    const int64_t o0 = au_play_queue_order_at(q, 0)->id, o9 = au_play_queue_order_at(q, 9)->id;
    au_playlist_sort(qp, AU_SORT_TITLE, true);
    CHECK(au_play_queue_order_at(q, 0)->id == o0 && au_play_queue_order_at(q, 9)->id == o9);
    // Moving in the play order (only there)
    const int64_t moved = au_play_queue_order_at(q, 15)->id;
    const int idx_before = au_playlist_index_of(qp, moved);
    CHECK(au_play_queue_move(q, moved, 18) == AU_OK && au_play_queue_order_at(q, 18)->id == moved &&
          au_playlist_index_of(qp, moved) == idx_before);
    // Keep this order: it becomes the playlist's own, shuffle off
    int64_t kept[20];
    for (int i = 0; i < 20; i++) kept[i] = au_play_queue_order_at(q, i)->id;
    CHECK(au_play_queue_keep_order(q) == AU_OK && !au_play_queue_shuffled(q));
    for (int i = 0; i < 20; i++) CHECK(id_at(qp, i) == kept[i]);
    // Restore a saved order
    int64_t rev[20];
    for (int i = 0; i < 20; i++) rev[i] = kept[19 - i];
    CHECK(au_play_queue_set_order(q, rev, 19) == AU_ERR_INVALID_ARGUMENT);
    CHECK(au_play_queue_set_order(q, rev, 20) == AU_OK && au_play_queue_shuffled(q) &&
          au_play_queue_order_at(q, 0)->id == kept[19]);
    au_play_queue_free(q);

    // The same seed, the same shuffle
    AuPlayQueue *a = make_queue(pl, 0), *b = make_queue(pl, 0);
    au_play_queue_set_shuffle(a, true);
    au_play_queue_set_shuffle(b, true);
    bool same = true;
    for (int i = 0; i < 20; i++) same = same && au_play_queue_order_at(a, i)->id == au_play_queue_order_at(b, i)->id;
    CHECK(same);
    au_play_queue_free(a);
    au_play_queue_free(b);
    au_playlist_free(pl);
}

static void test_new_playlist(void) {
    AuPlaylist *one = make_list(3), *two = make_list(5);
    AuPlayQueue *q = make_queue(one, id_at(one, 0));
    au_play_queue_next(q);
    au_playlist_add(au_play_queue_up_next(q), -1, "/pick.flac");
    au_play_queue_set_shuffle(q, true);
    // A row of another playlist picked: it plays first, shuffled with it first; up next and the history stay
    CHECK(au_play_queue_set_playlist(q, two, id_at(two, 3)) == AU_OK);
    CHECK(au_play_queue_current(q)->id == id_at(two, 3) && au_play_queue_order_at(q, 0)->id == id_at(two, 3));
    CHECK(au_playlist_count(au_play_queue_up_next(q)) == 1 && au_play_queue_history_count(q) == 2);
    CHECK(au_play_queue_set_playlist(q, two, 4242424242) == AU_ERR_INVALID_ARGUMENT);
    // Without a start entry the current one stays, and the playlist starts from its first
    au_play_queue_set_shuffle(q, false);
    au_playlist_clear(au_play_queue_up_next(q));
    CHECK(au_play_queue_set_playlist(q, one, 0) == AU_OK && au_play_queue_current(q)->id == id_at(two, 3));
    CHECK(au_play_queue_peek_next(q)->id == id_at(one, 0));
    // The option clears up next and the history
    au_playlist_add(au_play_queue_up_next(q), -1, "/pick.flac");
    CHECK(au_play_queue_set_clear_on_new_playlist(q, true) == AU_OK);
    CHECK(au_play_queue_set_playlist(q, two, 0) == AU_OK && au_play_queue_history_count(q) == 0 &&
          au_playlist_count(au_play_queue_up_next(q)) == 0);
    au_play_queue_free(q);
    au_play_queue_free(NULL);
    au_playlist_free(one);
    au_playlist_free(two);
}

//+-----------------------------------------------------+
//| Played by the player                                |
//+-----------------------------------------------------+

static SDL_mutex *pq_lock;
static AuPlayQueue *pq;
static int32_t pq_queued_handle;
static int64_t pq_queued_id;
static int64_t pq_started[16];
static int pq_n_started, pq_ended;

static void queue_next_locked(void) {
    const AuPlaylistEntry *e = au_play_queue_peek_next(pq);
    if (!e || e->id == pq_queued_id) return;
    AuPlayOptions *o = au_play_options_create();
    au_play_options_set_range(o, e->start_seconds, e->length_seconds);
    au_play_options_set_replaygain(o, &e->replaygain);
    pq_queued_handle = au_queue(e->path, o);
    pq_queued_id = e->id;
    au_play_options_free(o);
}

static void pq_event(const AuEvent *ev, void *user) {
    (void)user;
    SDL_LockMutex(pq_lock);
    if (ev->type == AU_EVENT_PREPARE_NEXT) queue_next_locked();
    else if (ev->type == AU_EVENT_TRACK_STARTED && ev->handle == pq_queued_handle) {
        au_play_queue_set_current(pq, pq_queued_id);
        if (pq_n_started < 16) pq_started[pq_n_started++] = pq_queued_id;
        pq_queued_id = 0;
        queue_next_locked();   // the next one right away (the prepare-next lead is longer than these tracks)
    }
    else if (ev->type == AU_EVENT_TRACK_ENDED) pq_ended++;
    SDL_UnlockMutex(pq_lock);
}

static void test_played_by_the_player(void) {
    pq_lock = SDL_CreateMutex();
    REQUIRE(au_init("test_play_queue", pq_event, NULL) == AU_OK);
    AuPlaylist *pl = au_playlist_create();
    const char *files[] = { "s44_stereo.flac", "join_a.flac", "s48_stereo.mp3", "join_b.flac" };
    for (int i = 0; i < 4; i++) au_playlist_add(pl, -1, fx(files[i]));
    au_playlist_set_range(pl, id_at(pl, 1), 0.25, 0.5);
    SDL_LockMutex(pq_lock);
    pq = make_queue(pl, 0);
    const int64_t pick = au_playlist_add(au_play_queue_up_next(pq), -1, fx("s44_mono.wav"));
    const AuPlaylistEntry *first = au_play_queue_peek_next(pq);
    pq_queued_id = first->id;
    pq_queued_handle = au_play(first->path, NULL);
    SDL_UnlockMutex(pq_lock);

    const Uint32 t0 = SDL_GetTicks();
    while (SDL_GetTicks() - t0 < 20000) {
        SDL_LockMutex(pq_lock);
        const bool done = pq_ended >= 5;
        SDL_UnlockMutex(pq_lock);
        if (done) break;
        SDL_Delay(50);
    }
    SDL_LockMutex(pq_lock);
    printf("   %d started, %d ended in %u ms\n", pq_n_started, pq_ended, SDL_GetTicks() - t0);
    CHECK(pq_n_started == 5 && pq_ended == 5);
    // Up next first, then the playlist in order
    CHECK(pq_started[0] == pick);
    for (int i = 0; i < 4; i++) CHECK(pq_started[i + 1] == id_at(pl, i));
    CHECK(au_play_queue_history_count(pq) == 4 && au_play_queue_peek_next(pq) == NULL);
    au_play_queue_free(pq);
    pq = NULL;
    SDL_UnlockMutex(pq_lock);
    au_shutdown();
    au_playlist_free(pl);
    SDL_DestroyMutex(pq_lock);
}

int main(int argc, char **argv) {
    tc_setup(argc, argv);
    RUN_TEST(test_ids_and_copies);
    RUN_TEST(test_sort);
    RUN_TEST(test_import);
    RUN_TEST(test_in_order);
    RUN_TEST(test_up_next);
    RUN_TEST(test_shuffle);
    RUN_TEST(test_new_playlist);
    RUN_TEST(test_played_by_the_player);
    return tc_finish("test_play_queue");
}
