/*
* Copyright (c) 2003 Fabrice Bellard, 2025 Odalith
 *
 * This file was part of FFmpeg, particularly FFplay.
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

//https://ffmpeg.org/doxygen/trunk/ffplay_8c_source.html

/*
 * Public API and the control thread.
 *
 * Every public function that changes playback posts a message to the control thread and returns.
 * The control thread is the only place where tracks are created, moved between mixer slots
 * (together with the audio callback, both under the device lock) and destroyed, and it is the only
 * thread that calls user callbacks. Callbacks are dispatched after a message has been fully
 * handled, so calling the API from a callback is safe: it just queues another message.
 */

#include <math.h>
#include "ffaudio.h"
#include "globals.h"
#include "play_options.h"
#include "filtergraph.h"
#include "output.h"
#include "track.h"
#include "metadata.h"
#include "gain_cache.h"
#include "once.h"
#include "numbers.h"
#include "events.h"
#include "chaos.h"


// The control thread sleeps until a message or a mixer event wakes it, or for this long: while tracks are loaded
// (prepare-next, "now playing", buffering progress), and when idle (device changes)
#define CONTROL_PLAYING_MS 50
#define CONTROL_IDLE_MS 500
#define DEFAULT_PREPARE_NEXT_SECONDS 10.0

static AudioPlayer *audio_player = NULL;

//+-----------------------------------------------------+
//| Message queue                                       |
//+-----------------------------------------------------+

static Msg *msg_new(const MsgType type) {
    Msg *m = av_mallocz(sizeof(Msg));
    if (m) m->type = type;
    return m;
}

static void msg_free(Msg *m) {
    if (!m) return;
    av_free(m->str);
    av_free(m->str2);
    av_free(m->str3);
    au_play_options_free(m->options);
    av_free(m);
}

// Set on the control thread only: msg_post() runs on any thread (a cache update, a log line) also while the control
// thread is starting, so it can not read control_thread_id
#if defined(_MSC_VER)
static __declspec(thread) bool in_control_thread;
#else
static __thread bool in_control_thread;
#endif

static void msg_post(AudioPlayer *ap, Msg *m) {
    CHAOS("msg_post");
    if (in_control_thread) ap->control_posted = true;   // a callback's reply: a CMD_SYNC waits for it
    ffa_mutex_lock(ap->msg_mutex);
    m->next = NULL;
    if (ap->msg_tail) ap->msg_tail->next = m;
    else ap->msg_head = m;
    ap->msg_tail = m;
    ffa_mutex_unlock(ap->msg_mutex);
    ffa_sem_post(ap->wake_sem);
}

static bool on_control_thread(const AudioPlayer *ap) {
    return ap->control_thread_id && ffa_thread_self() == ap->control_thread_id;
}

bool ff_on_control_thread(const AudioPlayer *ap) {
    return on_control_thread(ap);
}

int ff_control_sync(AudioPlayer *ap, FfSem *done) {
    Msg *m = msg_new(CMD_SYNC);
    if (!m) return AU_ERR_NO_MEMORY;
    m->done = done;
    msg_post(ap, m);
    ffa_sem_wait(done);
    return ffa_load(&ap->shutting_down) ? AU_ERR_NOT_INITIALIZED : AU_OK;
}

// Held while audio_player is cleared in au_shutdown() and while the ReplayGain cache (usable from any thread,
// at any time) posts to the player, so a cache update racing with au_shutdown() never touches a freed player.
static FfMutex *lifecycle_mutex_ptr = NULL;
static FfOnce lifecycle_once = FF_ONCE_INIT;

static void create_lifecycle_mutex(void) {
    lifecycle_mutex_ptr = ffa_mutex_create();
}

static FfMutex *lifecycle_mutex(void) {
    ff_once(&lifecycle_once, create_lifecycle_mutex);
    return lifecycle_mutex_ptr;
}

void ff_gain_cache_changed(const char *path) {
    CHAOS("ff_gain_cache_changed");
    FfMutex *lock = lifecycle_mutex();
    if (!lock) return;
    ffa_mutex_lock(lock);
    AudioPlayer *ap = audio_player;
    if (ap && !ffa_load(&ap->shutting_down)) {
        Msg *m = msg_new(CMD_GAIN_CACHE_CHANGED);
        if (m && path && !(m->str = av_strdup(path))) {
            msg_free(m);
            m = NULL;
        }
        if (m) msg_post(ap, m);
    }
    ffa_mutex_unlock(lock);
}

// FFmpeg's own messages, as AU_EVENT_LOG instead of lines on the application's stderr. Their levels are one step
// down: an FFmpeg error (a damaged packet, a TLS close the server did not answer) is something a player gets past.
// Only what av_log_get_level() lets through (errors, see au_init()) comes here.
static void ffmpeg_log(void *avcl, const int level, const char *fmt, va_list vl) {
    if (level > av_log_get_level()) return; // ff_log() checks for a player, under the lifecycle lock
    char msg[1024];
    vsnprintf(msg, sizeof(msg), fmt, vl);
    size_t n = strlen(msg);
    while (n > 0 && (msg[n - 1] == '\n' || msg[n - 1] == '\r' || msg[n - 1] == ' ')) msg[--n] = '\0';
    if (n == 0) return;
    const AVClass *cls = avcl ? *(const AVClass *const *)avcl : NULL;
    const char *name = cls && cls->item_name ? cls->item_name(avcl) : NULL;
    const AU_LOG_LEVEL l = level <= AV_LOG_FATAL ? AU_LOG_ERROR : level <= AV_LOG_ERROR ? AU_LOG_WARNING : AU_LOG_INFO;
    if (name && name[0]) ff_log(l, "FFmpeg %s: %s", name, msg);
    else ff_log(l, "FFmpeg: %s", msg);
}

AudioPlayer *ff_player(void) {
    return audio_player;
}

void ff_post_track_msg(const MsgType type, const int32_t handle, const double d) {
    CHAOS("ff_post_track_msg");
    AudioPlayer *ap = audio_player;
    if (!ap) return;
    Msg *m = msg_new(type);
    if (!m) return;
    m->handle = handle;
    m->d = d;
    msg_post(ap, m);
}

// Any thread, also one that is not the player's: FFmpeg's messages come here (ffmpeg_log()) from every thread that uses
// FFmpeg, such as gain-scan workers or an application thread in au_probe(), which may run while au_shutdown() frees the
// player. So the player is looked up and posted to under the lifecycle lock, as ff_gain_cache_changed() does.
void ff_log(const enum AU_LOG_LEVEL level, const char *fmt, ...) {
    if (!fmt) return;

    va_list args;
    va_start(args, fmt);
    char *text = NULL;
    va_list copy;
    va_copy(copy, args);
    const int needed = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (needed >= 0 && (text = av_malloc((size_t)needed + 1)))
        vsnprintf(text, (size_t)needed + 1, fmt, args);
    va_end(args);
    if (!text) return;

    Msg *m = msg_new(MSG_LOG);
    if (!m) { av_free(text); return; }
    m->str = text;
    m->level = level;
    FfMutex *lock = lifecycle_mutex();
    if (!lock) { msg_free(m); return; }
    ffa_mutex_lock(lock);
    AudioPlayer *ap = audio_player;
    if (ap && !ffa_load(&ap->shutting_down)) {
        m->request = ffa_load(&ap->request_count);
        msg_post(ap, m);
        m = NULL;
    }
    ffa_mutex_unlock(lock);
    msg_free(m);
}

//+-----------------------------------------------------+
//| Notifications (user callbacks)                      |
//+-----------------------------------------------------+

// An event and the strings it owns (s1: log message, device name or title; s2: artist)
typedef struct Note {
    AuEvent ev;
    char *s1, *s2;
} Note;

typedef struct NoteList {
    Note *items;
    int n, cap;
} NoteList;

static NoteList notes;  // control thread only

static void note_add_owned(const AuEvent ev, char *s1, char *s2) {
    CHAOS("note_add_owned");
    if (notes.n == notes.cap) {
        const int cap = notes.cap ? notes.cap * 2 : 32;
        Note *items = av_realloc_array(notes.items, cap, sizeof(Note));
        if (!items) { av_free(s1); av_free(s2); return; }
        notes.items = items;
        notes.cap = cap;
    }
    notes.items[notes.n++] = (Note){ .ev = ev, .s1 = s1, .s2 = s2 };
}

static void note_add(const AuEvent ev) {
    note_add_owned(ev, NULL, NULL);
}

static void dispatch_notes(AudioPlayer *ap) {
    CHAOS("dispatch_notes");
    // Each note is copied out before it is delivered: the list may grow meanwhile (notes added during this pass are
    // delivered in it too)
    for (int i = 0; i < notes.n; i++) {
        Note n = notes.items[i];
        if (!ffa_load(&ap->shutting_down)) {
            switch (n.ev.type) {
                case AU_EVENT_LOG:             n.ev.data.log.message = n.s1; break;
                case AU_EVENT_DEVICE:          n.ev.data.device.name = n.s1; break;
                case AU_EVENT_STREAM_METADATA: n.ev.data.metadata.title = n.s1; n.ev.data.metadata.artist = n.s2; break;
                case AU_EVENT_TRACK_ENDED:     n.ev.data.ended.message = n.s1; break;
                default: break;
            }
            if (ap->on_event) ap->on_event(&n.ev, ap->user_data);
            else events_push(&n.ev);
        }
        av_free(n.s1);
        av_free(n.s2);
    }
    notes.n = 0;
}

static AU_END end_reason(const TrackEndReason r) {
    return r == END_SKIPPED ? AU_END_SKIPPED : r == END_ERROR ? AU_END_ERROR : AU_END_FINISHED;
}

//+-----------------------------------------------------+
//| Track registry (control thread)                     |
//+-----------------------------------------------------+

//+-----------------------------------------------------+
//| Published track state (any thread)                  |
//+-----------------------------------------------------+

// pub_mutex held
static TrackPub *pub_find(AudioPlayer *ap, const int32_t handle) {
    for (int i = 0; i < ap->n_pubs; i++)
        if (ap->pubs[i].handle == handle) return &ap->pubs[i];
    return NULL;
}

static void pub_add(AudioPlayer *ap, const int32_t handle) {
    ffa_mutex_lock(ap->pub_mutex);
    if (ap->n_pubs == ap->cap_pubs) {
        const int cap = ap->cap_pubs ? ap->cap_pubs * 2 : 8;
        TrackPub *arr = av_realloc_array(ap->pubs, cap, sizeof(TrackPub));
        if (!arr) { ffa_mutex_unlock(ap->pub_mutex); return; } // the track is then just not published
        ap->pubs = arr;
        ap->cap_pubs = cap;
    }
    ap->pubs[ap->n_pubs++] = (TrackPub){ .handle = handle };
    ffa_mutex_unlock(ap->pub_mutex);
}

static void pub_remove(AudioPlayer *ap, const int32_t handle) {
    ffa_mutex_lock(ap->pub_mutex);
    TrackPub *p = pub_find(ap, handle);
    if (p) {
        au_media_info_release(p->info);
        *p = ap->pubs[--ap->n_pubs];
    }
    ffa_mutex_unlock(ap->pub_mutex);
}

static void pub_clear(AudioPlayer *ap) {
    ffa_mutex_lock(ap->pub_mutex);
    for (int i = 0; i < ap->n_pubs; i++) au_media_info_release(ap->pubs[i].info);
    ap->n_pubs = 0;
    ffa_mutex_unlock(ap->pub_mutex);
}

