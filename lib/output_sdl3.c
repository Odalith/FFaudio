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
 * The SDL3 output (output.h, since 4.3): an SDL audio stream bound to a device (SDL_OpenAudioDeviceStream()); its
 * callback renders exactly what the device asks for. SDL holds the stream's lock during the callback, and lock() takes
 * it too.
 *
 * The stream's input is the device's own format (F32, S16, S32 or U8, so the mixer converts and dithers as with SDL2;
 * its rate and channels unless au_set_output_format() forced them): SDL then passes the audio through instead of
 * converting it. SDL3 moves the default device to new hardware by itself; poll() notices a new name (AU_EVENT_DEVICE)
 * or a new format (opened again in it, so soxr resamples instead of SDL). A chosen device that leaves the list is
 * replaced by the default, as with SDL2.
 *
 * Release builds link SDL3 in statically with its symbols hidden (FFAUDIO_SDL3_STATIC): a private SDL. A build on a
 * shared SDL3 checks on Linux that its SDL calls reach SDL3: SDL3's symbols are versioned and SDL2's are not, so an
 * application that links SDL2 can capture calls of the same name (SDL_Init, SDL_OpenAudioDevice, ...).
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   // dladdr()
#endif

#include "output.h"
#include "chaos.h"
#include <SDL3/SDL.h>
#if defined(__linux__) && !defined(FFAUDIO_SDL3_STATIC)
#include <dlfcn.h>
#endif

// One player at a time
static SDL_AudioStream *stream;     // control thread opens and closes it
static SDL_AudioSpec open_spec;     // the stream's input format
static bool open_default;           // the system default is open (SDL moves it to other hardware itself)
static bool open_forced;            // channels or rate came from au_set_output_format()
static char *open_name;             // av_malloc'd: the chosen device's name, or the default's current name
static uint8_t *render_buf;         // the callback's: the mixer's output before SDL_PutAudioStreamData()
static int render_buf_frames;
static FfAtomic device_events;      // the event watch: an output device was added or removed
static FfAtomic format_events;      // the event watch: a device's format changed
static uint64_t checked_at;         // control thread: the last look at the open device (every 2 s at least)

static bool format_supported(const SDL_AudioFormat f) {
    return f == SDL_AUDIO_F32 || f == SDL_AUDIO_S16 || f == SDL_AUDIO_S32 || f == SDL_AUDIO_U8;
}

static OutputFormat output_format(const SDL_AudioFormat f) {
    if (f == SDL_AUDIO_S16) return OUT_S16;
    if (f == SDL_AUDIO_S32) return OUT_S32;
    if (f == SDL_AUDIO_U8) return OUT_U8;
    return OUT_F32;
}

/* RT-BEGIN: runs on the audio callback (docs/threading.md, "Real-time rules"; scripts/dev/rt_lint.sh) */
static void SDLCALL stream_callback(void *opaque, SDL_AudioStream *s, const int additional, const int total) {
    (void)total;
    AudioPlayer *ap = opaque;
    const Mixer *m = &ap->mixer;
    const int frame_bytes = m->channels * m->bytes_per_sample;
    if (frame_bytes <= 0 || additional <= 0 || !render_buf) return;
    int frames = (additional + frame_bytes - 1) / frame_bytes;
    while (frames > 0) {
        const int n = FFMIN(frames, render_buf_frames);
        mixer_render(ap, render_buf, n, -1.0, true);   // heard a buffer later (as with SDL2)
        SDL_PutAudioStreamData(s, render_buf, n * frame_bytes);
        frames -= n;
    }
}
/* RT-END */

// SDL calls this for every event added to its queue, on the thread that adds it: it only looks (the events stay for
// an application that shares this SDL)
static bool SDLCALL device_event_watch(void *userdata, SDL_Event *e) {
    CHAOS("device_event_watch");
    (void)userdata;
    if ((e->type == SDL_EVENT_AUDIO_DEVICE_ADDED || e->type == SDL_EVENT_AUDIO_DEVICE_REMOVED) && !e->adevice.recording)
        ffa_store(&device_events, 1);
    else if (e->type == SDL_EVENT_AUDIO_DEVICE_FORMAT_CHANGED && !e->adevice.recording)
        ffa_store(&format_events, 1);
    return true;
}

