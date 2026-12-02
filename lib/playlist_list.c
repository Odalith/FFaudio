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
 * AuPlaylist: an array of entry blocks in list order, with an id -> index map rebuilt after changes. Ids come from one
 * process-wide counter, so a new id is never one any list has.
 */

#include <ctype.h>
#include <math.h>
#include <string.h>
#include "playlist_list.h"
#include "libavutil/common.h"
#include "libavutil/mem.h"

static int64_t last_id;

int64_t pl_new_id(void) {
    return __atomic_add_fetch(&last_id, 1, __ATOMIC_RELAXED);
}

//+-----------------------------------------------------+
//| Entries                                             |
//+-----------------------------------------------------+

static size_t str_size(const char *s) { return (s ? strlen(s) : 0) + 1; }

static const char *put(char **arena, const char *s) {
    const size_t n = str_size(s);
    memcpy(*arena, s ? s : "", n);
    const char *r = *arena;
    *arena += n;
    return r;
}

// A block with these values (strings copied, NULL = "")
static PlEntry *entry_build(const AuPlaylistEntry *v) {
    const size_t size = sizeof(PlEntry) + str_size(v->path) + str_size(v->title) + str_size(v->user_key);
    PlEntry *e = av_malloc(size);
    if (!e) return NULL;
    e->size = size;
    e->pub = *v;
    char *arena = (char *)(e + 1);
    e->pub.path = put(&arena, v->path);
    e->pub.title = put(&arena, v->title);
    e->pub.user_key = put(&arena, v->user_key);
    return e;
}

PlEntry *pl_entry_with_id(const PlEntry *e, const int64_t id) {
    AuPlaylistEntry v = e->pub;
    v.id = id;
    return entry_build(&v);
}

PlEntry *pl_entry_copy(const PlEntry *e) {
    return pl_entry_with_id(e, e->pub.id);
}

static PlEntry *entry_new(const char *path, const char *title, const double duration, const double start,
                          const double length, const AuReplayGain *rg, const char *key) {
    const AuPlaylistEntry v = { .path = path, .title = title, .duration = duration, .id = pl_new_id(),
                                .start_seconds = start, .length_seconds = length,
                                .replaygain = rg ? *rg : AU_REPLAYGAIN_NONE, .user_key = key };
    return entry_build(&v);
}

//+-----------------------------------------------------+
//| The list                                            |
//+-----------------------------------------------------+

static void map_rebuild(AuPlaylist *pl) {
    int cap = 16;
    while (cap < pl->count * 2) cap *= 2;
    if (cap != pl->map_cap) {
        int64_t *keys = av_malloc_array(cap, sizeof(int64_t));
        int *vals = av_malloc_array(cap, sizeof(int));
        if (!keys || !vals) {   // no memory: lookups fall back to a scan
            av_free(keys);
            av_free(vals);
            av_freep(&pl->keys);
            av_freep(&pl->vals);
            pl->map_cap = 0;
            return;
        }
        av_free(pl->keys);
        av_free(pl->vals);
        pl->keys = keys;
        pl->vals = vals;
        pl->map_cap = cap;
    }
    memset(pl->keys, 0, (size_t)cap * sizeof(int64_t));
    for (int i = 0; i < pl->count; i++) {
        unsigned h = (unsigned)((uint64_t)pl->v[i]->pub.id * 0x9E3779B97F4A7C15ull >> 32) & (cap - 1);
        while (pl->keys[h]) h = (h + 1) & (cap - 1);
        pl->keys[h] = pl->v[i]->pub.id;
        pl->vals[h] = i;
    }
    pl->map_dirty = false;
}

int playlist_index(const AuPlaylist *cpl, const int64_t id) {
    AuPlaylist *pl = (AuPlaylist *)cpl;   // the map is a cache
    if (!pl || id <= 0) return -1;
    if (pl->map_dirty || !pl->map_cap) map_rebuild(pl);
    if (!pl->map_cap) {
        for (int i = 0; i < pl->count; i++) if (pl->v[i]->pub.id == id) return i;
        return -1;
    }
    unsigned h = (unsigned)((uint64_t)id * 0x9E3779B97F4A7C15ull >> 32) & (pl->map_cap - 1);
    while (pl->keys[h]) {
        if (pl->keys[h] == id) return pl->vals[h];
        h = (h + 1) & (pl->map_cap - 1);
    }
    return -1;
}