void ff_publish_info(AudioPlayer *ap, const int32_t handle, const AuMediaInfo *info) {
    CHAOS("ff_publish_info");
    const AuMediaInfo *ref = media_info_retain(info);
    ffa_mutex_lock(ap->pub_mutex);
    TrackPub *p = pub_find(ap, handle);
    const AuMediaInfo *old = NULL;
    if (p) {
        old = p->info;
        p->info = ref;
        ref = NULL;
    }
    ffa_mutex_unlock(ap->pub_mutex);
    au_media_info_release(old);
    au_media_info_release(ref);
}

void ff_publish_gain(AudioPlayer *ap, const int32_t handle, const double gain_db) {
    CHAOS("ff_publish_gain");
    ffa_mutex_lock(ap->pub_mutex);
    TrackPub *p = pub_find(ap, handle);
    if (p) {
        p->gain_db = gain_db;
        p->gain_known = true;
    }
    ffa_mutex_unlock(ap->pub_mutex);
}

static TrackState *registry_find(AudioPlayer *ap, const int32_t handle) {
    for (int i = 0; i < ap->n_tracks; i++)
        if (ap->tracks[i]->handle == handle)
            return ap->tracks[i];
    return NULL;
}

static bool registry_add(AudioPlayer *ap, TrackState *t) {
    if (ap->n_tracks == ap->cap_tracks) {
        const int cap = ap->cap_tracks ? ap->cap_tracks * 2 : 8;
        TrackState **arr = av_realloc_array(ap->tracks, cap, sizeof(TrackState *));
        if (!arr) return false;
        ap->tracks = arr;
        ap->cap_tracks = cap;
    }
    ap->tracks[ap->n_tracks++] = t;
    pub_add(ap, t->handle);
    return true;
}

static void registry_remove(AudioPlayer *ap, const TrackState *t) {
    for (int i = 0; i < ap->n_tracks; i++) {
        if (ap->tracks[i] == t) {
            ap->tracks[i] = ap->tracks[--ap->n_tracks];
            pub_remove(ap, t->handle);
            return;
        }
    }
}

// Mark a track finished and report it. It is destroyed at the end of the control loop iteration,
// after the mixer events that may still reference it have been drained.
static void end_track(AudioPlayer *ap, TrackState *t, TrackEndReason reason) {
    CHAOS("end_track");
    if (!t || t->ended) return;
    if (reason == END_NATURAL && ffa_load(&t->had_error))
        reason = END_ERROR;
    t->ended = true;
    pub_remove(ap, t->handle); // ended: au_track_info() no longer knows it, before the event says so
    AuEvent ev = { .type = AU_EVENT_TRACK_ENDED, .handle = t->handle, .data.ended.reason = end_reason(reason) };
    char *message = NULL;
    if (reason == END_ERROR) {
        char text[sizeof(t->fail_text)];
        const int code = track_failure(t, text, sizeof(text));
        ev.data.ended.error = code ? code : AU_ERR_FILE;   // every failure site gives one; this is a safety net
        message = av_asprintf("%s", code ? text : "Playback failed");
    }
    note_add_owned(ev, message, NULL);
}

static void lock_mixer(AudioPlayer *ap);
static void tap_install(AudioPlayer *ap);
static void unlock_mixer(AudioPlayer *ap);

// Ended tracks are stopped here and freed once their worker has returned (MSG_TRACK_EXITED wakes the loop): the control
// thread never waits for a worker
static void destroy_ended_tracks(AudioPlayer *ap) {
    CHAOS("destroy_ended_tracks");
    for (int i = ap->n_tracks - 1; i >= 0; i--) {
        TrackState *t = ap->tracks[i];
        if (!t->ended) continue;
        lock_mixer(ap); // the audio callback moves tracks out of its slots
        const bool in_mixer = mixer_has_track(&ap->mixer, t);
        unlock_mixer(ap);
        if (in_mixer) continue;
        if (ap->n_dying == ap->cap_dying) {
            const int cap = ap->cap_dying ? ap->cap_dying * 2 : 8;
            TrackState **arr = av_realloc_array(ap->dying, cap, sizeof(TrackState *));
            if (!arr) { // out of memory: wait for this one now
                registry_remove(ap, t);
                track_destroy(t);
                continue;
            }
            ap->dying = arr;
            ap->cap_dying = cap;
        }
        registry_remove(ap, t);
        track_stop(t);
        ap->dying[ap->n_dying++] = t;
    }
    for (int i = ap->n_dying - 1; i >= 0; i--) {
        TrackState *t = ap->dying[i];
        if (!track_stopped(t)) continue;
        track_destroy(t); // its worker has returned: no wait
        ap->dying[i] = ap->dying[--ap->n_dying];
    }
}

//+-----------------------------------------------------+
//| Mixer slot helpers (control thread)                 |
//+-----------------------------------------------------+

// The output's lock: the device callback (the mixer) runs under it. A no-op while no output is open.
static void lock_mixer(AudioPlayer *ap) { ap->output->lock(ap); }
static void unlock_mixer(AudioPlayer *ap) { ap->output->unlock(ap); }

static void remove_from_mixer(AudioPlayer *ap, TrackState *t) {
    CHAOS("remove_from_mixer");
    Mixer *m = &ap->mixer;
    if (!t) return;
    if (m->current == t) { m->current = NULL; m->in_fade.active = false; }
    if (m->next == t) m->next = NULL;
    if (m->outgoing == t) { m->outgoing = NULL; m->out_fade.active = false; }
}

static void set_next_slot(AudioPlayer *ap, TrackState *t) {
    ap->mixer.next = t;
}

static void set_current_slot(AudioPlayer *ap, TrackState *t) {
    ap->mixer.current = t;
    ap->mixer.in_fade.active = false;
    if (t && ap->mixer.next == t) ap->mixer.next = NULL;
}

// Seconds and sampled curve of the fade into `incoming`: its own (au_play_options_set_fade_in()) or the configured one
static double fade_for(const TrackState *incoming, const AuFade *fallback, const FadeCurve *fallback_curve,
                       const FadeCurve **curve) {
    if (incoming && incoming->has_fade_in_override) {
        *curve = &incoming->fade_in_curve;
        return incoming->fade_in_override.seconds;
    }
    *curve = fallback_curve;
    return fallback->seconds;
}

static void publish_idle_status(AudioPlayer *ap) {
    ffa_mutex_lock(ap->status_mutex);
    ap->status = (StatusSnapshot){ .handle = 0, .position = -1, .duration = -1 };
    ffa_mutex_unlock(ap->status_mutex);
}

static void update_device_running(AudioPlayer *ap) {
    CHAOS("update_device_running");
    // The slots under the device lock: the callback moves next to current (gapless) and ends tracks by itself
    lock_mixer(ap);
    const Mixer *m = &ap->mixer;
    const bool want = m->current || m->next || m->outgoing;
    const bool idle = !m->current && !m->outgoing;
    unlock_mixer(ap);
    output_set_running(ap, want);
    if (idle) publish_idle_status(ap);
}

//+-----------------------------------------------------+
//| Commands                                            |
//+-----------------------------------------------------+

static TrackState *create_track(AudioPlayer *ap, const Msg *msg) {
    CHAOS("create_track");
    TrackState *t = track_create(ap, msg->handle, msg->str, msg->options);
    // Registered (and published for au_track_info()) before its worker runs: the worker publishes the file's details
    // as soon as it has them
    const bool registered = t && registry_add(ap, t);
    CHAOS("create_track: registered");
    if (!registered || track_start(t) < 0) {
        if (registered) registry_remove(ap, t);
        if (t) track_destroy(t); // never started: no wait
        ff_log(AU_LOG_FATAL, "Failed to create a track for '%s'", msg->str);
        // Registered, so allocated: the thread could not be started
        const AuEvent ev = { .type = AU_EVENT_TRACK_ENDED, .handle = msg->handle,
                             .data.ended = { AU_END_ERROR, registered ? AU_ERR_SDL : AU_ERR_NO_MEMORY, NULL } };
        note_add_owned(ev, av_asprintf("Failed to create a track for '%s'", msg->str), NULL);
        return NULL;
    }
    return t;
}

static void cmd_pause(AudioPlayer *ap, bool value);
static bool device_for_track(AudioPlayer *ap, TrackState *t);

static void cmd_play(AudioPlayer *ap, const Msg *msg) {
    CHAOS("cmd_play");
    TrackState *t = create_track(ap, msg);
    if (!t || !device_for_track(ap, t)) return;

    // Starting a track resumes a paused player
    if (ffa_load(&ap->paused))
        cmd_pause(ap, false);

    lock_mixer(ap);
    Mixer *m = &ap->mixer;
    TrackState *old = m->current;
    const FadeCurve *curve;
    const double seconds = fade_for(t, &ap->crossfade.on_play, &ap->play_curve, &curve);
    const bool faded = old && !ffa_load(&ap->paused) && mixer_start_transition(ap, old, t, seconds, curve);
    if (faded) old->fade_reason = END_SKIPPED;
    else {
        if (old) remove_from_mixer(ap, old);
        set_current_slot(ap, t);
    }
    unlock_mixer(ap);

    if (old && !faded) end_track(ap, old, END_SKIPPED);
    update_device_running(ap);
}

static void cmd_set_next(AudioPlayer *ap, const Msg *msg) {
    CHAOS("cmd_set_next");
    TrackState *t = create_track(ap, msg);
    if (!t || !device_for_track(ap, t)) return;

    lock_mixer(ap);
    Mixer *m = &ap->mixer;
    TrackState *old_next = m->next;
    if (old_next) remove_from_mixer(ap, old_next);
    const bool start_now = !m->current;
    if (start_now) set_current_slot(ap, t); // nothing playing: start right away
    else set_next_slot(ap, t);
    unlock_mixer(ap);

    if (start_now && ffa_load(&ap->paused)) {
        cmd_pause(ap, false);
        // au_get_status() says so too, unless a pause call came after this one was made
        if (msg->pause_state & 1) ffa_cas(&ap->pause_state, msg->pause_state, msg->pause_state & ~1);
    }

    if (old_next) end_track(ap, old_next, END_SKIPPED);
    update_device_running(ap);
}

static void cmd_skip(AudioPlayer *ap) {
    CHAOS("cmd_skip");
    lock_mixer(ap);
    Mixer *m = &ap->mixer;
    TrackState *cur = m->current, *next = m->next;
    const FadeCurve *curve;
    const double seconds = fade_for(next, &ap->crossfade.on_skip, &ap->skip_curve, &curve);
    const bool faded = cur && !ffa_load(&ap->paused) && mixer_start_transition(ap, cur, next, seconds, curve);
    if (faded) cur->fade_reason = END_SKIPPED;
    else {
        if (cur) remove_from_mixer(ap, cur);
        if (next) set_current_slot(ap, next);
    }
    unlock_mixer(ap);

    if (cur && !faded) end_track(ap, cur, END_SKIPPED);
    if (!cur && !next) ff_log(AU_LOG_WARNING, "No track to skip");
    update_device_running(ap);
}