// A shared SDL3 on Linux: do SDL's functions resolve to SDL3? (An application linking SDL2 can capture them.)
static bool sdl3_is_ours(char *err, const size_t err_size) {
#if defined(__linux__) && !defined(FFAUDIO_SDL3_STATIC)
    Dl_info info;
    bool (*init)(SDL_InitFlags) = SDL_InitSubSystem;
    void *addr;
    memcpy(&addr, &init, sizeof(addr));
    if (dladdr(addr, &info) && info.dli_fname && !strstr(info.dli_fname, "SDL3")) {
        snprintf(err, err_size, "SDL's functions resolve to %s, not SDL3 (an application that links SDL2 captures "
                 "them): use a build that links SDL3 in (FFAUDIO_SDL_STATIC), or one with SDL2", info.dli_fname);
        return false;
    }
#else
    (void)err; (void)err_size;
#endif
    return true;
}

// SDL3 reads its hints from a copy of the environment, taken when it is first needed; SDL2 read the environment
// itself. SDL's audio variables are copied from the process environment at every au_init(), so a change made between
// players applies to the next one, as it did with SDL2 (a different driver, disk output file, default format).
static void sync_audio_environment(void) {
    static const char *const names[] = {
        "SDL_AUDIO_DRIVER", "SDL_AUDIO_DISK_OUTPUT_FILE", "SDL_AUDIO_DISK_INPUT_FILE", "SDL_AUDIO_DISK_TIMESCALE",
        "SDL_AUDIO_DUMMY_TIMESCALE", "SDL_AUDIO_FORMAT", "SDL_AUDIO_FREQUENCY", "SDL_AUDIO_CHANNELS",
        "SDL_AUDIO_DEVICE_SAMPLE_FRAMES",
    };
    SDL_Environment *env = SDL_GetEnvironment();
    if (!env) return;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        const char *v = getenv(names[i]);
        if (v) SDL_SetEnvironmentVariable(env, names[i], v, true);
        else SDL_UnsetEnvironmentVariable(env, names[i]);
    }
}

static int sdl3_init(AudioPlayer *ap, const char *app_name, char *err, const size_t err_size) {
    if (!sdl3_is_ours(err, err_size)) return AU_ERR_SDL;
    sync_audio_environment();
    // A library must not take over the host's Ctrl-C / SIGTERM handling
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    if (app_name) {
        SDL_SetHint(SDL_HINT_APP_NAME, app_name);
        SDL_SetHint(SDL_HINT_AUDIO_DEVICE_STREAM_NAME, app_name);
    }
#ifdef _WIN32
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_STREAM_ROLE, "Media");   // WASAPI's category for music
#else
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_STREAM_ROLE, "Music");   // PipeWire's media.role
#endif
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO | SDL_INIT_EVENTS)) {
        snprintf(err, err_size, "%s", SDL_GetError());
        return AU_ERR_SDL;
    }
    stream = NULL;
    ffa_store(&device_events, 0);
    ffa_store(&format_events, 0);
    SDL_AddEventWatch(device_event_watch, ap);
    return AU_OK;
}

static void sdl3_quit(AudioPlayer *ap) {
    SDL_RemoveEventWatch(device_event_watch, ap);
    SDL_QuitSubSystem(SDL_INIT_AUDIO | SDL_INIT_EVENTS);
#ifdef FFAUDIO_SDL3_STATIC
    SDL_Quit();   // a private SDL: nothing else uses it
#endif
}

