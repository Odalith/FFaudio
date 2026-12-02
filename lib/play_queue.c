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
 * AuPlayQueue: history <- current -> up next -> the queue's playlist. The playlist's play order is the playlist itself,
 * or (shuffled) an array of its ids. The position (the playlist entry played last) is kept as an id, so sorting and
 * moving do not lose it. The current entry and the history are copies: they outlive their rows.
 */

#include <string.h>
#include "playlist_list.h"
#include "libavutil/mem.h"
#include "libavutil/common.h"
#include "libavutil/random_seed.h"

typedef enum Source { SRC_LOOSE = 0, SRC_UP_NEXT, SRC_PLAYLIST } Source;

typedef struct Played {
    PlEntry *e;
    Source src;
} Played;

struct AuPlayQueue {
    AuPlaylist *playlist, *up_next;
    bool shuffled;
    int64_t *order;                     // while shuffled: the play order, playlist->count ids
    int order_cap;
    int64_t position;                   // the playlist entry played last, 0 = none yet
    Played current;                     // e NULL = none
    Played *history;                    // oldest first
    int history_n, history_cap, history_max;
    AU_REPEAT repeat;
    bool clear_on_new;
    uint64_t rng[4];
};

//+-----------------------------------------------------+
//| Random numbers (xoshiro256**)                       |
//+-----------------------------------------------------+

static uint64_t rotl(const uint64_t x, const int k) { return (x << k) | (x >> (64 - k)); }

static uint64_t next_random(AuPlayQueue *q) {
    uint64_t *s = q->rng;
    const uint64_t r = rotl(s[1] * 5, 7) * 9, t = s[1] << 17;
    s[2] ^= s[0];
    s[3] ^= s[1];
    s[1] ^= s[2];
    s[0] ^= s[3];
    s[2] ^= t;
    s[3] = rotl(s[3], 45);
    return r;
}