static void cmd_clear_next(AudioPlayer *ap) {
    CHAOS("cmd_clear_next");
    lock_mixer(ap);
    TrackState *next = ap->mixer.next;
    if (next) {
        remove_from_mixer(ap, next);
        // Nothing is queued any more: the current track asks again near its end (only when something was removed,
        // so a callback that clears an empty queue does not get asked again and again)
        if (ap->mixer.current) ap->mixer.current->prepare_next_sent = false;
    }
    unlock_mixer(ap);
    if (next) end_track(ap, next, END_SKIPPED);
    update_device_running(ap);
}

static void cmd_stop(AudioPlayer *ap) {
    CHAOS("cmd_stop");
    TrackState *removed[3];
    int n_removed = 0;

    lock_mixer(ap);
    Mixer *m = &ap->mixer;
    TrackState *cur = m->current, *next = m->next;
    if (next) {
        remove_from_mixer(ap, next);
        removed[n_removed++] = next;
    }
    if (cur && !ffa_load(&ap->paused) &&
        mixer_start_transition(ap, cur, NULL, ap->crossfade.on_stop.seconds, &ap->stop_curve)) {
        // Fading out; a track that was already fading out is cut and reported through a mixer event
        cur->fade_reason = END_SKIPPED;
    }
    else {
        if (cur) {
            remove_from_mixer(ap, cur);
            removed[n_removed++] = cur;
        }
        if (m->outgoing) {
            removed[n_removed++] = m->outgoing;
            remove_from_mixer(ap, m->outgoing);
        }
    }
    unlock_mixer(ap);

    for (int i = 0; i < n_removed; i++)
        end_track(ap, removed[i], removed[i]->fade_reason ? removed[i]->fade_reason : END_SKIPPED);
    update_device_running(ap);
}

// au_get_status()'s paused, as an API call sets it (any thread)
static void pause_state_set(AudioPlayer *ap, const bool paused) {
    for (;;) {
        const int old = ffa_load(&ap->pause_state);
        const int next = (int)(((unsigned)old >> 1) + 1u) << 1 | (paused ? 1 : 0);
        if (ffa_cas(&ap->pause_state, old, next)) return;
    }
}

static void cmd_pause(AudioPlayer *ap, const bool value) {
    CHAOS("cmd_pause");
    if ((ffa_load(&ap->paused) != 0) == value) return;
    ffa_store(&ap->paused, value);
    lock_mixer(ap);
    mixer_set_pause(ap, value, ap->crossfade.on_pause.seconds, &ap->pause_curve);
    unlock_mixer(ap);
    update_device_running(ap);
}

static void cancel_outgoing(AudioPlayer *ap) {
    CHAOS("cancel_outgoing");
    lock_mixer(ap);
    TrackState *o = ap->mixer.outgoing;
    if (o) remove_from_mixer(ap, o);
    unlock_mixer(ap);
    if (o) end_track(ap, o, o->fade_reason ? o->fade_reason : END_SKIPPED);
}

static void cmd_seek(AudioPlayer *ap, const Msg *msg) {
    CHAOS("cmd_seek");
    // A seek always cuts: a running crossfade is finished immediately
    cancel_outgoing(ap);
    lock_mixer(ap);
    TrackState *cur = ap->mixer.current;
    ap->mixer.in_fade.active = false;
    unlock_mixer(ap);
    if (!cur) return;
    if (msg->type == CMD_SEEK) track_request_seek(cur, msg->d);
    else track_request_seek_percent(cur, msg->d);
}

static void cmd_set_loop(AudioPlayer *ap, const int loop_count) {
    ffa_store(&ap->loop_count, loop_count);
    lock_mixer(ap);
    TrackState *cur = ap->mixer.current, *next = ap->mixer.next;
    if (cur) ffa_store(&cur->loops_remaining, loop_count);
    if (next) ffa_store(&next->loops_remaining, loop_count);
    unlock_mixer(ap);
}

// The curves are sampled here, on the control thread: a custom curve is called now and never by the mixer
static void apply_crossfade_config(AudioPlayer *ap, const AuCrossfade *cfg) {
    ap->crossfade = *cfg;
    fade_curve_build(&ap->play_curve, &cfg->on_play);
    fade_curve_build(&ap->skip_curve, &cfg->on_skip);
    fade_curve_build(&ap->stop_curve, &cfg->on_stop);
    fade_curve_build(&ap->pause_curve, &cfg->on_pause);
    FadeCurve end_curve;
    fade_curve_build(&end_curve, &cfg->on_track_end);
    lock_mixer(ap);
    ap->mixer.end_fade = cfg->on_track_end;
    ap->mixer.end_curve = end_curve;
    ap->mixer.min_track_seconds = cfg->min_track_seconds;
    unlock_mixer(ap);
}

static TrackState *track_for_handle(AudioPlayer *ap, const int32_t handle) {
    if (handle) return registry_find(ap, handle);
    lock_mixer(ap);
    TrackState *cur = ap->mixer.current;
    unlock_mixer(ap);
    return cur;
}

// format_mutex held: replace one of the settings strings read by the workers ("" or NULL = none)
static void set_setting_string(char **slot, const char *value) {
    av_freep(slot);
    if (value && value[0]) *slot = av_strdup(value);
}

// Every live track rebuilds a graph before its next decoded frame: its convert graph (where the downmix, upmix and
// source filters are), or its user graph (track and global filters)
static void flag_live_tracks(AudioPlayer *ap, const bool convert_graph) {
    for (int i = 0; i < ap->n_tracks; i++) {
        TrackState *t = ap->tracks[i];
        if (!t->ended) ffa_store(convert_graph ? &t->filter_reconfigure : &t->user_filters_changed, 1);
    }
}

static void cmd_filters(AudioPlayer *ap, const Msg *msg) {
    CHAOS("cmd_filters");
    switch (msg->type) {
        case CMD_SET_GLOBAL_FILTERS:
        case CMD_SET_DOWNMIX:
        case CMD_SET_UPMIX:
        case CMD_SET_SOURCE_FILTERS:
            ffa_mutex_lock(ap->format_mutex);
            if (msg->type == CMD_SET_GLOBAL_FILTERS) set_setting_string(&ap->global_filters, msg->str);
            else if (msg->type == CMD_SET_SOURCE_FILTERS) set_setting_string(&ap->source_filters, msg->str);
            else if (msg->type == CMD_SET_DOWNMIX) {
                ap->downmix = (AU_DOWNMIX)msg->i64;
                set_setting_string(&ap->downmix_filters, msg->str);
            }
            else {
                ap->upmix = (AU_UPMIX)msg->i64;
                set_setting_string(&ap->upmix_filters, msg->str);
            }
            ffa_mutex_unlock(ap->format_mutex);
            flag_live_tracks(ap, msg->type != CMD_SET_GLOBAL_FILTERS);
            break;
        case CMD_UPDATE_TRACK_FILTERS: {
            TrackState *t = track_for_handle(ap, msg->handle);
            if (t && !t->ended) track_set_filters(t, msg->str);
            else ff_log(AU_LOG_WARNING, "au_set_track_filters: no track with handle %d", msg->handle);
            break;
        }
        case CMD_FILTER_COMMAND:
            for (int i = 0; i < ap->n_tracks; i++) {
                TrackState *t = ap->tracks[i];
                if (!t->ended && (!msg->handle || t->handle == msg->handle))
                    track_queue_filter_command(t, msg->str, msg->str2, msg->str3);
            }
            break;
        default:
            break;
    }
}

// Re-open the output. When the format changes, the tracks are re-synchronised by seeking them to
// where they are, which flushes audio decoded for the old format.
static int reopen_output(AudioPlayer *ap, const bool use_default, const char *name, const int index) {
    CHAOS("reopen_output");
    Mixer *m = &ap->mixer;
    const int old_rate = m->rate, old_channels = m->channels;
    const bool had_device = ap->device_open;

    lock_mixer(ap);
    TrackState *cur = m->current, *next = m->next;
    const double cur_pos = cur ? cur->position : 0;
    unlock_mixer(ap);

    output_close(ap);

    int ret = output_open(ap, use_default, name, index);
    if (ret == AU_ERR_NOTHING_TO_DO) return AU_OK;   // the backend opens it later by itself (OUTPUT_REOPEN)
    bool fell_back = false;
    if (ret < 0 && !use_default) {
        ff_log(AU_LOG_ERROR, "Failed to open audio device '%s', trying the default device", name ? name : "?");
        ret = output_open(ap, true, NULL, -1);
        if (ret >= 0) {
            fell_back = true;
            ap->use_default_device = true;
            av_freep(&ap->audio_device_name);
            ap->audio_device_index = -1;
        }
    }
    if (ret < 0) {
        ff_log(AU_LOG_ERROR, "Failed to open the default audio device");
        note_add_owned((AuEvent){ .type = AU_EVENT_DEVICE, .data.device = { .ok = false } },
                       name && !use_default ? av_strdup(name) : NULL, NULL);
        return ret;
    }

    if (had_device && (old_rate != m->rate || old_channels != m->channels)) {
        // The callback is not running (device just opened, paused): slots can be changed freely
        cancel_outgoing(ap);
        if (old_rate > 0 && m->in_fade.active) {
            m->in_fade.pos = m->in_fade.pos * m->rate / old_rate;
            m->in_fade.len = FFMAX(1, m->in_fade.len * m->rate / old_rate);
        }
        if (cur) {
            ffa_store(&cur->filter_reconfigure, 1);
            track_request_seek(cur, cur->started ? cur_pos : 0.0); // positions are track time
        }
        if (next) {
            ffa_store(&next->filter_reconfigure, 1);
            track_request_seek(next, 0.0);
        }
    }

    if (ap->tap_enabled) tap_install(ap); // for the new format
    note_add_owned((AuEvent){ .type = AU_EVENT_DEVICE,
                              .data.device = { .ok = true, .fell_back = fell_back, .sample_rate = m->rate,
                                               .channels = m->channels } },
                   av_strdup(ap->device_in_use ? ap->device_in_use : ""), NULL);
    update_device_running(ap);
    return AU_OK;
}

// The meter tap for the current output format (the first time a reader asks, and after every device change). Readers
// may be copying from the old buffer: tap_mutex keeps it until they are done.
static void tap_install(AudioPlayer *ap) {
    CHAOS("tap_install");
    const Mixer *m = &ap->mixer;
    ap->tap_enabled = true;
    if (m->rate <= 0 || m->channels <= 0) return;
    ffa_mutex_lock(ap->tap_mutex);
    MeterTap *tp = &ap->tap;
    if (tp->buf && tp->rate == m->rate && tp->channels == m->channels) {
        ffa_mutex_unlock(ap->tap_mutex);
        return;
    }
    const int64_t want = FFMAX((int64_t)m->rate / 2, 16384) + 4 * (int64_t)FFMAX(m->buf_frames, 1024);
    uint32_t frames = 1;
    while ((int64_t)frames < want) frames <<= 1;
    FfAtomic *buf = av_calloc((size_t)frames * (size_t)m->channels, sizeof(FfAtomic));
    if (!buf) ff_log(AU_LOG_ERROR, "No memory for the level meters");
    lock_mixer(ap);
    FfAtomic *old = tp->buf;
    tp->buf = buf;
    tp->frames = buf ? frames : 0;
    tp->channels = m->channels;
    tp->rate = m->rate;
    tp->gen++;
    ffa_store_relaxed(&tp->written, 0);
    ffa_store_relaxed(&tp->published, 0);
    unlock_mixer(ap);
    ffa_mutex_unlock(ap->tap_mutex);
    av_free(old);
}