// The playback device with this name (0 when there is none)
static SDL_AudioDeviceID find_device(const char *name) {
    int n = 0;
    SDL_AudioDeviceID *ids = SDL_GetAudioPlaybackDevices(&n);
    SDL_AudioDeviceID found = 0;
    for (int i = 0; ids && i < n && !found; i++) {
        const char *d = SDL_GetAudioDeviceName(ids[i]);
        if (d && name && strcmp(d, name) == 0) found = ids[i];
    }
    SDL_free(ids);
    return found;
}

static char *default_name(void) {
    const char *n = SDL_GetAudioDeviceName(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK);
    return av_strdup(n && n[0] ? n : "System default");
}

static int sdl3_open(AudioPlayer *ap, const bool use_default, const char *device_name, const int device_index,
                     const int want_channels, const int want_rate, OutputOpened *got) {
    (void)device_index;   // SDL3's device ids are not indexes; the name chooses
    SDL_AudioDeviceID dev = SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
    if (!use_default && !(dev = find_device(device_name))) {
        ff_log(AU_LOG_ERROR, "No audio device named '%s'", device_name ? device_name : "?");
        return AU_ERR_DEVICE;
    }
    SDL_AudioSpec dspec = { SDL_AUDIO_F32, 2, 48000 };
    int sample_frames = 0;
    if (!SDL_GetAudioDeviceFormat(dev, &dspec, &sample_frames)) {
        dspec.format = SDL_AUDIO_F32;
        dspec.channels = 2;
        dspec.freq = 48000;
    }
    // The disk and dummy drivers are no hardware (their S16 is only a default): float, as SDL2's gave
    const char *driver = SDL_GetCurrentAudioDriver();
    const bool virtual_device = driver && (strcmp(driver, "disk") == 0 || strcmp(driver, "dummy") == 0);
    SDL_AudioSpec spec;
    spec.format = format_supported(dspec.format) && !virtual_device ? dspec.format : SDL_AUDIO_F32;
    spec.channels = want_channels > 0 ? want_channels : (dspec.channels >= 1 && dspec.channels <= 8 ? dspec.channels : 2);
    spec.freq = want_rate > 0 ? want_rate : (dspec.freq > 0 ? dspec.freq : 48000);

    const int bytes = SDL_AUDIO_BYTESIZE(spec.format);
    const int frames = FFMAX(1024, sample_frames);
    uint8_t *buf = av_malloc((size_t)frames * spec.channels * bytes);
    char *name = use_default ? default_name() : av_strdup(device_name);
    if (!buf || !name) {
        av_free(buf);
        av_free(name);
        return AU_ERR_NO_MEMORY;
    }
    // Opened paused, with its callback not running yet: render_buf can be set after
    SDL_AudioStream *s = SDL_OpenAudioDeviceStream(dev, &spec, stream_callback, ap);
    if (!s) {
        ff_log(AU_LOG_ERROR, "SDL_OpenAudioDeviceStream (%d channels, %d Hz): %s", spec.channels, spec.freq,
               SDL_GetError());
        av_free(buf);
        av_free(name);
        return AU_ERR_DEVICE;
    }
    SDL_LockAudioStream(s);
    render_buf = buf;
    render_buf_frames = frames;
    SDL_UnlockAudioStream(s);
    stream = s;
    open_spec = spec;
    open_default = use_default;
    open_forced = want_channels > 0 || want_rate > 0;
    av_free(open_name);
    open_name = av_strdup(name);

    got->rate = spec.freq;
    got->channels = spec.channels;
    got->format = output_format(spec.format);
    got->period_frames = sample_frames;
    got->name = name;
    return AU_OK;
}

static void sdl3_close(AudioPlayer *ap) {
    (void)ap;
    if (!stream) return;
    SDL_DestroyAudioStream(stream);   // closes the device; waits for a running callback (it holds the stream's lock)
    stream = NULL;
    av_freep(&render_buf);
    render_buf_frames = 0;
    av_freep(&open_name);
}