PlEntry *pl_entry_of(const AuPlaylist *pl, const int64_t id) {
    const int i = playlist_index(pl, id);
    return i >= 0 ? pl->v[i] : NULL;
}

bool playlist_insert(AuPlaylist *pl, const int index, PlEntry *e) {
    if (pl->count == pl->cap) {
        const int cap = pl->cap ? pl->cap * 2 : 32;
        PlEntry **v = av_realloc_array(pl->v, cap, sizeof(PlEntry *));
        if (!v) return false;
        pl->v = v;
        pl->cap = cap;
    }
    memmove(pl->v + index + 1, pl->v + index, (size_t)(pl->count - index) * sizeof(PlEntry *));
    pl->v[index] = e;
    pl->count++;
    pl->map_dirty = true;
    return true;
}

static bool owned(const AuPlaylist *pl) { return pl->ops && !pl->quiet; }

// Insert a new block and tell the owner; frees it on failure
static int64_t insert_new(AuPlaylist *pl, const int index, PlEntry *e) {
    if (!e) return AU_ERR_NO_MEMORY;
    if (!playlist_insert(pl, index, e)) {
        av_free(e);
        return AU_ERR_NO_MEMORY;
    }
    if (owned(pl) && pl->ops->added) pl->ops->added(pl->owner, pl, e->pub.id);
    return e->pub.id;
}

static bool valid_index(const AuPlaylist *pl, const int index) {
    return index == -1 || (index >= 0 && index <= pl->count);
}

// The id a copy of `id` gets in pl: the same unless pl (for the queue's lists: the queue) has it, or pl always gives
// new ones
static int64_t copy_id(const AuPlaylist *pl, const int64_t id) {
    if (pl->fresh_ids) return pl_new_id();
    const bool taken = pl->ops && pl->ops->has_id ? pl->ops->has_id(pl->owner, id) : playlist_index(pl, id) >= 0;
    return taken ? pl_new_id() : id;
}

AuPlaylist *playlist_new_owned(void *owner, const PlaylistOwnerOps *ops, const bool fresh_ids) {
    AuPlaylist *pl = av_mallocz(sizeof(AuPlaylist));
    if (!pl) return NULL;
    pl->owner = owner;
    pl->ops = ops;
    pl->fresh_ids = fresh_ids;
    return pl;
}

void playlist_destroy(AuPlaylist *pl) {
    if (!pl) return;
    for (int i = 0; i < pl->count; i++) av_free(pl->v[i]);
    av_free(pl->v);
    av_free(pl->keys);
    av_free(pl->vals);
    av_free(pl);
}

void playlist_reorder(AuPlaylist *pl, const int64_t *ids) {
    PlEntry **v = av_malloc_array(pl->count ? pl->count : 1, sizeof(PlEntry *));
    if (!v) return;
    for (int i = 0; i < pl->count; i++) v[i] = pl_entry_of(pl, ids[i]);
    memcpy(pl->v, v, (size_t)pl->count * sizeof(PlEntry *));
    av_free(v);
    pl->map_dirty = true;
}

//+-----------------------------------------------------+
//| Public API                                          |
//+-----------------------------------------------------+

AuPlaylist *au_playlist_create(void) {
    return playlist_new_owned(NULL, NULL, false);
}

AuPlaylist *au_playlist_copy(const AuPlaylist *src) {
    if (!src) return NULL;
    AuPlaylist *pl = au_playlist_create();
    if (!pl) return NULL;
    for (int i = 0; i < src->count; i++) {
        PlEntry *e = pl_entry_copy(src->v[i]);
        if (!e || !playlist_insert(pl, pl->count, e)) {
            av_free(e);
            playlist_destroy(pl);
            return NULL;
        }
    }
    return pl;
}

void au_playlist_free(AuPlaylist *pl) {
    if (pl && !pl->ops) playlist_destroy(pl);
}