void ff_request_tap(AudioPlayer *ap) {
    CHAOS("ff_request_tap");
    if (ffa_load(&ap->tap_requested) || !ffa_cas(&ap->tap_requested, 0, 1)) return;
    Msg *msg = msg_new(CMD_ENABLE_TAP);
    if (msg) msg_post(ap, msg);
}

// msg->str: the device's name, NULL = the system default
static int cmd_configure_device(AudioPlayer *ap, const Msg *msg) {
    CHAOS("cmd_configure_device");
    const bool use_default = !msg->str;
    if (ap->device_open) {
        if (use_default && ap->use_default_device)
            return AU_ERR_NOTHING_TO_DO;
        if (!use_default && !ap->use_default_device && ap->audio_device_name &&
            strcmp(ap->audio_device_name, msg->str) == 0)
            return AU_ERR_NOTHING_TO_DO;
    }

    av_freep(&ap->audio_device_name);
    ap->use_default_device = use_default;
    ap->audio_device_index = -1;
    if (!use_default && !(ap->audio_device_name = av_strdup(msg->str)))
        return AU_ERR_NO_MEMORY;
    if (!ap->device_open) return AU_OK; // only recorded: the device opens when it is needed (ensure_device())

    return reopen_output(ap, use_default, ap->audio_device_name, ap->audio_device_index);
}

static bool valid_output_format(const int channels, const int rate) {
    return channels >= 0 && channels <= 8 && (rate == 0 || (rate >= 8000 && rate <= 384000));
}

// A new requested output format: open the device again in it (the same device, or the default)
static int cmd_set_output_format(AudioPlayer *ap, const Msg *msg) {
    CHAOS("cmd_set_output_format");
    const int channels = (int)msg->i64, rate = (int)msg->d;
    if (ap->device_open && channels == ap->output_channels && rate == ap->output_sample_rate)
        return AU_ERR_NOTHING_TO_DO;
    ap->output_channels = channels;
    ap->output_sample_rate = rate;
    if (!ap->device_open) return AU_OK; // only recorded, as the device
    return reopen_output(ap, ap->use_default_device, ap->audio_device_name, ap->audio_device_index);
}

// The output device, opened with the device and format chosen so far if none is open yet: for the first track, and
// au_open_device(). The worker of a track created just before opens its file meanwhile and waits for the format
// (ensure_convert_graph()). AU_EVENT_DEVICE reports an open.
static int ensure_device(AudioPlayer *ap) {
    CHAOS("ensure_device");
    if (ap->device_open) return AU_OK;
    return reopen_output(ap, ap->use_default_device, ap->audio_device_name, ap->audio_device_index);
}

// A track that needs a device none could be opened for (AU_EVENT_DEVICE said so): it ends at once, as an error,
// instead of waiting for one. The next track tries again.
static bool device_for_track(AudioPlayer *ap, TrackState *t) {
    if (ensure_device(ap) >= 0) return true;
    char text[sizeof(t->fail_text)];
    snprintf(text, sizeof(text), "No output device could be opened for '%s'", t->filename);
    track_set_failure(t, AU_ERR_DEVICE, text);   // AU_EVENT_DEVICE (ok = false) has the details
    end_track(ap, t, END_ERROR);
    return false;
}

//+-----------------------------------------------------+
//| Track messages and mixer events                     |
//+-----------------------------------------------------+

// A play or queue command waits in the message queue (posted after the batch being handled was taken): the current
// track is about to get a successor, or be replaced. Asking the application for a next track now would make it queue
// one over the track it queued already. (Since 4.0 the device opens while the first track's file does, so a short
// first track can be open before an au_queue() right after its au_play() is handled.)
static bool track_command_pending(AudioPlayer *ap) {
    CHAOS("track_command_pending");
    ffa_mutex_lock(ap->msg_mutex);
    bool pending = false;
    for (const Msg *m = ap->msg_head; m && !pending; m = m->next)
        pending = m->type == CMD_PLAY || m->type == CMD_SET_NEXT;
    ffa_mutex_unlock(ap->msg_mutex);
    return pending;
}

// A track that was current has ended and nothing plays or waits after it: ask the application for the next one, unless
// it was asked already for this track (prepare-next before the end). Called from both ends of a track, whichever
// comes first: its failure message, or the mixer's end event.
static void ask_for_next_if_idle(AudioPlayer *ap, TrackState *t) {
    CHAOS("ask_for_next_if_idle");
    lock_mixer(ap);
    const bool idle = !ap->mixer.current && !ap->mixer.next;
    unlock_mixer(ap);
    if (idle && !t->prepare_next_sent) {
        t->prepare_next_sent = true;
        note_add((AuEvent){ .type = AU_EVENT_PREPARE_NEXT, .handle = 0 });
    }
}

static void msg_track_failed(AudioPlayer *ap, TrackState *t) {
    CHAOS("msg_track_failed");
    if (!t || t->ended) return;
    lock_mixer(ap);
    Mixer *m = &ap->mixer;
    const bool was_current = m->current == t;
    const bool was_next = m->next == t;
    remove_from_mixer(ap, t);
    if (was_current && m->next) set_current_slot(ap, m->next);
    TrackState *cur = m->current;
    const bool have_next = m->next != NULL;
    unlock_mixer(ap);

    end_track(ap, t, END_ERROR);

    // Give the application a chance to queue something else. A failed current track the mixer has let go of already
    // (it saw the end first) is in no slot any more: then its end event is skipped, so this is the only chance.
    if ((was_next || was_current) && !have_next) {
        t->prepare_next_sent = true;
        note_add((AuEvent){ .type = AU_EVENT_PREPARE_NEXT, .handle = cur ? cur->handle : 0 });
    }
    else if (!was_next && !was_current) ask_for_next_if_idle(ap, t);
    update_device_running(ap);
}

static void report_duration(TrackState *t) {
    const double d = track_duration(t);
    if (d < 0) return;
    if (!t->duration_reported || fabs(d - t->reported_duration) > 0.01) {
        t->duration_reported = true;
        t->reported_duration = d;
        note_add((AuEvent){ .type = AU_EVENT_DURATION, .handle = t->handle, .data.duration.seconds = d });
    }
}

// AU_EVENT_BUFFERING for a network track: on every change, and progress every 500 ms while it waits for data.
// Housekeeping reports every track; a track's start reports its own first, as the end of the wait comes before the
// start (the mixer only takes a track that is not buffering), but the control thread handles the mixer's events
// before housekeeping, so AU_EVENT_TRACK_STARTED came before the AU_EVENT_BUFFERING that ended the wait.
static void report_buffering(TrackState *t, const uint64_t now) {
    if (t->ended || !t->network) return;
    const int b = ffa_load(&t->buffering);
    if (b != t->buffering_reported || (b && now - t->buffering_note_ticks >= 500)) {
        note_add((AuEvent){ .type = AU_EVENT_BUFFERING, .handle = t->handle,
                            .data.buffering = { b != 0, ffa_load(&t->buffered_ms) / 1000.0 } });
        t->buffering_reported = b;
        t->buffering_note_ticks = now;
    }
}

// AU_EVENT_TRACK_OPENED, once per track. Normally from MSG_TRACK_OPENED; but the control thread handles the mixer's
// events before the messages it took with them, so when it wakes late (a busy machine: GitHub's macOS VMs) a track's
// MIX_EV_TRACK_STARTED can be handled before its MSG_TRACK_OPENED, and AU_EVENT_TRACK_STARTED went out first. A track
// only starts once it is open (the worker stores `opened` and publishes its details before decoding), so STARTED
// reports it first then.
static void report_opened(TrackState *t) {
    if (t->opened_reported) return;
    t->opened_reported = true;
    ffa_mutex_lock(t->seek_mutex);
    const AuEvent opened = { .type = AU_EVENT_TRACK_OPENED, .handle = t->handle,
                             .data.opened = { track_duration(t), t->live, t->info ? t->info->seekable : false } };
    ffa_mutex_unlock(t->seek_mutex);
    note_add(opened);
    report_duration(t);
}

static void handle_track_msg(AudioPlayer *ap, const Msg *msg) {
    CHAOS("handle_track_msg");
    TrackState *t = registry_find(ap, msg->handle);
    if (!t || t->ended) return;

    switch (msg->type) {
        case MSG_TRACK_OPENED:
            report_opened(t);
            break;
        case MSG_TRACK_FAILED:
            msg_track_failed(ap, t);
            break;
        case MSG_TRACK_DEMUX_EOF: {
            // Fallback for tracks whose duration is unknown
            lock_mixer(ap);
            const bool is_current_alone = ap->mixer.current == t && !ap->mixer.next;
            unlock_mixer(ap);
            if (is_current_alone && !t->prepare_next_sent && ffa_load(&t->loops_remaining) == 0
                && !track_command_pending(ap)) {
                t->prepare_next_sent = true;
                note_add((AuEvent){ .type = AU_EVENT_PREPARE_NEXT, .handle = t->handle });
            }
            break;
        }
        case MSG_TRACK_SEEKED:
            t->prepare_next_sent = false; // after a seek back, the end comes again
            note_add((AuEvent){ .type = AU_EVENT_RESTARTED, .handle = t->handle,
                                .data.restarted = { msg->d, false, ffa_load(&t->loops_remaining) } });
            break;
        default:
            break;
    }
}

static void process_mixer_events(AudioPlayer *ap) {
    CHAOS("process_mixer_events");
    MixerEvent events[MIXER_EVENT_CAPACITY];
    lock_mixer(ap);
    const int n = ap->mixer.n_events;
    memcpy(events, ap->mixer.events, (size_t)n * sizeof(MixerEvent));
    ap->mixer.n_events = 0;
    const bool overflowed = ap->mixer.events_overflowed;
    ap->mixer.events_overflowed = false;
    unlock_mixer(ap);

    for (int i = 0; i < n; i++) {
        MixerEvent *e = &events[i];
        TrackState *t = e->track;
        if (t->ended) continue;
        switch (e->type) {
            case MIX_EV_TRACK_STARTED:
                report_opened(t);                     // its MSG_TRACK_OPENED may not have been handled yet
                report_buffering(t, ffa_ticks_ms());  // and the end of its wait for data, from housekeeping
                note_add((AuEvent){ .type = AU_EVENT_TRACK_STARTED, .handle = t->handle });
                break;
            case MIX_EV_TRACK_LOOPED:
                note_add((AuEvent){ .type = AU_EVENT_RESTARTED, .handle = t->handle,
                                    .data.restarted = { e->position, true, ffa_load(&t->loops_remaining) } });
                break;
            case MIX_EV_TRACK_ENDED: {
                end_track(ap, t, END_NATURAL);
                // The application may never have been asked for the next track: one that failed before it opened
                // (its failure message can come after this), or one too short for the usual warning
                ask_for_next_if_idle(ap, t);
                break;
            }
            case MIX_EV_FADE_DONE:
                end_track(ap, t, t->fade_reason ? t->fade_reason : END_SKIPPED);
                break;
        }
    }

    // Safety net: any live track that is no longer in a slot has left the mixer
    if (overflowed || n > 0) {
        lock_mixer(ap);
        for (int i = 0; i < ap->n_tracks; i++) {
            TrackState *t = ap->tracks[i];
            if (!t->ended && !mixer_has_track(&ap->mixer, t)) {
                unlock_mixer(ap);
                end_track(ap, t, END_NATURAL);
                lock_mixer(ap);
            }
        }
        unlock_mixer(ap);
    }

    if (n > 0) update_device_running(ap);
}