static void sdl3_set_running(AudioPlayer *ap, const bool running) {
    (void)ap;
    if (!stream) return;
    if (running) SDL_ResumeAudioStreamDevice(stream);
    else SDL_PauseAudioStreamDevice(stream);
}

static void sdl3_lock(AudioPlayer *ap) {
    (void)ap;
    if (stream) SDL_LockAudioStream(stream);
}

static void sdl3_unlock(AudioPlayer *ap) {
    (void)ap;
    if (stream) SDL_UnlockAudioStream(stream);
}

static int sdl3_list_devices(void (*add)(void *ctx, const char *name), void *ctx) {
    int n = 0;
    SDL_AudioDeviceID *ids = SDL_GetAudioPlaybackDevices(&n);
    if (!ids) return -1;
    for (int i = 0; i < n; i++) {
        const char *name = SDL_GetAudioDeviceName(ids[i]);
        add(ctx, name ? name : "");
    }
    SDL_free(ids);
    return n;
}

static int sdl3_poll(AudioPlayer *ap) {
    // SDL3 delivers device changes while its queue is pumped: an application with SDL video does that itself (on the
    // thread video wants), so it is only done here without video
    if (!SDL_WasInit(SDL_INIT_VIDEO)) SDL_PumpEvents();
#ifdef FFAUDIO_SDL3_STATIC
    // A private SDL: nobody else reads its queue
    SDL_FlushEvents(SDL_EVENT_AUDIO_DEVICE_ADDED, SDL_EVENT_AUDIO_DEVICE_FORMAT_CHANGED);
#endif
    const bool listed = ffa_exchange(&device_events, 0) != 0;
    const bool formats = ffa_exchange(&format_events, 0) != 0;
    // Also every 2 s: a new default chosen in the system's settings need not come with an event
    const uint64_t now_ms = ffa_ticks_ms();
    const bool due = now_ms - checked_at >= 2000;
    int what = listed ? OUTPUT_DEVICES_CHANGED : 0;
    if (!stream || (!listed && !formats && !due)) return what;
    checked_at = now_ms;

    if (!open_default) {
        // A chosen device: gone when its name leaves the list
        if ((listed || due) && !find_device(open_name)) what |= OUTPUT_DEVICE_LOST;
        else if (!open_forced) {
            SDL_AudioSpec now;
            const SDL_AudioDeviceID dev = find_device(open_name);
            if (dev && SDL_GetAudioDeviceFormat(dev, &now, NULL) && (now.freq != open_spec.freq ||
                now.channels != open_spec.channels)) what |= OUTPUT_REOPEN;
        }
        return what;
    }
    // The default: SDL moved it by itself. Another name is news; another format is opened again in it
    char *name = default_name();
    if (name && open_name && strcmp(name, open_name) != 0) {
        ffa_mutex_lock(ap->format_mutex);
        av_free(ap->device_in_use);
        ap->device_in_use = av_strdup(name);
        ffa_mutex_unlock(ap->format_mutex);
        av_free(open_name);
        open_name = name;
        name = NULL;
        what |= OUTPUT_RENAMED;
    }
    av_free(name);
    SDL_AudioSpec now;
    if (!open_forced && SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &now, NULL) &&
        (now.freq != open_spec.freq || now.channels != open_spec.channels))
        what |= OUTPUT_REOPEN;
    return what;
}

static const char *sdl3_driver(void) {
    return SDL_GetCurrentAudioDriver();
}

static void sdl3_thread_done(void) {
    SDL_CleanupTLS();
}

const OutputBackend output_sdl3 = {
    .name = "SDL3",
    .init = sdl3_init,
    .quit = sdl3_quit,
    .open = sdl3_open,
    .close = sdl3_close,
    .set_running = sdl3_set_running,
    .lock = sdl3_lock,
    .unlock = sdl3_unlock,
    .list_devices = sdl3_list_devices,
    .poll = sdl3_poll,
    .driver = sdl3_driver,
    .thread_done = sdl3_thread_done,
};
