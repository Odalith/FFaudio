/*
 * Copyright (c) 2026 Odalith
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
 * The application output (AU_HINT_OUTPUT "application", since 4.3): no device. The application takes the mix with
 * au_render() (real time, from its own audio callback) or au_render_offline() (as fast as decoding goes). Either call
 * runs the mixer (mixer_render()) on the application's thread, under this backend's lock, which the control thread
 * takes for slot changes like a device lock.
 *
 * The format is the render call's: a call in a format the output is not open in records it (atomics, and a wake-up
 * of the control thread: no allocation on the audio thread); the control thread's poll() sees it and opens the
 * output in it (reopen_output(), so tracks follow as on a device change). Until then a real-time call renders
 * silence and an offline one waits.
 *
 * Offline rendering is deterministic: before each call, and every RENDER_GRID frames, the control thread finishes a
 * round in which its callbacks posted nothing (CMD_SYNC: commands posted before, and what callbacks did in reply, are
 * applied); then every track in a mixer slot has the chunk decoded, or has ended or left (track_offline_ready()).
 * Track workers wake a waiting renderer (output_audio_ready()); the renderer wakes the workers whose audio it took,
 * since their waits for room assume real-time playback (ring_wait_room()).
 */

#include "output.h"
#include "track.h"
#include "once.h"
#include "chaos.h"
#include <string.h>

#define RENDER_GRID 1024            // offline chunks start at multiples of this in the output: the same whatever the
                                    // application's buffer sizes
#define APP_PERIOD_FRAMES 1024      // the mixer's scratch buffers

// One player at a time. The locks and semaphore are made once and kept for the process: lock_mixer() may run before
// init() (au_init() sets up the mixer first) and a stray render after au_shutdown() must not find them freed.
static FfOnce made = FF_ONCE_INIT;
static FfMutex *lock;               // the mixer lock (lock_mixer()): renders, and the control thread's slot changes
static bool running;                // under lock: render (set_running(); after open, so the buffers exist)
static int open_rate, open_channels;// under lock: the format the output is open in, 0 = closed
static FfAtomic want;               // the format renders ask for: channels << 20 | rate, 0 = none yet
static FfAtomic rendering;          // 1 while a thread renders (one at a time)
static FfAtomic latency_bits;       // au_set_render_latency(), a float (atomic_get_float())
static int64_t rendered;            // the renderer's: frames rendered offline (for RENDER_GRID)

// Track workers -> a waiting offline render
static FfMutex *wait_mutex;
static FfCond *audio_cond;
static FfAtomic audio_seq;          // bumped for every chunk of decoded audio, end of stream or exit
static FfAtomic waiting;            // 1 while au_render_offline() waits for audio
static FfSem *sync_sem;             // CMD_SYNC's semaphore, the renderer's

static void make_sync(void) {
    lock = ffa_mutex_create_pi();
    wait_mutex = ffa_mutex_create();
    audio_cond = ffa_cond_create();
    sync_sem = ffa_sem_create(0);
}

static bool valid_format(const int channels, const int rate) {
    return channels >= 1 && channels <= 8 && rate >= 8000 && rate <= 384000;
}

//+-----------------------------------------------------+
//| Backend                                             |
//+-----------------------------------------------------+

static int app_init(AudioPlayer *ap, const char *app_name, char *err, const size_t err_size) {
    (void)ap;
    (void)app_name;
    ff_once(&made, make_sync);
    if (!lock || !wait_mutex || !audio_cond || !sync_sem) {
        snprintf(err, err_size, "No memory for the application output");
        return AU_ERR_NO_MEMORY;
    }
    running = false;
    open_rate = open_channels = 0;
    rendered = 0;
    ffa_store(&want, 0);
    ffa_store(&rendering, 0);
    ffa_store(&waiting, 0);
    atomic_set_float(&latency_bits, 0.0f);
    return AU_OK;
}

static void app_quit(AudioPlayer *ap) {
    (void)ap;   // the locks stay (make_sync())
}