#define DEVICE_POLL_MS 2000

static void free_device_list(char **list, const int n) {
    for (int i = 0; i < n; i++) av_free(list[i]);
    av_free(list);
}

// The output devices' names, as the backend lists them
typedef struct NameList {
    char **names;
    int n, cap;
    bool failed;
} NameList;

static void name_list_add(void *ctx, const char *name) {
    NameList *l = ctx;
    if (l->failed) return;
    if (l->n == l->cap) {
        const int cap = l->cap ? l->cap * 2 : 8;
        char **grown = av_realloc_array(l->names, (size_t)cap, sizeof(char *));
        if (!grown) { l->failed = true; return; }
        l->names = grown;
        l->cap = cap;
    }
    if (!(l->names[l->n] = av_strdup(name))) { l->failed = true; return; }
    l->n++;
}

// Compare the output devices with the last known list; notify the application when they differ.
// Comparing (instead of trusting the events) also ignores the "added" events SDL sends for every
// device at start-up.
static void check_device_list(AudioPlayer *ap) {
    CHAOS("check_device_list");
    ap->devices_checked_at = ffa_ticks_ms();
    NameList l = {0};
    if (ap->output->list_devices(name_list_add, &l) < 0 || l.failed) {
        free_device_list(l.names, l.n);
        return;
    }
    const int n = l.n;
    char **list = l.names;

    bool same = n == ap->n_known_devices;
    for (int i = 0; same && i < n; i++)
        same = list[i] && ap->known_devices[i] && !strcmp(list[i], ap->known_devices[i]);

    const bool had_list = ap->devices_checked_once;
    ap->devices_checked_once = true;
    if (same) {
        free_device_list(list, n);
        return;
    }
    free_device_list(ap->known_devices, ap->n_known_devices);
    ap->known_devices = list;
    ap->n_known_devices = n;
    if (had_list) {
        ff_log(AU_LOG_INFO, "Audio output devices changed (%d now)", n);
        note_add((AuEvent){ .type = AU_EVENT_DEVICES_CHANGED });
    }
}


static void housekeeping(AudioPlayer *ap) {
    CHAOS("housekeeping");
    lock_mixer(ap);
    TrackState *cur = ap->mixer.current;
    const bool have_next = ap->mixer.next != NULL;
    const double pos = cur ? cur->position : 0;
    unlock_mixer(ap);

    if (cur && !have_next && !cur->prepare_next_sent && ffa_load_acquire(&cur->opened)
        && ffa_load(&cur->loops_remaining) == 0) {
        const double end = track_duration(cur); // positions count from 0, so the track ends at its duration
        const double lead = ap->prepare_next_seconds + FFMAX(0.0, ap->crossfade.on_track_end.seconds);
        ffa_mutex_lock(ap->format_mutex);
        const double speed = ap->speed > 0 ? ap->speed : 1.0;
        ffa_mutex_unlock(ap->format_mutex);
        // lead is wall clock time; with a command pending, the next round asks if it is still needed
        if (end >= 0 && (end - pos) / speed <= lead && !track_command_pending(ap)) {
            cur->prepare_next_sent = true;
            note_add((AuEvent){ .type = AU_EVENT_PREPARE_NEXT, .handle = cur->handle });
        }
    }

    // "Now playing" changes that playback has reached
    for (int i = 0; i < ap->n_tracks; i++) {
        TrackState *t = ap->tracks[i];
        if (t->ended) continue;
        lock_mixer(ap);
        const bool playing = t->started;
        const double at = t->play_clock;
        unlock_mixer(ap);
        if (!playing) continue;
        for (StreamMeta *m; (m = track_take_stream_meta(t, at));) {
            note_add_owned((AuEvent){ .type = AU_EVENT_STREAM_METADATA, .handle = t->handle }, m->title, m->artist);
            m->title = m->artist = NULL;   // owned by the note now
            track_free_stream_meta(m);
        }
    }

    // Network tracks waiting for data: every change, and progress every 500 ms while it lasts
    const uint64_t now = ffa_ticks_ms();
    for (int i = 0; i < ap->n_tracks; i++) report_buffering(ap->tracks[i], now);

    // Devices coming and going, as the backend saw them
    const int device_news = ap->output->poll(ap);
    const bool check_devices = (device_news & OUTPUT_DEVICES_CHANGED) != 0;
    if ((device_news & OUTPUT_DEVICE_LOST) && ap->device_open) {
        ff_log(AU_LOG_WARNING, "Audio device removed, switching to the default device");
        ap->use_default_device = true;
        av_freep(&ap->audio_device_name);
        ap->audio_device_index = -1;
        reopen_output(ap, true, NULL, -1);
    }
    // The output should be open in another format (a render in a new format, the default device's new format)
    if (device_news & OUTPUT_REOPEN)
        reopen_output(ap, ap->use_default_device, ap->audio_device_name, ap->audio_device_index);
    else if ((device_news & OUTPUT_RENAMED) && ap->device_open) {
        // SDL3 moved the system default to other hardware by itself, in the same format: the new name
        const Mixer *m = &ap->mixer;
        ffa_mutex_lock(ap->format_mutex);
        char *name = av_strdup(ap->device_in_use ? ap->device_in_use : "");
        ffa_mutex_unlock(ap->format_mutex);
        ff_log(AU_LOG_INFO, "The system default audio device is now '%s'", name ? name : "?");
        note_add_owned((AuEvent){ .type = AU_EVENT_DEVICE,
                                  .data.device = { .ok = true, .sample_rate = m->rate, .channels = m->channels } },
                       name, NULL);
    }
    // SDL2 only reports the removal of the open device, so the list is also compared every few seconds
    if (check_devices || ffa_ticks_ms() - ap->devices_checked_at >= DEVICE_POLL_MS)
        check_device_list(ap);
}

//+-----------------------------------------------------+
//| Control thread                                      |
//+-----------------------------------------------------+

static void finish_sync(Msg *msg) {
    if (msg->done) ffa_sem_post(msg->done);
}

static bool handle_msg(AudioPlayer *ap, Msg *msg) {
    CHAOS("handle_msg");
    switch (msg->type) {
        case CMD_PLAY:             cmd_play(ap, msg); break;
        case CMD_SET_NEXT:         cmd_set_next(ap, msg); break;
        case CMD_SKIP:             cmd_skip(ap); break;
        case CMD_CLEAR_NEXT:       cmd_clear_next(ap); break;
        case CMD_STOP:             cmd_stop(ap); break;
        case CMD_PAUSE:            cmd_pause(ap, msg->b); break;
        case CMD_SEEK:
        case CMD_SEEK_PERCENT:     cmd_seek(ap, msg); break;
        case CMD_SET_LOOP:         cmd_set_loop(ap, (int)msg->i64); break;
        case CMD_SET_CROSSFADE:    apply_crossfade_config(ap, &msg->crossfade); break;
        case CMD_SET_GLOBAL_FILTERS:
        case CMD_SET_DOWNMIX:
        case CMD_SET_UPMIX:
        case CMD_SET_SOURCE_FILTERS:
        case CMD_UPDATE_TRACK_FILTERS:
        case CMD_FILTER_COMMAND:   cmd_filters(ap, msg); break;
        case CMD_CONFIGURE_DEVICE: cmd_configure_device(ap, msg); break;
        case CMD_OPEN_DEVICE:      ensure_device(ap); break;
        case CMD_SET_OUTPUT_FORMAT: cmd_set_output_format(ap, msg); break;
        case CMD_ENABLE_TAP:       tap_install(ap); break;
        case CMD_SET_PREPARE_NEXT: ap->prepare_next_seconds = msg->d; break;
        case CMD_GAIN_CACHE_CHANGED:
            for (int i = 0; i < ap->n_tracks; i++) {
                TrackState *t = ap->tracks[i];
                if (!t->ended && (!msg->str || strcmp(t->filename, msg->str) == 0)) {
                    track_update_gain(t, true); // a value that arrives while playing fades in slowly
                }
            }
            break;
        case CMD_SET_REPLAYGAIN:
            ffa_mutex_lock(ap->format_mutex);
            ap->replaygain = msg->replaygain;
            ffa_mutex_unlock(ap->format_mutex);
            for (int i = 0; i < ap->n_tracks; i++)
                if (!ap->tracks[i]->ended)
                    track_update_gain(ap->tracks[i], false);
            break;
        case CMD_SYNC:             break;   // kept by the control loop until a round leaves nothing waiting
        case CMD_SHUTDOWN:         return false;
        case MSG_LOG:
            note_add_owned((AuEvent){ .type = AU_EVENT_LOG,
                                      .data.log = { (AU_LOG_LEVEL)msg->level, NULL, msg->request } }, msg->str, NULL);
            msg->str = NULL;
            break;
        case MSG_TRACK_OPENED:
        case MSG_TRACK_FAILED:
        case MSG_TRACK_DEMUX_EOF:
        case MSG_TRACK_SEEKED:     handle_track_msg(ap, msg); break;
        case MSG_TRACK_EXITED:     break; // reaped at the end of this loop iteration
    }
    return true;
}

static void shutdown_tracks(AudioPlayer *ap) {
    CHAOS("shutdown_tracks");
    lock_mixer(ap);
    Mixer *m = &ap->mixer;
    for (int i = 0; i < ap->n_tracks; i++)
        remove_from_mixer(ap, ap->tracks[i]);
    m->current = m->next = m->outgoing = NULL;
    m->n_events = 0;
    unlock_mixer(ap);
    output_close(ap);
    for (int i = 0; i < ap->n_tracks; i++)
        track_stop(ap->tracks[i]);
    for (int i = 0; i < ap->n_tracks; i++)
        track_destroy(ap->tracks[i]);
    ap->n_tracks = 0;
    pub_clear(ap);
    for (int i = 0; i < ap->n_dying; i++)
        track_destroy(ap->dying[i]);
    ap->n_dying = 0;
}