static void seed(AuPlayQueue *q, uint64_t x) {
    for (int i = 0; i < 4; i++) {   // splitmix64
        uint64_t z = (x += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        q->rng[i] = z ^ (z >> 31);
    }
}

// 0..n-1
static int random_below(AuPlayQueue *q, const int n) {
    return n > 1 ? (int)(next_random(q) % (uint64_t)n) : 0;
}

//+-----------------------------------------------------+
//| Play order                                          |
//+-----------------------------------------------------+

static int order_count(const AuPlayQueue *q) { return q->playlist->count; }

static int64_t order_id(const AuPlayQueue *q, const int i) {
    return q->shuffled ? q->order[i] : q->playlist->v[i]->pub.id;
}

static int order_index(const AuPlayQueue *q, const int64_t id) {
    if (id <= 0) return -1;
    if (!q->shuffled) return playlist_index(q->playlist, id);
    for (int i = 0; i < order_count(q); i++) if (q->order[i] == id) return i;
    return -1;
}

static bool order_reserve(AuPlayQueue *q, const int n) {
    if (n <= q->order_cap) return true;
    const int cap = FFMAX(n, q->order_cap ? q->order_cap * 2 : 64);
    int64_t *o = av_realloc_array(q->order, cap, sizeof(int64_t));
    if (!o) return false;
    q->order = o;
    q->order_cap = cap;
    return true;
}

// A new shuffled order: `first` (if the playlist has it) and then every other entry at random
static int shuffle(AuPlayQueue *q, const int64_t first) {
    const int n = q->playlist->count;
    if (!order_reserve(q, n)) return AU_ERR_NO_MEMORY;
    const bool has_first = playlist_index(q->playlist, first) >= 0;
    int k = 0;
    if (has_first) q->order[k++] = first;
    for (int i = 0; i < n; i++) {
        const int64_t id = q->playlist->v[i]->pub.id;
        if (!has_first || id != first) q->order[k++] = id;
    }
    const int lo = has_first ? 1 : 0;   // Fisher-Yates over all but `first`
    for (int i = n - 1; i > lo; i--) {
        const int j = lo + random_below(q, i - lo + 1);
        const int64_t t = q->order[i];
        q->order[i] = q->order[j];
        q->order[j] = t;
    }
    q->shuffled = true;
    return AU_OK;
}

// The playlist entry after the position (repeat all: the first after the last); 0 when there is none
static int64_t playlist_next(const AuPlayQueue *q) {
    const int n = order_count(q);
    if (n == 0) return 0;
    const int p = order_index(q, q->position);
    if (p + 1 < n) return order_id(q, p + 1);
    return q->repeat == AU_REPEAT_ALL ? order_id(q, 0) : 0;
}

//+-----------------------------------------------------+
//| Following the lists                                 |
//+-----------------------------------------------------+

static bool has_id(void *owner, const int64_t id) {
    const AuPlayQueue *q = owner;
    return playlist_index(q->playlist, id) >= 0 || playlist_index(q->up_next, id) >= 0;
}

static void added(void *owner, AuPlaylist *pl, const int64_t id) {
    AuPlayQueue *q = owner;
    if (pl != q->playlist || !q->shuffled) return;
    // A random place among the entries not played yet (after the position); n counts the new one already
    const int n = order_count(q), have = n - 1;
    if (!order_reserve(q, n)) {   // no memory: shuffle goes off rather than lose the entry
        q->shuffled = false;
        return;
    }
    const int p = order_index(q, q->position);
    const int at = p + 1 + random_below(q, have - p);
    memmove(q->order + at + 1, q->order + at, (size_t)(have - at) * sizeof(int64_t));
    q->order[at] = id;
}

// The current entry's copy takes the playlist's latest values before its row goes
static void refresh_current(AuPlayQueue *q, const int64_t id) {
    if (!q->current.e || q->current.src != SRC_PLAYLIST || (id && q->current.e->pub.id != id)) return;
    const PlEntry *live = pl_entry_of(q->playlist, q->current.e->pub.id);
    PlEntry *copy = live ? pl_entry_copy(live) : NULL;
    if (!copy) return;
    av_free(q->current.e);
    q->current.e = copy;
}

static void removing(void *owner, AuPlaylist *pl, const int64_t id) {
    AuPlayQueue *q = owner;
    if (pl != q->playlist) return;
    refresh_current(q, id);
    const int i = order_index(q, id);
    if (i < 0) return;
    if (id == q->position) q->position = i > 0 ? order_id(q, i - 1) : 0;   // what comes next stays the same
    if (q->shuffled) memmove(q->order + i, q->order + i + 1, (size_t)(order_count(q) - i - 1) * sizeof(int64_t));
}

static void clearing(void *owner, AuPlaylist *pl) {
    AuPlayQueue *q = owner;
    if (pl != q->playlist) return;
    refresh_current(q, 0);
    q->position = 0;
}

static const PlaylistOwnerOps ops = { has_id, added, removing, clearing };

//+-----------------------------------------------------+
//| History and current                                 |
//+-----------------------------------------------------+

static void history_trim(AuPlayQueue *q) {
    const int drop = q->history_n - q->history_max;
    if (drop <= 0) return;
    for (int i = 0; i < drop; i++) av_free(q->history[i].e);
    memmove(q->history, q->history + drop, (size_t)(q->history_n - drop) * sizeof(Played));
    q->history_n -= drop;
}

// The current entry into the history (or freed)
static void retire_current(AuPlayQueue *q) {
    if (!q->current.e) return;
    if (q->history_max > 0 && q->history_n == q->history_cap) {
        const int cap = q->history_cap ? q->history_cap * 2 : 32;
        Played *h = av_realloc_array(q->history, cap, sizeof(Played));
        if (h) {
            q->history = h;
            q->history_cap = cap;
        }
    }
    if (q->history_max > 0 && q->history_n < q->history_cap) {
        q->history[q->history_n++] = q->current;
        history_trim(q);
    }
    else av_free(q->current.e);
    q->current.e = NULL;
}

static int set_current(AuPlayQueue *q, const int64_t id) {
    if (q->current.e && q->current.e->pub.id == id) return AU_OK;
    PlEntry *e = pl_entry_of(q->up_next, id);
    Source src = SRC_UP_NEXT;
    if (!e) {
        e = pl_entry_of(q->playlist, id);
        src = SRC_PLAYLIST;
    }
    if (!e) return AU_ERR_INVALID_ARGUMENT;
    PlEntry *copy = pl_entry_copy(e);
    if (!copy) return AU_ERR_NO_MEMORY;
    retire_current(q);
    q->current = (Played){ copy, src };
    if (src == SRC_UP_NEXT) au_playlist_remove(q->up_next, id);   // up next has no owner ops of interest
    else q->position = id;
    return AU_OK;
}

//+-----------------------------------------------------+
//| Public API                                          |
//+-----------------------------------------------------+

AuPlayQueue *au_play_queue_create(void) {
    AuPlayQueue *q = av_mallocz(sizeof(AuPlayQueue));
    if (!q) return NULL;
    q->playlist = playlist_new_owned(q, &ops, false);
    q->up_next = playlist_new_owned(q, &ops, true);
    if (!q->playlist || !q->up_next) {
        au_play_queue_free(q);
        return NULL;
    }
    q->history_max = 100;
    seed(q, ((uint64_t)av_get_random_seed() << 32) | av_get_random_seed());
    return q;
}

void au_play_queue_free(AuPlayQueue *q) {
    if (!q) return;
    playlist_destroy(q->playlist);
    playlist_destroy(q->up_next);
    for (int i = 0; i < q->history_n; i++) av_free(q->history[i].e);
    av_free(q->history);
    av_free(q->current.e);
    av_free(q->order);
    av_free(q);
}

int au_play_queue_set_playlist(AuPlayQueue *q, const AuPlaylist *pl, const int64_t start_id) {
    if (!q || !pl || pl == q->playlist || (start_id != 0 && playlist_index(pl, start_id) < 0))
        return AU_ERR_INVALID_ARGUMENT;
    // Copy first, so nothing changes without memory
    AuPlaylist *copy = au_playlist_copy(pl);
    if (!copy) return AU_ERR_NO_MEMORY;
    if (q->clear_on_new) {
        au_playlist_clear(q->up_next);
        au_play_queue_clear_history(q);
    }
    refresh_current(q, 0);
    // Swap the entries in (the queue's own list keeps its owner)
    PlEntry **v = q->playlist->v;
    const int count = q->playlist->count, cap = q->playlist->cap;
    q->playlist->v = copy->v;
    q->playlist->count = copy->count;
    q->playlist->cap = copy->cap;
    q->playlist->map_dirty = true;
    copy->v = v;
    copy->count = count;
    copy->cap = cap;
    playlist_destroy(copy);
    // A pick in up next keeps its own id apart from the new playlist's
    for (int i = 0; i < q->up_next->count; i++) {
        if (playlist_index(q->playlist, q->up_next->v[i]->pub.id) < 0) continue;
        PlEntry *e = pl_entry_with_id(q->up_next->v[i], pl_new_id());
        if (e) {
            av_free(q->up_next->v[i]);
            q->up_next->v[i] = e;
            q->up_next->map_dirty = true;
        }
    }
    q->position = 0;
    if (q->current.e) q->current.src = SRC_LOOSE;   // it belonged to the old playlist
    if (q->shuffled && shuffle(q, start_id) != AU_OK) q->shuffled = false;
    return start_id ? set_current(q, start_id) : AU_OK;
}

AuPlaylist *au_play_queue_playlist(AuPlayQueue *q) { return q ? q->playlist : NULL; }
AuPlaylist *au_play_queue_up_next(AuPlayQueue *q) { return q ? q->up_next : NULL; }

int au_play_queue_set_shuffle(AuPlayQueue *q, const bool on) {
    if (!q) return AU_ERR_INVALID_ARGUMENT;
    if (on == q->shuffled) return AU_OK;
    if (on) return shuffle(q, q->position);
    q->shuffled = false;
    return AU_OK;
}

bool au_play_queue_shuffled(const AuPlayQueue *q) { return q && q->shuffled; }

int au_play_queue_set_repeat(AuPlayQueue *q, const AU_REPEAT mode) {
    if (!q || mode < AU_REPEAT_OFF || mode > AU_REPEAT_ONE) return AU_ERR_INVALID_ARGUMENT;
    q->repeat = mode;
    return AU_OK;
}

int au_play_queue_set_history_size(AuPlayQueue *q, const int entries) {
    if (!q || entries < 0) return AU_ERR_INVALID_ARGUMENT;
    q->history_max = entries;
    history_trim(q);
    return AU_OK;
}

int au_play_queue_set_clear_on_new_playlist(AuPlayQueue *q, const bool clear) {
    if (!q) return AU_ERR_INVALID_ARGUMENT;
    q->clear_on_new = clear;
    return AU_OK;
}

int au_play_queue_set_shuffle_seed(AuPlayQueue *q, const uint64_t s) {
    if (!q) return AU_ERR_INVALID_ARGUMENT;
    seed(q, s);
    return AU_OK;
}

const AuPlaylistEntry *au_play_queue_current(const AuPlayQueue *q) {
    if (!q || !q->current.e) return NULL;
    if (q->current.src == SRC_PLAYLIST) {
        const PlEntry *live = pl_entry_of(q->playlist, q->current.e->pub.id);
        if (live) return &live->pub;
    }
    return &q->current.e->pub;
}

const AuPlaylistEntry *au_play_queue_peek_next(const AuPlayQueue *q) {
    if (!q) return NULL;
    if (q->repeat == AU_REPEAT_ONE && q->current.e) return au_play_queue_current(q);
    if (q->up_next->count > 0) return &q->up_next->v[0]->pub;
    return au_playlist_find(q->playlist, playlist_next(q));
}

int au_play_queue_set_current(AuPlayQueue *q, const int64_t id) {
    return q ? set_current(q, id) : AU_ERR_INVALID_ARGUMENT;
}

const AuPlaylistEntry *au_play_queue_next(AuPlayQueue *q) {
    if (!q) return NULL;
    const int64_t id = q->up_next->count > 0 ? q->up_next->v[0]->pub.id : playlist_next(q);
    if (!id || set_current(q, id) != AU_OK) return NULL;
    return au_play_queue_current(q);
}

// Nothing heard before the current entry: the playlist entry before it in play order becomes current (the current
// one stays in the playlist, and is not added to the history: back again goes further back)
static const AuPlaylistEntry *previous_in_order(AuPlayQueue *q) {
    if (q->current.e && q->current.src != SRC_PLAYLIST) return NULL;
    const int p = order_index(q, q->position);
    if (p <= 0) return NULL;
    PlEntry *copy = pl_entry_copy(pl_entry_of(q->playlist, order_id(q, p - 1)));
    if (!copy) return NULL;
    av_free(q->current.e);
    q->current = (Played){ copy, SRC_PLAYLIST };
    q->position = copy->pub.id;
    return au_play_queue_current(q);
}

const AuPlaylistEntry *au_play_queue_previous(AuPlayQueue *q) {
    if (!q) return NULL;
    if (q->history_n == 0) return previous_in_order(q);
    const Played h = q->history[--q->history_n];
    const bool h_in_playlist = h.src == SRC_PLAYLIST && playlist_index(q->playlist, h.e->pub.id) >= 0;
    const Played c = q->current;
    q->current.e = NULL;
    if (c.e && c.src == SRC_UP_NEXT) {
        // Back to the front of up next, as it was
        if (!playlist_insert(q->up_next, 0, c.e)) av_free(c.e);
    }
    else {
        if (c.e && c.src == SRC_PLAYLIST && !h_in_playlist) {
            // The playlist comes back to it next
            const int i = order_index(q, c.e->pub.id);
            if (i >= 0) q->position = i > 0 ? order_id(q, i - 1) : 0;
        }
        av_free(c.e);
    }
    q->current = h;
    if (h_in_playlist) q->position = h.e->pub.id;
    else if (h.src == SRC_PLAYLIST) q->current.src = SRC_LOOSE;
    return au_play_queue_current(q);
}

int au_play_queue_order_count(const AuPlayQueue *q) { return q ? order_count(q) : 0; }

const AuPlaylistEntry *au_play_queue_order_at(const AuPlayQueue *q, const int position) {
    if (!q || position < 0 || position >= order_count(q)) return NULL;
    return au_playlist_find(q->playlist, order_id(q, position));
}

int au_play_queue_order_position(const AuPlayQueue *q) {
    return q ? order_index(q, q->position) : -1;
}

int au_play_queue_move(AuPlayQueue *q, const int64_t id, const int position) {
    if (!q) return AU_ERR_INVALID_ARGUMENT;
    if (playlist_index(q->up_next, id) >= 0) return au_playlist_move(q->up_next, id, position);
    if (!q->shuffled) return au_playlist_move(q->playlist, id, position);
    const int i = order_index(q, id), n = order_count(q);
    if (i < 0 || position < 0 || position >= n) return AU_ERR_INVALID_ARGUMENT;
    const int64_t moved = q->order[i];
    if (position < i) memmove(q->order + position + 1, q->order + position, (size_t)(i - position) * sizeof(int64_t));
    else memmove(q->order + i, q->order + i + 1, (size_t)(position - i) * sizeof(int64_t));
    q->order[position] = moved;
    return AU_OK;
}

int au_play_queue_keep_order(AuPlayQueue *q) {
    if (!q) return AU_ERR_INVALID_ARGUMENT;
    if (q->shuffled) playlist_reorder(q->playlist, q->order);
    q->shuffled = false;
    return AU_OK;
}

int au_play_queue_set_order(AuPlayQueue *q, const int64_t *ids, const int count) {
    if (!q || (!ids && count) || count != q->playlist->count) return AU_ERR_INVALID_ARGUMENT;
    bool *seen = av_calloc(count ? count : 1, sizeof(bool));
    if (!seen) return AU_ERR_NO_MEMORY;
    bool ok = true;
    for (int i = 0; ok && i < count; i++) {
        const int k = playlist_index(q->playlist, ids[i]);
        if (k < 0 || seen[k]) ok = false;
        else seen[k] = true;
    }
    av_free(seen);
    if (!ok) return AU_ERR_INVALID_ARGUMENT;
    if (!order_reserve(q, count)) return AU_ERR_NO_MEMORY;
    if (count) memcpy(q->order, ids, (size_t)count * sizeof(int64_t));
    q->shuffled = true;
    return AU_OK;
}

int au_play_queue_history_count(const AuPlayQueue *q) { return q ? q->history_n : 0; }

const AuPlaylistEntry *au_play_queue_history_at(const AuPlayQueue *q, const int index) {
    if (!q || index < 0 || index >= q->history_n) return NULL;
    return &q->history[q->history_n - 1 - index].e->pub;
}

int au_play_queue_clear_history(AuPlayQueue *q) {
    if (!q) return AU_ERR_INVALID_ARGUMENT;
    for (int i = 0; i < q->history_n; i++) av_free(q->history[i].e);
    q->history_n = 0;
    return AU_OK;
}