int64_t au_playlist_add(AuPlaylist *pl, const int index, const char *path) {
    if (!pl || !path || !path[0] || !valid_index(pl, index)) return AU_ERR_INVALID_ARGUMENT;
    return insert_new(pl, index < 0 ? pl->count : index, entry_new(path, "", -1, 0, 0, NULL, ""));
}

int64_t au_playlist_add_from(AuPlaylist *pl, const int index, const AuPlaylist *source, const int64_t id) {
    if (!pl || !source || !valid_index(pl, index)) return AU_ERR_INVALID_ARGUMENT;
    const PlEntry *e = pl_entry_of(source, id);
    if (!e) return AU_ERR_INVALID_ARGUMENT;
    return insert_new(pl, index < 0 ? pl->count : index, pl_entry_with_id(e, copy_id(pl, id)));
}

int au_playlist_add_list(AuPlaylist *pl, const int index, const AuPlaylist *source) {
    if (!pl || !source || !valid_index(pl, index)) return AU_ERR_INVALID_ARGUMENT;
    const int n = source->count;
    // The source's entries as they are now: it may be this playlist
    PlEntry **snap = av_malloc_array(n ? n : 1, sizeof(PlEntry *));
    if (!snap) return AU_ERR_NO_MEMORY;
    for (int i = 0; i < n; i++) snap[i] = pl_entry_copy(source->v[i]);
    int at = index < 0 ? pl->count : index, added = 0, ret = AU_OK;
    for (int i = 0; i < n; i++) {
        if (!snap[i]) { ret = AU_ERR_NO_MEMORY; continue; }
        const int64_t id = copy_id(pl, snap[i]->pub.id);
        snap[i]->pub.id = id;   // the block is ours: the id is only a number in it
        const int64_t r = insert_new(pl, at, snap[i]);
        snap[i] = NULL;
        if (r < 0) { ret = (int)r; continue; }
        at++;
        added++;
    }
    for (int i = 0; i < n; i++) av_free(snap[i]);
    av_free(snap);
    return added > 0 || ret == AU_OK ? added : ret;
}

int au_playlist_add_file(AuPlaylist *pl, const int index, const AuPlaylistFile *file) {
    if (!pl || !file || !valid_index(pl, index)) return AU_ERR_INVALID_ARGUMENT;
    int at = index < 0 ? pl->count : index, added = 0;
    for (int i = 0; i < file->count; i++) {
        const AuPlaylistEntry *f = file->entries[i];
        const int64_t r = insert_new(pl, at, entry_new(f->path, f->title, f->duration, 0, 0, NULL, ""));
        if (r < 0) return added ? added : (int)r;
        at++;
        added++;
    }
    return added;
}

int au_playlist_add_cue(AuPlaylist *pl, const int index, const AuCueSheet *sheet) {
    if (!pl || !sheet || !valid_index(pl, index)) return AU_ERR_INVALID_ARGUMENT;
    int at = index < 0 ? pl->count : index, added = 0;
    for (int i = 0; i < sheet->count; i++) {
        const AuCueTrack *t = sheet->tracks[i];
        const double duration = t->length_seconds > 0 ? t->length_seconds : -1;
        const int64_t r = insert_new(pl, at, entry_new(t->path, t->title, duration, t->start_seconds,
                                                       t->length_seconds, &t->replaygain, ""));
        if (r < 0) return added ? added : (int)r;
        at++;
        added++;
    }
    return added;
}

int au_playlist_remove(AuPlaylist *pl, const int64_t id) {
    const int i = playlist_index(pl, id);
    if (i < 0) return AU_ERR_INVALID_ARGUMENT;
    if (owned(pl) && pl->ops->removing) pl->ops->removing(pl->owner, pl, id);
    av_free(pl->v[i]);
    memmove(pl->v + i, pl->v + i + 1, (size_t)(pl->count - i - 1) * sizeof(PlEntry *));
    pl->count--;
    pl->map_dirty = true;
    return AU_OK;
}

int au_playlist_clear(AuPlaylist *pl) {
    if (!pl) return AU_ERR_INVALID_ARGUMENT;
    if (owned(pl) && pl->ops->clearing) pl->ops->clearing(pl->owner, pl);
    for (int i = 0; i < pl->count; i++) av_free(pl->v[i]);
    pl->count = 0;
    pl->map_dirty = true;
    return AU_OK;
}