static int control_thread(void *arg) {
    ff_thread_use_c_locale();
    AudioPlayer *ap = arg;
    Msg *shutdown_msg = NULL;
    // Recognising itself is what lets callbacks call the API inline: the thread records its own id, and au_init()
    // waits for it (an id read from the creating side could be missing when a callback first runs)
    ap->control_thread_id = ffa_thread_self();
    in_control_thread = true;
    ffa_sem_post(ap->started_sem);
    Msg *syncs = NULL;   // CMD_SYNC requests waiting for a round in which the callbacks posted nothing

    while (!shutdown_msg) {
        ffa_sem_wait_ms(ap->wake_sem, ap->n_tracks || ap->n_dying ? CONTROL_PLAYING_MS : CONTROL_IDLE_MS);
        CHAOS("control_thread woke");   // a late wake: messages and mixer events pile up (tests/test_races.c)
        ffa_mutex_lock(ap->msg_mutex);
        Msg *list = ap->msg_head;
        ap->msg_head = ap->msg_tail = NULL;
        ffa_mutex_unlock(ap->msg_mutex);
        ap->control_posted = false;

        process_mixer_events(ap);

        while (list) {
            Msg *msg = list;
            list = list->next;
            if (shutdown_msg) {
                // Commands after shutdown are dropped
                finish_sync(msg);
                msg_free(msg);
                continue;
            }
            if (msg->type == CMD_SYNC) {
                msg->next = syncs;
                syncs = msg;
                continue;
            }
            if (!handle_msg(ap, msg)) {
                shutdown_msg = msg;
                continue;
            }
            msg_free(msg);
            // Run callbacks between messages so they always see a consistent state
            process_mixer_events(ap);
            dispatch_notes(ap);
        }

        if (!shutdown_msg) {
            housekeeping(ap);
            process_mixer_events(ap);
            dispatch_notes(ap);
            destroy_ended_tracks(ap);
        }
        if (syncs) {
            // Everything posted before a sync came before it in the queue and is handled. Done unless this round's
            // callbacks posted something (an au_queue() in reply to PREPARE_NEXT): the next round handles that and
            // answers. Messages from other threads (log lines, say) do not hold a sync back.
            if (!ap->control_posted || shutdown_msg) {
                if (shutdown_msg) ffa_store(&ap->shutting_down, 1);
                while (syncs) {
                    Msg *m = syncs;
                    syncs = m->next;
                    finish_sync(m);
                    msg_free(m);
                }
            }
        }
    }

    ffa_store(&ap->shutting_down, 1);
    shutdown_tracks(ap);
    dispatch_notes(ap); // frees pending notes without calling back
    av_freep(&notes.items);
    notes.n = notes.cap = 0;
    finish_sync(shutdown_msg);
    msg_free(shutdown_msg);
    ap->output->thread_done();   // after the last backend call (shutdown_tracks() closed the device)
    return 0;
}

//+-----------------------------------------------------+
//| Public API: lifetime                                |
//+-----------------------------------------------------+

// Everything a player owns, once none of its threads runs: the end of au_shutdown(), and every failure of au_init()
// (where some of it was never made: NULL is fine everywhere)
static void player_free(AudioPlayer *ap) {
    for (Msg *m = ap->msg_head; m;) {   // what came after the shutdown, or a cache update during a failed start
        Msg *n = m->next;
        finish_sync(m);
        msg_free(m);
        m = n;
    }
    av_free(ap->tracks);
    av_free(ap->dying);
    av_free(ap->pubs);
    av_free(ap->audio_device_name);
    av_free(ap->device_in_use);
    free_device_list(ap->known_devices, ap->n_known_devices);
    av_free(ap->global_filters);
    av_free(ap->downmix_filters);
    av_free(ap->upmix_filters);
    av_free(ap->source_filters);
    av_channel_layout_uninit(&ap->audio_target.ch_layout);
    ring_storage_free_all(ap); // the tracks gave their storage back when they were destroyed
    av_free(ap->tap.buf);      // the device is closed: nothing writes it
    ffa_mutex_destroy(ap->msg_mutex);
    ffa_sem_destroy(ap->wake_sem);
    ffa_mutex_destroy(ap->format_mutex);
    ffa_cond_destroy(ap->format_cond);
    ffa_mutex_destroy(ap->status_mutex);
    ffa_mutex_destroy(ap->ring_pool_mutex);
    ffa_sem_destroy(ap->started_sem);
    ffa_mutex_destroy(ap->pub_mutex);
    ffa_mutex_destroy(ap->tap_mutex);
    av_free(ap);
}

// A log message before the control thread runs (au_init() failing): straight to the application
static void early_log(const AuEventFn on_event, void *user_data, const char *message) {
    const AuEvent e = { .type = AU_EVENT_LOG, .data.log = { AU_LOG_FATAL, message, 0 } };
    if (on_event) on_event(&e, user_data);
    else events_push(&e);
}

//+-----------------------------------------------------+
//| Hints                                               |
//+-----------------------------------------------------+

// Options fixed for a player's lifetime, set before au_init() (process-wide, kept across players, as SDL's hints)
static bool hint_output_application = false;   // AU_HINT_OUTPUT; under the lifecycle lock

int au_set_hint(const char *name, const char *value) {
    if (!name) return AU_ERR_INVALID_ARGUMENT;
    if (strcmp(name, AU_HINT_OUTPUT) != 0) return AU_ERR_INVALID_ARGUMENT;
    bool application;
    if (!value || strcmp(value, "device") == 0) application = false;
    else if (strcmp(value, "application") == 0) application = true;
    else return AU_ERR_INVALID_ARGUMENT;
    FfMutex *lock = lifecycle_mutex();
    if (!lock) return AU_ERR_NO_MEMORY;
    ffa_mutex_lock(lock);
    const bool running = audio_player != NULL;
    if (!running) hint_output_application = application;
    ffa_mutex_unlock(lock);
    return running ? AU_ERR_ALREADY_INITIALIZED : AU_OK;
}

// The output the hints ask for; NULL when this build has none of that kind
static const OutputBackend *chosen_output(void) {
    FfMutex *lock = lifecycle_mutex();
    ffa_mutex_lock(lock);
    const bool application = hint_output_application;
    ffa_mutex_unlock(lock);
    if (application) return &output_app;
#if defined(FFAUDIO_HAVE_SDL3)
    return &output_sdl3;
#elif defined(FFAUDIO_HAVE_SDL2)
    return &output_sdl2;
#else
    return NULL;
#endif
}

int au_init(const char *app_name, const AuEventFn on_event, void *user_data) {
    if (audio_player) return AU_ERR_ALREADY_INITIALIZED;
    const OutputBackend *output = chosen_output();
    if (!output) {
        events_open();   // a polling application can read why
        early_log(on_event, user_data, "This build of ffaudio has no audio device output (built without SDL): set "
                                       "AU_HINT_OUTPUT to \"application\" and take the audio with au_render()");
        return AU_ERR_UNSUPPORTED;
    }

    AudioPlayer *ap = av_mallocz(sizeof(AudioPlayer));
    if (!ap) return AU_ERR_NO_MEMORY;
    int fail_code = AU_ERR_SDL;
    ap->output = output;   // first: lock_mixer() goes through it
    ap->saved_log_level = av_log_get_level();

    // The defaults of the settings: each has a setter
    const float volume = 1.0f;
    atomic_set_float(&ap->volume, volume);
    ap->prepare_next_seconds = DEFAULT_PREPARE_NEXT_SECONDS;
    ap->downmix = AU_DOWNMIX_FULL_LEVEL;
    ap->speed = 1.0;
    ap->keep_pitch = true;
    ap->audio_device_index = -1;
    ap->use_default_device = true;
    ap->user_data = user_data;
    ap->on_event = on_event;
    events_open(); // first: early_log() hands a polling application the reason a failed au_init() failed
    ap->audio_target.fmt = AV_SAMPLE_FMT_NONE;
    ap->mixer.pause_gain = 1.0f;
    ap->mixer.pause_to = 1.0f;
    ap->mixer.vol_gain = volume;
    fade_curve_build(&ap->mixer.linear_curve, NULL);
    const AuCrossfade no_fades = {0};
    apply_crossfade_config(ap, &no_fades); // no device yet: lock_mixer() does nothing

    ap->msg_mutex = ffa_mutex_create();
    ap->wake_sem = ffa_sem_create(0);
    ap->format_mutex = ffa_mutex_create();
    ap->format_cond = ffa_cond_create();
    ap->status_mutex = ffa_mutex_create();
    ap->ring_pool_mutex = ffa_mutex_create();
    ap->started_sem = ffa_sem_create(0);
    ap->pub_mutex = ffa_mutex_create();
    ap->tap_mutex = ffa_mutex_create();
    if (!ap->tap_mutex || !ap->pub_mutex || !ap->msg_mutex || !ap->wake_sem || !ap->format_mutex || !ap->format_cond || !ap->status_mutex ||
        !ap->ring_pool_mutex || !ap->started_sem)
        goto fail_sync;
    publish_idle_status(ap);

    // Only FFmpeg's errors from here on; its log callback is ffaudio's once the player runs (below), so a failure
    // until then has nothing to undo but this
    av_log_set_level(AV_LOG_ERROR);

    char why[256] = "";
    if ((fail_code = ap->output->init(ap, app_name, why, sizeof(why))) < 0) {
        early_log(on_event, user_data, why[0] ? why : au_result_string(fail_code));
        goto fail_sync;
    }

    ap->use_soxr = filtergraph_soxr_available();
    // Filter graphs run audio in small chunks; FFmpeg's default (a thread pool per graph, one thread per core) gave
    // every track up to 3 x 12 idle threads
    ap->filter_nbthreads = 1;
    avformat_network_init();

    FfMutex *lock = lifecycle_mutex();
    ffa_mutex_lock(lock);
    audio_player = ap;
    ffa_mutex_unlock(lock);
    ap->control_thread = ffa_thread_create(control_thread, "ffa_control", ap);
    if (!ap->control_thread) {
        early_log(on_event, user_data, "Could not start the control thread");
        ffa_mutex_lock(lock);
        audio_player = NULL;
        ffa_mutex_unlock(lock);
        avformat_network_deinit(); // a cache update's message, if one came meanwhile, is freed with the player
        ap->output->quit(ap);
        fail_code = AU_ERR_SDL;
        goto fail_sync;
    }
    ffa_sem_wait(ap->started_sem); // control_thread_id is set
    av_log_set_callback(ffmpeg_log);   // FFmpeg's messages come as AU_EVENT_LOG (until au_shutdown())
    // No device yet: the first track (or au_open_device()) opens it, with the settings made until then

    const char *driver = ap->output->driver();
    ff_log(AU_LOG_INFO, "ffaudio %s initialized (output: %s, audio driver: %s, resampler: %s)", au_get_version(),
           ap->output->name, driver ? driver : "none", ap->use_soxr ? "soxr" : "swr");
    return AU_OK;

fail_sync:
    av_log_set_level(ap->saved_log_level);
    player_free(ap);
    return fail_code;
}

int au_shutdown(void) {
    CHAOS("au_shutdown");
    AudioPlayer *ap = audio_player;
    if (!ap) return AU_ERR_NOT_INITIALIZED;
    if (on_control_thread(ap)) {
        ff_log(AU_LOG_ERROR, "au_shutdown() must not be called from a callback");
        return AU_ERR_WRONG_THREAD;
    }

    Msg *m = msg_new(CMD_SHUTDOWN);
    FfSem *done = ffa_sem_create(0);
    if (m && done) {
        m->done = done;
        msg_post(ap, m);
        ffa_sem_wait(done);
    }
    else {
        msg_free(m);
    }
    ffa_sem_destroy(done);
    ffa_thread_join(ap->control_thread);
    ap->output->quit(ap);   // the device watch has returned (it may look at the player)

    av_log_set_callback(av_log_default_callback); // the player's threads have ended (other threads: see ff_log())
    // The level au_init() found, unless the application chose another one meanwhile
    if (av_log_get_level() == AV_LOG_ERROR) av_log_set_level(ap->saved_log_level);
    FfMutex *lock = lifecycle_mutex();
    ffa_mutex_lock(lock);
    audio_player = NULL;
    ffa_mutex_unlock(lock);
    player_free(ap);

    avformat_network_deinit();
    events_close();
    return AU_OK;
}

