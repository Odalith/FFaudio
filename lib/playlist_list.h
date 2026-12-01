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

// AuPlaylist's insides, for the play queue (lib/play_queue.c), which owns two playlists and follows their changes

#ifndef FFAUDIO_PLAYLIST_LIST_H
#define FFAUDIO_PLAYLIST_LIST_H

#include "ffaudio_playlist.h"

// One entry: a single allocation, the strings after the struct. Never changed: a setter makes a new block.
typedef struct PlEntry {
    size_t size;
    AuPlaylistEntry pub;
} PlEntry;

// What an owner (the queue) hears about changes to its playlists. Not called for the owner's own quiet changes.
typedef struct PlaylistOwnerOps {
    bool (*has_id)(void *owner, int64_t id);                  // an id taken anywhere in the owner (kept ids)
    void (*added)(void *owner, AuPlaylist *pl, int64_t id);
    void (*removing)(void *owner, AuPlaylist *pl, int64_t id);   // before it goes
    void (*clearing)(void *owner, AuPlaylist *pl);
} PlaylistOwnerOps;

struct AuPlaylist {
    PlEntry **v;
    int count, cap;
    // id -> index, rebuilt after changes (open addressing; key 0 = free)
    int64_t *keys;
    int *vals;
    int map_cap;
    bool map_dirty;
    bool fresh_ids;                     // copies into it get new ids (up next)
    bool quiet;                         // the owner's own change: no ops called
    void *owner;
    const PlaylistOwnerOps *ops;
};

AuPlaylist *playlist_new_owned(void *owner, const PlaylistOwnerOps *ops, bool fresh_ids);
// Frees an owned playlist too
void playlist_destroy(AuPlaylist *pl);
// -1 when the playlist does not have it
int playlist_index(const AuPlaylist *pl, int64_t id);
PlEntry *pl_entry_of(const AuPlaylist *pl, int64_t id);
// A copy of the block (same id); NULL without memory
PlEntry *pl_entry_copy(const PlEntry *e);
// The same entry with another id
PlEntry *pl_entry_with_id(const PlEntry *e, int64_t id);
int64_t pl_new_id(void);
// Insert a block (taking it) at index without asking the owner anything; false without memory
bool playlist_insert(AuPlaylist *pl, int index, PlEntry *e);
// Replace the whole order (ids: a permutation already checked)
void playlist_reorder(AuPlaylist *pl, const int64_t *ids);

#endif // FFAUDIO_PLAYLIST_LIST_H