int au_playlist_move(AuPlaylist *pl, const int64_t id, const int index) {
    const int i = playlist_index(pl, id);
    if (i < 0 || index < 0 || index >= pl->count) return AU_ERR_INVALID_ARGUMENT;
    PlEntry *e = pl->v[i];
    if (index < i) memmove(pl->v + index + 1, pl->v + index, (size_t)(i - index) * sizeof(PlEntry *));
    else memmove(pl->v + i, pl->v + i + 1, (size_t)(index - i) * sizeof(PlEntry *));
    pl->v[index] = e;
    pl->map_dirty = true;
    return AU_OK;
}

// Every id of the playlist exactly once
static bool is_permutation(const AuPlaylist *pl, const int64_t *ids, const int count) {
    if (!ids && count) return false;
    if (count != pl->count) return false;
    bool *seen = av_calloc(count ? count : 1, sizeof(bool));
    if (!seen) return false;
    bool ok = true;
    for (int i = 0; ok && i < count; i++) {
        const int k = playlist_index(pl, ids[i]);
        if (k < 0 || seen[k]) ok = false;
        else seen[k] = true;
    }
    av_free(seen);
    return ok;
}

int au_playlist_set_order(AuPlaylist *pl, const int64_t *ids, const int count) {
    if (!pl || !is_permutation(pl, ids, count)) return AU_ERR_INVALID_ARGUMENT;
    playlist_reorder(pl, ids);
    return AU_OK;
}

// Replace entry `id` with a block made from the changed values
static int replace(AuPlaylist *pl, const int64_t id, const AuPlaylistEntry *v) {
    const int i = playlist_index(pl, id);
    if (i < 0) return AU_ERR_INVALID_ARGUMENT;
    PlEntry *e = entry_build(v);
    if (!e) return AU_ERR_NO_MEMORY;
    av_free(pl->v[i]);
    pl->v[i] = e;
    return AU_OK;
}

#define CHANGE(pl, id, stmt) do { \
        const PlEntry *old_ = pl_entry_of(pl, id); \
        if (!old_) return AU_ERR_INVALID_ARGUMENT; \
        AuPlaylistEntry v = old_->pub; \
        stmt; \
        return replace(pl, id, &v); \
    } while (0)

int au_playlist_set_title(AuPlaylist *pl, const int64_t id, const char *title) {
    CHANGE(pl, id, v.title = title);
}

int au_playlist_set_duration(AuPlaylist *pl, const int64_t id, const double seconds) {
    if (!isfinite(seconds) || (seconds < 0 && seconds != -1)) return AU_ERR_INVALID_ARGUMENT;
    CHANGE(pl, id, v.duration = seconds);
}

int au_playlist_set_range(AuPlaylist *pl, const int64_t id, const double start, const double length) {
    if (!isfinite(start) || !isfinite(length) || start < 0 || length < 0) return AU_ERR_INVALID_ARGUMENT;
    CHANGE(pl, id, v.start_seconds = start; v.length_seconds = length);
}

int au_playlist_set_replaygain(AuPlaylist *pl, const int64_t id, const AuReplayGain *rg) {
    CHANGE(pl, id, v.replaygain = rg ? *rg : AU_REPLAYGAIN_NONE);
}

int au_playlist_set_user_key(AuPlaylist *pl, const int64_t id, const char *key) {
    CHANGE(pl, id, v.user_key = key);
}

int au_playlist_count(const AuPlaylist *pl) { return pl ? pl->count : 0; }

const AuPlaylistEntry *au_playlist_at(const AuPlaylist *pl, const int index) {
    return pl && index >= 0 && index < pl->count ? &pl->v[index]->pub : NULL;
}

const AuPlaylistEntry *au_playlist_find(const AuPlaylist *pl, const int64_t id) {
    const PlEntry *e = pl_entry_of(pl, id);
    return e ? &e->pub : NULL;
}

int au_playlist_index_of(const AuPlaylist *pl, const int64_t id) {
    const int i = playlist_index(pl, id);
    return i >= 0 ? i : AU_ERR_INVALID_ARGUMENT;
}