int au_set_device(const char *name) {
    AudioPlayer *ap = audio_player;
    if (!ap) return AU_ERR_NOT_INITIALIZED;
    if (ap->output == &output_app) return AU_ERR_UNSUPPORTED;
    if (name && !name[0]) return AU_ERR_INVALID_ARGUMENT;
    ffa_fetch_add(&ap->request_count, 1);

    Msg *m = msg_new(CMD_CONFIGURE_DEVICE);
    if (!m) return AU_ERR_NO_MEMORY;
    if (name && !(m->str = av_strdup(name))) { msg_free(m); return AU_ERR_NO_MEMORY; }
    msg_post(ap, m);
    return AU_OK;
}

int au_open_device(void) {
    AudioPlayer *ap = audio_player;
    if (!ap) return AU_ERR_NOT_INITIALIZED;
    if (ap->output == &output_app) return AU_ERR_UNSUPPORTED;   // the first render opens it, in its format
    Msg *m = msg_new(CMD_OPEN_DEVICE);
    if (!m) return AU_ERR_NO_MEMORY;
    msg_post(ap, m);
    return AU_OK;
}

char **au_list_devices(int *count) {
    if (count) *count = 0;
    if (!count || !audio_player) return NULL;

    NameList l = {0};
    if (audio_player->output->list_devices(name_list_add, &l) <= 0 || l.failed) {
        free_device_list(l.names, l.n);
        return NULL;
    }
    // Freed with free() (au_free_devices()), not av_free()
    char **devices = calloc((size_t)l.n, sizeof(char *));
    for (int i = 0; devices && i < l.n; i++) {
        if (!(devices[i] = strdup(l.names[i]))) {
            for (int j = 0; j < i; j++) free(devices[j]);
            free(devices);
            devices = NULL;
        }
    }
    const int n = l.n;
    free_device_list(l.names, l.n);
    if (devices) *count = n;
    return devices;
}

void au_free_devices(char **devices, const int total) {
    if (!devices) return;
    for (int i = 0; i < total; i++) free(devices[i]);
    free(devices);
}

int au_get_device_name(char *buf, const size_t size) {
    AudioPlayer *ap = audio_player;
    if (!buf || !size) return AU_ERR_INVALID_ARGUMENT;
    if (!ap) return AU_ERR_NOT_INITIALIZED;
    ffa_mutex_lock(ap->format_mutex);
    const char *name = ap->device_in_use ? ap->device_in_use : "";
    const size_t len = strlen(name);
    const int ret = len < size ? (int)len : AU_ERR_INVALID_ARGUMENT;
    if (len < size) memcpy(buf, name, len + 1);
    ffa_mutex_unlock(ap->format_mutex);
    return ret;
}

//+-----------------------------------------------------+
//| Public API: playback                                |
//+-----------------------------------------------------+

static int32_t post_track_command(const MsgType type, const char *filename, const AuPlayOptions *options) {
    AudioPlayer *ap = audio_player;
    if (!ap) return AU_ERR_NOT_INITIALIZED;
    if (!filename || !filename[0]) return AU_ERR_INVALID_ARGUMENT;
    ffa_fetch_add(&ap->request_count, 1);

    Msg *m = msg_new(type);
    bool failed = false;
    if (!m || !(m->str = av_strdup(filename)) || (m->options = play_options_clone(options, &failed), failed)) {
        msg_free(m);
        return AU_ERR_NO_MEMORY;
    }
    m->pause_state = ffa_load(&ap->pause_state);
    m->handle = ffa_fetch_add(&ap->handle_count, 1) + 1;
    const int32_t handle = m->handle;
    msg_post(ap, m);
    return handle;
}

int32_t au_play(const char *path, const AuPlayOptions *options) {
    CHAOS("au_play");
    const int32_t handle = post_track_command(CMD_PLAY, path, options);
    if (handle > 0) pause_state_set(audio_player, false); // playing unpauses
    return handle;
}

int32_t au_queue(const char *path, const AuPlayOptions *options) {
    CHAOS("au_queue");
    return post_track_command(CMD_SET_NEXT, path, options);
}

static int post_simple(const MsgType type, const int64_t i64, const double d, const bool b) {
    CHAOS("post_simple");
    AudioPlayer *ap = audio_player;
    if (!ap) return AU_ERR_NOT_INITIALIZED;
    ffa_fetch_add(&ap->request_count, 1);
    Msg *m = msg_new(type);
    if (!m) return AU_ERR_NO_MEMORY;
    m->i64 = i64;
    m->d = d;
    m->b = b;
    msg_post(ap, m);
    return AU_OK;
}

int au_skip(void) { return post_simple(CMD_SKIP, 0, 0, false); }

int au_clear_queue(void) { return post_simple(CMD_CLEAR_NEXT, 0, 0, false); }

int au_stop(void) { return post_simple(CMD_STOP, 0, 0, false); }

int au_pause(const bool paused) {
    AudioPlayer *ap = audio_player;
    if (!ap) return AU_ERR_NOT_INITIALIZED;
    pause_state_set(ap, paused);
    return post_simple(CMD_PAUSE, 0, 0, paused);
}

int au_seek(const double seconds) {
    if (!audio_player) return AU_ERR_NOT_INITIALIZED;
    if (!isfinite(seconds) || seconds < 0) return AU_ERR_INVALID_ARGUMENT;
    return post_simple(CMD_SEEK, 0, seconds, false);
}

int au_seek_fraction(const double fraction) {
    if (!audio_player) return AU_ERR_NOT_INITIALIZED;
    if (!(fraction >= 0.0 && fraction <= 1.0)) return AU_ERR_INVALID_ARGUMENT;
    return post_simple(CMD_SEEK_PERCENT, 0, fraction * 100.0, false);
}

int au_set_speed(const double speed, const bool keep_pitch) {
    AudioPlayer *ap = audio_player;
    if (!ap) return AU_ERR_NOT_INITIALIZED;
    if (!isfinite(speed) || speed < 0.25 || speed > 4.0) return AU_ERR_INVALID_ARGUMENT;
    ffa_fetch_add(&ap->request_count, 1);
    // The workers pick the change up before their next decoded frame
    ffa_mutex_lock(ap->format_mutex);
    if (ap->speed != speed || ap->keep_pitch != keep_pitch) {
        ap->speed = speed;
        ap->keep_pitch = keep_pitch;
        ap->speed_gen++;
    }
    ffa_mutex_unlock(ap->format_mutex);
    return AU_OK;
}

int au_set_crossfade(const AuCrossfade *config) {
    AudioPlayer *ap = audio_player;
    if (!ap) return AU_ERR_NOT_INITIALIZED;
    if (config && (!ff_fade_valid(&config->on_track_end) || !ff_fade_valid(&config->on_skip)
                   || !ff_fade_valid(&config->on_play) || !ff_fade_valid(&config->on_stop)
                   || !ff_fade_valid(&config->on_pause)))
        return AU_ERR_INVALID_ARGUMENT;
    ffa_fetch_add(&ap->request_count, 1);
    Msg *m = msg_new(CMD_SET_CROSSFADE);
    if (!m) return AU_ERR_NO_MEMORY;
    if (config) m->crossfade = *config;
    msg_post(ap, m);
    return AU_OK;
}

//+-----------------------------------------------------+
//| Public API: filters                                 |
//+-----------------------------------------------------+

int au_validate_filters(const char *filters) {
    AudioPlayer *ap = audio_player;
    if (!filters || !filters[0]) return AU_OK;

    int rate = 48000;
    AVChannelLayout layout = AV_CHANNEL_LAYOUT_STEREO;
    if (ap) {
        ffa_mutex_lock(ap->format_mutex);
        if (ap->output_ready) {
            rate = ap->audio_target.freq;
            av_channel_layout_copy(&layout, &ap->audio_target.ch_layout);
        }
        ffa_mutex_unlock(ap->format_mutex);
    }
    FilterChain c = {0};
    const FfLocale saved = ff_c_locale_begin(); // parsed on the caller's thread
    const int ret = build_user_graph(&c, filters, NULL, rate, &layout, 0);
    ff_c_locale_end(saved);
    free_filter_chain(&c);
    av_channel_layout_uninit(&layout);
    return ret < 0 ? AU_ERR_INVALID_ARGUMENT : AU_OK;
}

static int post_filter_msg(const MsgType type, const int32_t handle, const char *s1, const char *s2, const char *s3) {
    AudioPlayer *ap = audio_player;
    if (!ap) return AU_ERR_NOT_INITIALIZED;
    ffa_fetch_add(&ap->request_count, 1);
    Msg *m = msg_new(type);
    if (!m) return AU_ERR_NO_MEMORY;
    m->handle = handle;
    if ((s1 && !(m->str = av_strdup(s1))) || (s2 && !(m->str2 = av_strdup(s2))) || (s3 && !(m->str3 = av_strdup(s3)))) {
        msg_free(m);
        return AU_ERR_NO_MEMORY;
    }
    msg_post(ap, m);
    return AU_OK;
}

int au_set_filters(const char *filters) {
    if (!audio_player) return AU_ERR_NOT_INITIALIZED;
    if (au_validate_filters(filters) != AU_OK) {
        ff_log(AU_LOG_ERROR, "au_set_filters: invalid filters \"%s\"", filters);
        return AU_ERR_INVALID_ARGUMENT;
    }
    return post_filter_msg(CMD_SET_GLOBAL_FILTERS, 0, filters, NULL, NULL);
}

int au_set_track_filters(const int32_t handle, const char *filters) {
    if (!audio_player) return AU_ERR_NOT_INITIALIZED;
    if (handle < 0) return AU_ERR_INVALID_ARGUMENT;
    if (au_validate_filters(filters) != AU_OK) {
        ff_log(AU_LOG_ERROR, "au_set_track_filters: invalid filters \"%s\"", filters);
        return AU_ERR_INVALID_ARGUMENT;
    }
    return post_filter_msg(CMD_UPDATE_TRACK_FILTERS, handle, filters, NULL, NULL);
}

//+-----------------------------------------------------+
//| Public API: ReplayGain, track info                  |
//+-----------------------------------------------------+

int au_set_replaygain(const AuReplayGainSettings *config) {
    AudioPlayer *ap = audio_player;
    if (!ap) return AU_ERR_NOT_INITIALIZED;
    AuReplayGainSettings cfg;
    memset(&cfg, 0, sizeof(cfg));
    if (config) {
        cfg = *config;
        if (cfg.mode != AU_REPLAYGAIN_OFF && cfg.mode != AU_REPLAYGAIN_TRACK && cfg.mode != AU_REPLAYGAIN_ALBUM)
            return AU_ERR_INVALID_ARGUMENT;
        if (!isfinite(cfg.preamp_db) || cfg.preamp_db < -15 || cfg.preamp_db > 15) return AU_ERR_INVALID_ARGUMENT;
        if (!isfinite(cfg.fallback_gain_db) || cfg.fallback_gain_db < -30 || cfg.fallback_gain_db > 15)
            return AU_ERR_INVALID_ARGUMENT;
        if (isnan(cfg.measure_wait_seconds) || cfg.measure_wait_seconds > 10) return AU_ERR_INVALID_ARGUMENT;
    }
    ffa_fetch_add(&ap->request_count, 1);
    Msg *m = msg_new(CMD_SET_REPLAYGAIN);
    if (!m) return AU_ERR_NO_MEMORY;
    m->replaygain = cfg;
    msg_post(ap, m);
    return AU_OK;
}