static int app_open(AudioPlayer *ap, const bool use_default, const char *name, const int index, const int channels,
                    const int rate, OutputOpened *got) {
    (void)ap; (void)use_default; (void)name; (void)index; (void)channels; (void)rate;
    const int w = ffa_load(&want);
    if (!w) return AU_ERR_NOTHING_TO_DO;   // no render yet: the first one opens the output (poll())
    got->channels = w >> 20;
    got->rate = w & 0xFFFFF;
    got->format = OUT_F32;
    got->period_frames = APP_PERIOD_FRAMES;
    got->name = av_strdup("");
    if (!got->name) return AU_ERR_NO_MEMORY;
    ffa_mutex_lock(lock);
    open_rate = got->rate;
    open_channels = got->channels;
    ffa_mutex_unlock(lock);
    return AU_OK;
}

static void app_close(AudioPlayer *ap) {
    (void)ap;
    ffa_mutex_lock(lock);   // a render in progress finishes first
    running = false;
    open_rate = open_channels = 0;
    ffa_mutex_unlock(lock);
}

static void app_set_running(AudioPlayer *ap, const bool on) {
    (void)ap;
    ffa_mutex_lock(lock);
    running = on;
    ffa_mutex_unlock(lock);
}

static void app_lock(AudioPlayer *ap) {
    (void)ap;
    ff_once(&made, make_sync);   // au_init() sets up the mixer before init()
    ffa_mutex_lock(lock);
}
static void app_unlock(AudioPlayer *ap) { (void)ap; ffa_mutex_unlock(lock); }

static int app_list_devices(void (*add)(void *ctx, const char *name), void *ctx) {
    (void)add; (void)ctx;
    return 0;
}

static int app_poll(AudioPlayer *ap) {
    (void)ap;
    const int w = ffa_load(&want);
    if (!w) return 0;
    ffa_mutex_lock(lock);
    const bool differs = (w >> 20) != open_channels || (w & 0xFFFFF) != open_rate;
    ffa_mutex_unlock(lock);
    return differs ? OUTPUT_REOPEN : 0;
}

static const char *app_driver(void) { return "application"; }
static void app_thread_done(void) {}

static void app_audio_ready(AudioPlayer *ap) {
    (void)ap;
    ffa_fetch_add(&audio_seq, 1);
    if (ffa_load(&waiting)) {
        ffa_mutex_lock(wait_mutex);
        ffa_cond_broadcast(audio_cond);
        ffa_mutex_unlock(wait_mutex);
    }
}

const OutputBackend output_app = {
    .name = "application",
    .init = app_init,
    .quit = app_quit,
    .open = app_open,
    .close = app_close,
    .set_running = app_set_running,
    .lock = app_lock,
    .unlock = app_unlock,
    .list_devices = app_list_devices,
    .poll = app_poll,
    .driver = app_driver,
    .thread_done = app_thread_done,
    .audio_ready = app_audio_ready,
};

//+-----------------------------------------------------+
//| Rendering                                           |
//+-----------------------------------------------------+

// The format a render asks for: recorded, and the control thread woken when it is new
static void request_format(AudioPlayer *ap, const int channels, const int rate) {
    const int w = channels << 20 | rate;
    if (ffa_exchange(&want, w) != w) ffa_sem_post(ap->wake_sem);   // never blocks
}

static int begin_render(AudioPlayer *ap, const float *out, const int frames, const int channels, const int rate) {
    if (!ap) return AU_ERR_NOT_INITIALIZED;
    if (ap->output != &output_app) return AU_ERR_UNSUPPORTED;
    if (frames < 0 || (frames > 0 && !out) || !valid_format(channels, rate)) return AU_ERR_INVALID_ARGUMENT;
    if (ffa_exchange(&rendering, 1)) return AU_ERR_WRONG_THREAD;
    request_format(ap, channels, rate);
    return AU_OK;
}

// The render's lock, as SDL takes its device lock around the callback: the control thread holds it only for slot
// changes (no allocation, no waiting under it), so a real-time render waits for those at most
static void take_render_lock(void) { ffa_mutex_lock(lock); }

