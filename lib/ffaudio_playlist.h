/*
* Copyright (c) 2025 Odalith
 *
 * ffaudio is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * ffaudio is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFaudio; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

/*
 * Playlist files: .m3u, .m3u8 and .pls, local or from a URL (an internet radio station's .pls, say). They are only
 * read: what to play, and when, stays with the application.
 *
 *   int err;
 *   const AuPlaylistFile *pl = au_playlist_read("/music/road trip.m3u8", &err);
 *   if (pl && pl->count > 0) au_play(pl->entries[0].path, NULL);   // the rest with au_queue() on AU_EVENT_PREPARE_NEXT
 *   ...
 *   au_playlist_file_release(pl);
 *
 * Works without au_init() and from any thread. URLs are read with the network settings of au_set_network() and the
 * same protocol restrictions as streams.
 */

#ifndef FFAUDIO_PLAYLIST_H
#define FFAUDIO_PLAYLIST_H

#include <stddef.h>
#include <stdint.h>
#include "ffaudio.h"

#ifdef __cplusplus
extern "C" {
#endif

    // One entry of a playlist file, or of an AuPlaylist / AuPlayQueue (since 4.2). Reached through a pointer, so it may
    // gain fields at the end.
    typedef struct AuPlaylistEntry {
        // A URL, or a local path: relative entries are resolved against the playlist's folder, file:// URIs become
        // paths. Ready for au_play() / au_queue().
        const char *path;
        const char *title;           // from #EXTINF or TitleN; "" when the playlist has none
        double duration;             // seconds from #EXTINF or LengthN; -1 when unknown
        // Since 4.2 (an AuPlaylistFile's entries have 0, 0, 0, no values, ""):
        int64_t id;                  // the entry's id in an AuPlaylist (> 0, see there)
        double start_seconds;        // the range to play, as au_play_options_set_range(); 0, 0 = the whole file
        double length_seconds;
        AuReplayGain replaygain;     // for au_play_options_set_replaygain(); NaN where unknown (all NaN = none)
        const char *user_key;        // the application's own key for the entry; "" when not set
    } AuPlaylistEntry;

    // One immutable block: every pointer in it stays valid until au_playlist_file_release()
    typedef struct AuPlaylistFile {
        int count;
        const AuPlaylistEntry *const *entries;   // count pointers (an array of structs before 4.0)
    } AuPlaylistFile;

    // Read a playlist file or URL. The format comes from the content ("[playlist]" = PLS, otherwise M3U); text that is
    // not UTF-8 is read as Windows-1252 (Latin-1 with quotes and dashes). An HLS playlist (.m3u8 with #EXT-X- lines) is a stream, not a list of tracks: it
    // gives one entry, itself. A playlist from a URL may only list URLs: local paths in it are left out, as streams may
    // not reach local files either. NULL on error: *out_error (may be NULL) is AU_ERR_FILE (can not be read, or not text),
    // AU_ERR_UNSUPPORTED (a cue sheet: since 3.2, read those with au_cue_read()), AU_ERR_INVALID_ARGUMENT or
    // AU_ERR_NO_MEMORY. A playlist with no entries is not an error (count 0).
    FFAUDIO_API const AuPlaylistFile *au_playlist_read(const char *path_or_url, int *out_error);

    // The same for playlist text already in memory. `base` is where it came from (its path or URL), for relative
    // entries; NULL keeps them as written (and makes an HLS playlist AU_ERR_UNSUPPORTED, as it has no address).
    FFAUDIO_API const AuPlaylistFile *au_playlist_parse(const char *text, size_t length, const char *base,
                                                        int *out_error);

    // Done with it (NULL is fine)
    FFAUDIO_API void au_playlist_file_release(const AuPlaylistFile *playlist);

    //+-----------------------------------------------------+
    //| Cue sheets and chapters                             |
    //+-----------------------------------------------------+
    // Several tracks in one file: a .cue sheet next to an album image, a cue sheet embedded in the file (the CUESHEET
    // tag of FLAC/WavPack/APE, or a FLAC CUESHEET block), or the file's chapters (M4B/M4A audiobooks, Matroska, MP3
    // ID3 CHAP frames). Each track is a range of a file, played with au_play_options_set_range(): consecutive
    // tracks of one file join exactly, with nothing missing or doubled.
    //
    //   const AuCueSheet *cue = au_cue_read("/music/album.cue", NULL);   // or the audio file itself
    //   AuPlayOptions *o = au_play_options_create();                     // one object for every track
    //   const AuCueTrack *t = cue->tracks[0];
    //   au_play_options_set_range(o, t->start_seconds, t->length_seconds);
    //   au_play_options_set_replaygain(o, &t->replaygain);
    //   au_play(t->path, o);                       // the next ones with au_queue() on AU_EVENT_PREPARE_NEXT
    //   au_play_options_free(o);                   // au_play() took a copy
    //   au_cue_release(cue);                       // after the last use of its strings
    // Since 3.2.

    // One track. Reached through a pointer (AuCueSheet.tracks), so it may gain fields at the end.
    typedef struct AuCueTrack {
        int number;                  // TRACK nn of the sheet, or the chapter's number (from 1)
        const char *path;            // the audio file it is in (resolved like playlist entries)
        double start_seconds;        // where it starts in that file: INDEX 01, or the chapter's start
        // How long: up to the next track of the same file (a pregap, INDEX 00, plays at the end of the track before);
        // 0 = to the end of the file. As au_play_options_set_range().
        double length_seconds;
        const char *title, *performer, *songwriter, *isrc;   // "" when not given; performer falls back to the sheet's
        AuReplayGain replaygain;     // REM REPLAYGAIN_* lines of the sheet (NaN where missing), for au_play_options_set_replaygain()
    } AuCueTrack;

    // Library-allocated: may gain fields at the end
    typedef struct AuCueSheet {
        int count;
        const AuCueTrack *const *tracks;
        const char *title, *performer, *genre, *date;          // "" when not given
    } AuCueSheet;

    // Read the tracks of a .cue file (by its name, local or a URL), or of an audio file: its embedded cue sheet if it
    // has one, otherwise its chapters. Only tracks of type AUDIO are listed; PREGAP / POSTGAP (silence to generate)
    // are ignored. A FILE that does not exist is also looked for with the other common audio extensions in the same
    // folder (a sheet written for a .wav, then encoded to .flac). NULL on error: *out_error (may be NULL) is
    // AU_ERR_FILE (can not be read, or not a cue sheet or audio file), AU_ERR_NOTHING_TO_DO (an audio file with
    // neither), AU_ERR_INVALID_ARGUMENT or AU_ERR_NO_MEMORY. Works without au_init() and from any thread.
    FFAUDIO_API const AuCueSheet *au_cue_read(const char *path_or_url, int *out_error);

    // The same for cue sheet text in memory; `base` is where it came from, for the FILE names (NULL keeps them).
    FFAUDIO_API const AuCueSheet *au_cue_parse(const char *text, size_t length, const char *base, int *out_error);

    // Done with it (NULL is fine)
    FFAUDIO_API void au_cue_release(const AuCueSheet *sheet);

    //+-----------------------------------------------------+
    //| Playlists                                           |
    //+-----------------------------------------------------+
    // A list of entries to keep in order: the application's playlists, and what AuPlayQueue plays from. Only a list:
    // it never opens files (durations and titles are what the application or a playlist file says), and playing
    // stays with au_play() / au_queue() (see AuPlayQueue below for what to play next).
    //
    //   AuPlaylist *pl = au_playlist_create();
    //   int64_t id = au_playlist_add(pl, -1, "/music/a.flac");      // at the end; the id names it from now on
    //   au_playlist_set_title(pl, id, "Song A");
    //   au_playlist_add_file(pl, -1, au_playlist_read(...));          // or a whole playlist file or cue sheet
    //   au_playlist_sort(pl, AU_SORT_TITLE, false);
    //   for (int i = 0; i < au_playlist_count(pl); i++) show(au_playlist_at(pl, i));
    //   au_playlist_free(pl);
    //
    // Ids: every entry added from a path, a playlist file or a cue sheet gets a new id (> 0), never used before in
    // the process. Copies keep them (au_playlist_copy(), au_playlist_add_from(), au_playlist_add_list(), and the copy
    // an AuPlayQueue plays from) unless the list already has that id, so a copied entry can be found in the list it
    // came from by its id. Entry pointers stay valid until the list is next changed or freed.
    // A playlist is used by one thread at a time. Functions taking an id return AU_ERR_INVALID_ARGUMENT for one the
    // list does not have. Since 4.2.

    typedef struct AuPlaylist AuPlaylist;

    // A new, empty playlist; NULL without memory
    FFAUDIO_API AuPlaylist *au_playlist_create(void);
    // A copy with the same ids; NULL without memory
    FFAUDIO_API AuPlaylist *au_playlist_copy(const AuPlaylist *playlist);
    // NULL is fine; the lists of an AuPlayQueue are freed with it (this does nothing for them)
    FFAUDIO_API void au_playlist_free(AuPlaylist *playlist);

    // Adding: index 0..count puts the new entries before that entry, -1 at the end.
    // A path (a URL or a local path) as a new entry: its id (> 0), or a negative AU_RESULT
    FFAUDIO_API int64_t au_playlist_add(AuPlaylist *playlist, int index, const char *path);
    // A copy of the entry `id` of `source` (which may be this playlist): the id it got, or a negative AU_RESULT
    FFAUDIO_API int64_t au_playlist_add_from(AuPlaylist *playlist, int index, const AuPlaylist *source, int64_t id);
    // Copies of all entries of `source`, in order. These three return how many were added, or a negative AU_RESULT.
    FFAUDIO_API int au_playlist_add_list(AuPlaylist *playlist, int index, const AuPlaylist *source);
    // The entries of a playlist file (path, title, duration)
    FFAUDIO_API int au_playlist_add_file(AuPlaylist *playlist, int index, const AuPlaylistFile *file);
    // The tracks of a cue sheet: path, title, duration, range and ReplayGain values
    FFAUDIO_API int au_playlist_add_cue(AuPlaylist *playlist, int index, const AuCueSheet *sheet);

    FFAUDIO_API int au_playlist_remove(AuPlaylist *playlist, int64_t id);
    FFAUDIO_API int au_playlist_clear(AuPlaylist *playlist);
    // Move an entry to `index`, the place it has afterwards (0..count-1)
    FFAUDIO_API int au_playlist_move(AuPlaylist *playlist, int64_t id, int index);
    // Put the entries in this order: `ids` is every id of the playlist once (for sorting in the application's own
    // language or by its own data; AU_ERR_INVALID_ARGUMENT otherwise, and nothing changes)
    FFAUDIO_API int au_playlist_set_order(AuPlaylist *playlist, const int64_t *ids, int count);

    // An entry's values (strings copied; NULL = "")
    FFAUDIO_API int au_playlist_set_title(AuPlaylist *playlist, int64_t id, const char *title);
    FFAUDIO_API int au_playlist_set_duration(AuPlaylist *playlist, int64_t id, double seconds);   // -1 = unknown
    FFAUDIO_API int au_playlist_set_range(AuPlaylist *playlist, int64_t id, double start_seconds, double length_seconds);
    FFAUDIO_API int au_playlist_set_replaygain(AuPlaylist *playlist, int64_t id, const AuReplayGain *replaygain); // NULL = none
    FFAUDIO_API int au_playlist_set_user_key(AuPlaylist *playlist, int64_t id, const char *key);

    FFAUDIO_API int au_playlist_count(const AuPlaylist *playlist);
    // The entry at an index (NULL out of range), or with an id (NULL when the playlist has none such)
    FFAUDIO_API const AuPlaylistEntry *au_playlist_at(const AuPlaylist *playlist, int index);
    FFAUDIO_API const AuPlaylistEntry *au_playlist_find(const AuPlaylist *playlist, int64_t id);
    // The index of an entry, or AU_ERR_INVALID_ARGUMENT
    FFAUDIO_API int au_playlist_index_of(const AuPlaylist *playlist, int64_t id);

    // Sorting is stable, so sorts combine (by album, then by disc: tracks stay in order within each disc)
    typedef enum AU_SORT {
        AU_SORT_ADDED = 0,           // the order the entries were first added (undoes a sort)
        AU_SORT_TITLE,               // the title, or the file name when there is none
        AU_SORT_PATH,
        AU_SORT_DURATION,            // unknown durations first
        AU_SORT_USER_KEY,
    } AU_SORT;
    // Text is compared ignoring ASCII case, with numbers by value ("Track 2" before "Track 10"); not by locale (use
    // au_playlist_sort_with() or au_playlist_set_order() for that).
    FFAUDIO_API int au_playlist_sort(AuPlaylist *playlist, AU_SORT key, bool descending);
    // < 0: a comes first, > 0: b comes first, 0: they keep their order
    typedef int (*AuPlaylistCompareFn)(const AuPlaylistEntry *a, const AuPlaylistEntry *b, void *user);
    FFAUDIO_API int au_playlist_sort_with(AuPlaylist *playlist, AuPlaylistCompareFn compare, void *user);

    //+-----------------------------------------------------+
    //| Play queue                                          |
    //+-----------------------------------------------------+
    // What plays, and what comes next:
    //
    //   history  <-  current  ->  up next  ->  the queue's playlist (in its order, or shuffled)
    //
    // - The queue's playlist is a copy of an AuPlaylist (au_play_queue_set_playlist()), with the same ids, so its rows
    //   can be found in the application's playlist. Edit it like any playlist (au_play_queue_playlist()): entries
    //   added while shuffled get a random place among those not played yet; removing one takes it out of the queue;
    //   moving or sorting changes the playlist's own order, while the shuffled order stays until shuffle is off.
    // - Up next holds explicit picks ("play next" at index 0, "add to queue" at the end). It plays before the rest of
    //   the playlist, is never shuffled, and every entry leaves it when it starts. Entries added there always get new
    //   ids (a pick is a new row, even of a song that is in the playlist).
    // - The history is what played, most recent first; au_play_queue_previous() goes back through it.
    //
    // The queue only keeps the order: playing stays with the application, which tells it what started.
    //
    //   on AU_EVENT_PREPARE_NEXT (and after changing the queue):
    //       const AuPlaylistEntry *e = au_play_queue_peek_next(q);   // NULL: nothing more
    //       au_play_options_set_range(o, e->start_seconds, e->length_seconds);
    //       au_play_options_set_replaygain(o, &e->replaygain);
    //       queued_handle = au_queue(e->path, o); queued_id = e->id;
    //   on AU_EVENT_TRACK_STARTED for queued_handle:   au_play_queue_set_current(q, queued_id);
    //   skip:                                          au_skip()   (the queued entry starts)
    //   previous:   e = au_play_queue_previous(q); au_play(e->path, o)   (and so for au_play_queue_next())
    //   a row of the queue view picked:   au_play_queue_set_current(q, id), then au_play() it
    //   a row of the application's playlist picked:   au_play_queue_set_playlist(q, playlist, id), then au_play() it
    //
    // A queue and its lists are used by one thread at a time. Entry pointers stay valid until the queue or one of its
    // lists is next changed. Since 4.2.

    typedef struct AuPlayQueue AuPlayQueue;

    typedef enum AU_REPEAT {
        AU_REPEAT_OFF = 0,
        AU_REPEAT_ALL,               // the playlist again from its start (a shuffled one in the same order)
        AU_REPEAT_ONE,               // the current entry again (au_play_queue_next() still moves on)
    } AU_REPEAT;

    // A new, empty queue; NULL without memory
    FFAUDIO_API AuPlayQueue *au_play_queue_create(void);
    // NULL is fine; frees its lists too
    FFAUDIO_API void au_play_queue_free(AuPlayQueue *queue);

    // Play from a copy of `playlist` (same ids), replacing the queue's playlist, shuffled when shuffle is on.
    // start_id (an id of it) becomes the current entry and plays first; 0 = the current entry stays and the
    // playlist's first entry comes next. Up next and the history stay, unless au_play_queue_set_clear_on_new_playlist().
    FFAUDIO_API int au_play_queue_set_playlist(AuPlayQueue *queue, const AuPlaylist *playlist, int64_t start_id);
    // The queue's own lists, edited with the au_playlist_*() functions (not freed by the application)
    FFAUDIO_API AuPlaylist *au_play_queue_playlist(AuPlayQueue *queue);
    FFAUDIO_API AuPlaylist *au_play_queue_up_next(AuPlayQueue *queue);

    // Shuffle on: the playlist plays in a random order, from the entry played last on; off: in its own order, from
    // that entry on
    FFAUDIO_API int au_play_queue_set_shuffle(AuPlayQueue *queue, bool on);
    FFAUDIO_API bool au_play_queue_shuffled(const AuPlayQueue *queue);
    FFAUDIO_API int au_play_queue_set_repeat(AuPlayQueue *queue, AU_REPEAT mode);
    // Entries the history keeps (default 100, 0 = none)
    FFAUDIO_API int au_play_queue_set_history_size(AuPlayQueue *queue, int entries);
    // A new playlist (au_play_queue_set_playlist()) also empties up next and the history. Default off: they stay.
    FFAUDIO_API int au_play_queue_set_clear_on_new_playlist(AuPlayQueue *queue, bool clear);
    // Shuffles from now on are made from this seed (the same seed, the same orders), e.g. for tests; default random
    FFAUDIO_API int au_play_queue_set_shuffle_seed(AuPlayQueue *queue, uint64_t seed);

    // The current entry (the playlist's own while it is still in it); NULL when there is none
    FFAUDIO_API const AuPlaylistEntry *au_play_queue_current(const AuPlayQueue *queue);
    // What plays after it: the current entry again with AU_REPEAT_ONE, else up next's first entry, else the next one
    // of the playlist (with AU_REPEAT_ALL its first again after the last); NULL when nothing does
    FFAUDIO_API const AuPlaylistEntry *au_play_queue_peek_next(const AuPlayQueue *queue);
    // This entry (of up next or the playlist) is playing now: an entry of up next leaves it, one of the playlist
    // becomes the position there; the current entry goes to the history
    FFAUDIO_API int au_play_queue_set_current(AuPlayQueue *queue, int64_t id);
    // Skip: what au_play_queue_peek_next() says (but past the current one with AU_REPEAT_ONE) becomes current, and is
    // returned; NULL at the end (nothing changes)
    FFAUDIO_API const AuPlaylistEntry *au_play_queue_next(AuPlayQueue *queue);
    // Back: the most recent entry of the history becomes current, and is returned; the current one goes back where
    // it was (the front of up next, or the playlist comes to it next). With an empty history (nothing played before
    // the current entry) the playlist entry before it in play order; NULL at the start.
    FFAUDIO_API const AuPlaylistEntry *au_play_queue_previous(AuPlayQueue *queue);

    // The playlist in play order (its own order, or the shuffled one)
    FFAUDIO_API int au_play_queue_order_count(const AuPlayQueue *queue);
    FFAUDIO_API const AuPlaylistEntry *au_play_queue_order_at(const AuPlayQueue *queue, int position);
    // The position of the playlist entry played last (the current one when it came from the playlist), -1 when
    // none has played yet: the playlist continues after it
    FFAUDIO_API int au_play_queue_order_position(const AuPlayQueue *queue);
    // Move an entry in what plays: one of up next within it, one of the playlist to that position of the play order
    // (while shuffled only in the shuffled order)
    FFAUDIO_API int au_play_queue_move(AuPlayQueue *queue, int64_t id, int position);
    // The shuffled order becomes the playlist's own order, and shuffle goes off
    FFAUDIO_API int au_play_queue_keep_order(AuPlayQueue *queue);
    // Play the playlist in this order (every id of it once; a saved session, say): shuffle goes on with it
    FFAUDIO_API int au_play_queue_set_order(AuPlayQueue *queue, const int64_t *ids, int count);

    // The history, 0 = the most recent
    FFAUDIO_API int au_play_queue_history_count(const AuPlayQueue *queue);
    FFAUDIO_API const AuPlaylistEntry *au_play_queue_history_at(const AuPlayQueue *queue, int index);
    FFAUDIO_API int au_play_queue_clear_history(AuPlayQueue *queue);

#ifdef __cplusplus
} // extern "C"
#endif

#endif //FFAUDIO_PLAYLIST_H