// handle 0 = the current track (the audible one, from the status). Called before taking pub_mutex, which is held
// alone (docs/threading.md).
static int32_t resolve_handle(AudioPlayer *ap, const int32_t handle) {
    if (handle != 0) return handle;
    ffa_mutex_lock(ap->status_mutex);
    const int32_t h = ap->status.handle;
    ffa_mutex_unlock(ap->status_mutex);
    return h;
}

const AuMediaInfo *au_track_info(const int32_t handle) {
    CHAOS("au_track_info");
    AudioPlayer *ap = audio_player;
    if (!ap || handle < 0) return NULL;
    const int32_t h = resolve_handle(ap, handle);
    if (!h) return NULL;
    ffa_mutex_lock(ap->pub_mutex);
    const TrackPub *p = pub_find(ap, h);
    const AuMediaInfo *ref = p ? media_info_retain(p->info) : NULL;
    ffa_mutex_unlock(ap->pub_mutex);
    return ref;
}

int au_track_gain_db(const int32_t handle, double *out_db) {
    CHAOS("au_track_gain_db");
    AudioPlayer *ap = audio_player;
    if (!ap) return AU_ERR_NOT_INITIALIZED;
    if (handle < 0 || !out_db) return AU_ERR_INVALID_ARGUMENT;
    const int32_t h = resolve_handle(ap, handle);
    if (!h) return AU_ERR_NOTHING_TO_DO;
    ffa_mutex_lock(ap->pub_mutex);
    const TrackPub *p = pub_find(ap, h);
    const bool known = p && p->gain_known && p->info;
    if (known) *out_db = p->gain_db;
    ffa_mutex_unlock(ap->pub_mutex);
    return known ? AU_OK : AU_ERR_NOTHING_TO_DO;
}

int au_set_downmix(const AU_DOWNMIX mode, const char *custom_filters) {
    if (!audio_player) return AU_ERR_NOT_INITIALIZED;
    if (mode != AU_DOWNMIX_FULL_LEVEL && mode != AU_DOWNMIX_NORMALIZED && mode != AU_DOWNMIX_CUSTOM)
        return AU_ERR_INVALID_ARGUMENT;
    if (mode == AU_DOWNMIX_CUSTOM) {
        const int ret = validate_downmix_filters(custom_filters);
        if (ret < 0) {
            ff_log(AU_LOG_ERROR, "au_set_downmix: invalid custom downmix \"%s\": %s",
                   custom_filters ? custom_filters : "", av_err2str(ret));
            return AU_ERR_INVALID_ARGUMENT;
        }
    }
    AudioPlayer *ap = audio_player;
    ffa_fetch_add(&ap->request_count, 1);
    Msg *m = msg_new(CMD_SET_DOWNMIX);
    if (!m) return AU_ERR_NO_MEMORY;
    m->i64 = mode;
    if (mode == AU_DOWNMIX_CUSTOM && !(m->str = av_strdup(custom_filters))) {
        msg_free(m);
        return AU_ERR_NO_MEMORY;
    }
    msg_post(ap, m);
    return AU_OK;
}

int au_set_source_filters(const char *filters) {
    if (!audio_player) return AU_ERR_NOT_INITIALIZED;
    const int ret = validate_source_filters(filters);
    if (ret < 0) {
        ff_log(AU_LOG_ERROR, "au_set_source_filters: invalid filters \"%s\": %s", filters, av_err2str(ret));
        return AU_ERR_INVALID_ARGUMENT;
    }
    AudioPlayer *ap = audio_player;
    ffa_fetch_add(&ap->request_count, 1);
    Msg *m = msg_new(CMD_SET_SOURCE_FILTERS);
    if (!m) return AU_ERR_NO_MEMORY;
    if (filters && filters[0] && !(m->str = av_strdup(filters))) {
        msg_free(m);
        return AU_ERR_NO_MEMORY;
    }
    msg_post(ap, m);
    return AU_OK;
}

int au_set_upmix(const AU_UPMIX mode, const char *custom_filters) {
    if (!audio_player) return AU_ERR_NOT_INITIALIZED;
    if (mode != AU_UPMIX_NONE && mode != AU_UPMIX_SURROUND && mode != AU_UPMIX_CUSTOM) return AU_ERR_INVALID_ARGUMENT;
    if (mode == AU_UPMIX_SURROUND && !avfilter_get_by_name("surround")) return AU_ERR_UNSUPPORTED;
    if (mode == AU_UPMIX_CUSTOM) {
        const int ret = validate_upmix_filters(custom_filters);
        if (ret < 0) {
            ff_log(AU_LOG_ERROR, "au_set_upmix: invalid custom upmix \"%s\": %s",
                   custom_filters ? custom_filters : "", av_err2str(ret));
            return AU_ERR_INVALID_ARGUMENT;
        }
    }
    AudioPlayer *ap = audio_player;
    ffa_fetch_add(&ap->request_count, 1);
    Msg *m = msg_new(CMD_SET_UPMIX);
    if (!m) return AU_ERR_NO_MEMORY;
    m->i64 = mode;
    if (mode == AU_UPMIX_CUSTOM && !(m->str = av_strdup(custom_filters))) {
        msg_free(m);
        return AU_ERR_NO_MEMORY;
    }
    msg_post(ap, m);
    return AU_OK;
}

int au_send_filter_command(const int32_t handle, const char *target, const char *command, const char *arg) {
    if (!target || !command || handle < 0) return AU_ERR_INVALID_ARGUMENT;
    return post_filter_msg(CMD_FILTER_COMMAND, handle, target, command, arg);
}

//+-----------------------------------------------------+
//| Public API: volume, looping, status                 |
//+-----------------------------------------------------+

int au_set_volume(const float gain) {
    AudioPlayer *ap = audio_player;
    if (!ap) return AU_ERR_NOT_INITIALIZED;
    if (!(gain >= 0.0f && gain <= 2.0f)) return AU_ERR_INVALID_ARGUMENT;
    ffa_fetch_add(&ap->request_count, 1);
    atomic_set_float(&ap->volume, gain);
    return AU_OK;
}

int au_set_muted(const bool muted) {
    AudioPlayer *ap = audio_player;
    if (!ap) return AU_ERR_NOT_INITIALIZED;
    ffa_fetch_add(&ap->request_count, 1);
    ffa_store(&ap->muted, muted);
    return AU_OK;
}

int au_set_output_format(const int channels, const int sample_rate) {
    AudioPlayer *ap = audio_player;
    if (!ap) return AU_ERR_NOT_INITIALIZED;
    if (ap->output == &output_app) return AU_ERR_UNSUPPORTED;   // the format comes with each render
    if (!valid_output_format(channels, sample_rate)) return AU_ERR_INVALID_ARGUMENT;
    return post_simple(CMD_SET_OUTPUT_FORMAT, channels, sample_rate, false);   // the rate travels in d
}

int au_set_prepare_next(const double seconds) {
    if (!audio_player) return AU_ERR_NOT_INITIALIZED;
    if (!(seconds > 0) || !isfinite(seconds)) return AU_ERR_INVALID_ARGUMENT;
    return post_simple(CMD_SET_PREPARE_NEXT, 0, seconds, false);
}

int au_set_loop_count(const int count) {
    AudioPlayer *ap = audio_player;
    if (!ap) return AU_ERR_NOT_INITIALIZED;
    if (count < -1) return AU_ERR_INVALID_ARGUMENT;
    ffa_store(&ap->loop_count, count);   // as last set; the command applies it to the tracks
    return post_simple(CMD_SET_LOOP, count, 0, false);
}

static StatusSnapshot read_status(AudioPlayer *ap) {
    CHAOS("read_status");
    ffa_mutex_lock(ap->status_mutex);
    const StatusSnapshot s = ap->status;
    ffa_mutex_unlock(ap->status_mutex);
    return s;
}

// The position as heard: the snapshot has the last sample rendered, whose block plays during the next period and is
// heard `latency` later (SDL: one more period). Between renders the position moves on with the wall clock.
static double audible_position(const StatusSnapshot *s) {
    if (!s->handle || s->position < 0) return -1;
    if (!s->advancing) return s->position;
    const double period = s->period;
    const double speed = s->speed > 0 ? s->speed : 1.0;
    if (!s->interpolate) return FFMAX(0.0, s->position - s->latency * speed);
    const double now = ffa_now_seconds();
    const double elapsed = FFMIN(FFMAX(now - s->callback_time, 0.0), period);
    return FFMAX(0.0, s->position + (elapsed - period - s->latency) * speed);
}

void au_get_status(AuStatus *out) {
    CHAOS("au_get_status");
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->position = out->duration = -1;
    out->volume = 1.0f;
    out->speed = 1.0;
    out->keep_pitch = true;
    AudioPlayer *ap = audio_player;
    if (!ap) return;

    const StatusSnapshot s = read_status(ap);
    out->handle = s.handle;
    out->position = audible_position(&s);
    out->duration = s.handle ? s.duration : -1;
    out->buffering = s.handle && s.buffering;
    out->paused = (ffa_load(&ap->pause_state) & 1) != 0;
    out->muted = ffa_load(&ap->muted) != 0;
    out->volume = atomic_get_float(&ap->volume);
    out->loop_count = ffa_load(&ap->loop_count);
    ffa_mutex_lock(ap->format_mutex);
    out->speed = ap->speed;
    out->keep_pitch = ap->keep_pitch;
    if (ap->output_ready) {
        out->sample_rate = ap->audio_target.freq;
        out->channels = ap->audio_target.ch_layout.nb_channels;
    }
    ffa_mutex_unlock(ap->format_mutex);
}

void au_wait_loop(void) {
    // au_shutdown() on another thread clears audio_player under the lifecycle lock before it frees the player, so a
    // player read under that lock is still alive
    FfMutex *lock = lifecycle_mutex();
    for (;;) {
        ffa_mutex_lock(lock);
        const AudioPlayer *ap = audio_player;
        const bool done = !ap || ffa_load(&ap->shutting_down);
        ffa_mutex_unlock(lock);
        if (done) return;
        ffa_sleep_ms(10);
    }
}

const char *au_result_string(const int result) {
    switch ((AU_RESULT)result) {
        case AU_OK:                      return "success";
        case AU_ERR_NOT_INITIALIZED:     return "the player is not initialized";
        case AU_ERR_INVALID_ARGUMENT:    return "invalid argument";
        case AU_ERR_ALREADY_INITIALIZED: return "the player is already initialized";
        case AU_ERR_NO_MEMORY:           return "out of memory";
        case AU_ERR_SDL:                 return "SDL or system error";
        case AU_ERR_DEVICE:              return "no output device could be opened";
        case AU_ERR_WRONG_THREAD:        return "not allowed on this thread";
        case AU_ERR_NOTHING_TO_DO:       return "nothing to do";
        case AU_ERR_FILE:                return "the file could not be read";
        case AU_ERR_CANCELLED:           return "cancelled";
        case AU_ERR_UNSUPPORTED:         return "not supported";
        case AU_ERR_NOT_SAVED:           return "not saved to the cache file";
    }
    return "unknown result";
}

const char *au_get_version(void) {
#define FFA_STR2(x) #x
#define FFA_STR(x) FFA_STR2(x)
    return FFA_STR(FFAUDIO_VERSION_MAJOR) "." FFA_STR(FFAUDIO_VERSION_MINOR) "." FFA_STR(FFAUDIO_VERSION_PATCH);
}