/* RT-BEGIN: runs on the application's audio callback (docs/threading.md, "Real-time rules"; scripts/dev/rt_lint.sh) */
int au_render(float *out, const int frames, const int channels, const int sample_rate) {
    CHAOS_RT("au_render");
    AudioPlayer *ap = ff_player();
    const int ret = begin_render(ap, out, frames, channels, sample_rate);
    if (ret < 0) return ret;
    take_render_lock();
    if (running && open_rate == sample_rate && open_channels == channels)
        mixer_render(ap, (uint8_t *)out, frames, atomic_get_float(&latency_bits), true);
    else
        memset(out, 0, (size_t)frames * (size_t)channels * sizeof(float));   // nothing plays, or the format changes
    ffa_mutex_unlock(lock);
    ffa_store(&rendering, 0);
    return frames;
}
/* RT-END */

static bool nothing_plays(const Mixer *m) {
    return !running || m->frozen || (!m->current && !m->next && !m->outgoing);
}

// Lock held: every track in a slot can give `frames` (or has ended, or left)
static bool slots_ready(const Mixer *m, const int frames) {
    TrackState *const slots[3] = { m->current, m->outgoing, m->next };
    for (int i = 0; i < 3; i++)
        if (slots[i] && !track_offline_ready(slots[i], frames, m->rate, m->channels)) return false;
    return true;
}

int au_render_offline(float *out, const int frames, const int channels, const int sample_rate) {
    CHAOS("au_render_offline");
    AudioPlayer *ap = ff_player();
    if (ap && ff_on_control_thread(ap)) return AU_ERR_WRONG_THREAD;   // it waits for the control thread
    const int ret = begin_render(ap, out, frames, channels, sample_rate);
    if (ret < 0) return ret;
    const float latency = atomic_get_float(&latency_bits);
    Mixer *m = &ap->mixer;
    int done = 0;
    while (done < frames) {
        // The control thread catches up: commands before this call (and replies to its events) are applied
        if (ff_control_sync(ap, sync_sem) < 0) break;
        ffa_mutex_lock(lock);
        if (open_rate != sample_rate || open_channels != channels || nothing_plays(m)) {
            ffa_mutex_unlock(lock);
            break;
        }
        const int n = (int)FFMIN((int64_t)(frames - done), RENDER_GRID - rendered % RENDER_GRID);
        bool gone = false;
        while (!slots_ready(m, n)) {
            // Wait for the decoders (or a track's end or failure); a chunk of audio they write wakes this
            const int32_t seq = ffa_load(&audio_seq);
            ffa_store(&waiting, 1);
            ffa_mutex_unlock(lock);
            ffa_mutex_lock(wait_mutex);
            if (ffa_load(&audio_seq) == seq) ffa_cond_wait_ms(audio_cond, wait_mutex, 20);
            ffa_mutex_unlock(wait_mutex);
            ffa_store(&waiting, 0);
            ffa_mutex_lock(lock);
            if (open_rate != sample_rate || open_channels != channels || nothing_plays(m)) { gone = true; break; }
        }
        if (gone) {
            ffa_mutex_unlock(lock);
            continue;   // a stop, a failure or a format change: catch up with the control thread again
        }
        TrackState *const slots[3] = { m->current, m->outgoing, m->next };
        const int audible = mixer_render(ap, (uint8_t *)(out + (size_t)done * channels), n, latency, false);
        const bool idle = !m->current && !m->next && !m->outgoing;
        // Their waits for room assume real-time playback: wake the decoders whose audio was taken (ring_mutex is a
        // leaf; taken under the mixer lock, as the tracks can not go away while they are in a slot)
        for (int i = 0; i < 3; i++)
            if (slots[i]) track_wake_producer(slots[i]);
        ffa_mutex_unlock(lock);
        rendered += n;
        if (idle && audible < n) {   // the last track ended in this chunk
            done += audible;
            break;
        }
        done += n;
    }
    if (done < frames) memset(out + (size_t)done * channels, 0, (size_t)(frames - done) * (size_t)channels * sizeof(float));
    ffa_store(&rendering, 0);
    return done;
}

int au_set_render_latency(const double seconds) {
    AudioPlayer *ap = ff_player();
    if (!ap) return AU_ERR_NOT_INITIALIZED;
    if (ap->output != &output_app) return AU_ERR_UNSUPPORTED;
    if (!(seconds >= 0 && seconds <= 10)) return AU_ERR_INVALID_ARGUMENT;
    atomic_set_float(&latency_bits, (float)seconds);
    return AU_OK;
}