//+-----------------------------------------------------+
//| Sorting                                             |
//+-----------------------------------------------------+

// Text ignoring ASCII case, runs of digits by their value
static int natural_cmp(const char *a, const char *b) {
    while (*a && *b) {
        if (isdigit((unsigned char)*a) && isdigit((unsigned char)*b)) {
            while (*a == '0' && isdigit((unsigned char)a[1])) a++;
            while (*b == '0' && isdigit((unsigned char)b[1])) b++;
            size_t na = 0, nb = 0;
            while (isdigit((unsigned char)a[na])) na++;
            while (isdigit((unsigned char)b[nb])) nb++;
            if (na != nb) return na < nb ? -1 : 1;
            const int c = memcmp(a, b, na);
            if (c) return c;
            a += na;
            b += nb;
            continue;
        }
        const int ca = tolower((unsigned char)*a), cb = tolower((unsigned char)*b);
        if (ca != cb) return ca < cb ? -1 : 1;
        a++;
        b++;
    }
    return *a ? 1 : (*b ? -1 : 0);
}

static const char *file_name(const char *path) {
    const char *s = strrchr(path, '/');
#ifdef _WIN32
    const char *b = strrchr(path, '\\');
    if (b && (!s || b > s)) s = b;
#endif
    return s ? s + 1 : path;
}

typedef struct SortCtx {
    AU_SORT key;
    AuPlaylistCompareFn fn;
    void *user;
    bool descending;
} SortCtx;

static int compare(const PlEntry *x, const PlEntry *y, const SortCtx *c) {
    const AuPlaylistEntry *a = &x->pub, *b = &y->pub;
    int r = 0;
    if (c->fn) r = c->fn(a, b, c->user);
    else switch (c->key) {
        case AU_SORT_ADDED: r = a->id < b->id ? -1 : a->id > b->id; break;
        case AU_SORT_TITLE: r = natural_cmp(a->title[0] ? a->title : file_name(a->path),
                                            b->title[0] ? b->title : file_name(b->path)); break;
        case AU_SORT_PATH: r = natural_cmp(a->path, b->path); break;
        case AU_SORT_DURATION: r = a->duration < b->duration ? -1 : a->duration > b->duration; break;
        case AU_SORT_USER_KEY: r = natural_cmp(a->user_key, b->user_key); break;
    }
    return c->descending ? -r : r;
}

// Stable merge sort of v[0..n) using tmp
static void merge_sort(PlEntry **v, PlEntry **tmp, const int n, const SortCtx *c) {
    if (n < 2) return;
    const int mid = n / 2;
    merge_sort(v, tmp, mid, c);
    merge_sort(v + mid, tmp, n - mid, c);
    int i = 0, j = mid, k = 0;
    while (i < mid && j < n) tmp[k++] = compare(v[j], v[i], c) < 0 ? v[j++] : v[i++];
    while (i < mid) tmp[k++] = v[i++];
    while (j < n) tmp[k++] = v[j++];
    memcpy(v, tmp, (size_t)n * sizeof(PlEntry *));
}

static int sort(AuPlaylist *pl, const SortCtx *c) {
    if (!pl) return AU_ERR_INVALID_ARGUMENT;
    PlEntry **tmp = av_malloc_array(pl->count ? pl->count : 1, sizeof(PlEntry *));
    if (!tmp) return AU_ERR_NO_MEMORY;
    merge_sort(pl->v, tmp, pl->count, c);
    av_free(tmp);
    pl->map_dirty = true;
    return AU_OK;
}

int au_playlist_sort(AuPlaylist *pl, const AU_SORT key, const bool descending) {
    if (key < AU_SORT_ADDED || key > AU_SORT_USER_KEY) return AU_ERR_INVALID_ARGUMENT;
    const SortCtx c = { .key = key, .descending = descending };
    return sort(pl, &c);
}

int au_playlist_sort_with(AuPlaylist *pl, const AuPlaylistCompareFn compare_fn, void *user) {
    if (!compare_fn) return AU_ERR_INVALID_ARGUMENT;
    const SortCtx c = { .fn = compare_fn, .user = user };
    return sort(pl, &c);
}
