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
 * The SDL2 output (output.h): one SDL audio device whose callback is the mixer. SDL holds the device lock for the
 * whole callback; lock() takes it too. Device changes come from an SDL event watch (whichever thread adds events to
 * SDL's queue), which only sets atomics for poll().
 */

#include "output.h"
#include "chaos.h"
#include <SDL2/SDL.h>

// One player at a time: the open device and what the event watch saw
static SDL_AudioDeviceID device;
static FfAtomic device_events;      // 1 = an output device was added or removed
static FfAtomic open_device;        // device, for the watch
static FfAtomic open_device_lost;   // 1 = the open device was removed

/* RT-BEGIN: runs on the audio callback (docs/threading.md, "Real-time rules"; scripts/dev/rt_lint.sh) */
static void sdl_audio_callback(void *opaque, Uint8 *stream, const int len) {
    AudioPlayer *ap = opaque;
    const Mixer *m = &ap->mixer;
    const int frame_bytes = m->channels * m->bytes_per_sample;
    const int total = frame_bytes > 0 ? len / frame_bytes : 0;
    mixer_render(ap, stream, total, -1.0, true);   // heard a buffer later (SDL2 does not say)
    if (total * frame_bytes < len)
        memset(stream + (size_t)total * frame_bytes, m->format == OUT_U8 ? 0x80 : 0, (size_t)(len - total * frame_bytes));
}
/* RT-END */

// SDL calls this for every event added to its queue, on the thread that adds it. It only looks: the events stay in
// the queue for the application (taking them used to swallow the keyboard, mouse and window events of applications
// that also use SDL).
static int SDLCALL device_event_watch(void *userdata, SDL_Event *e) {
    CHAOS("device_event_watch");
    (void)userdata;
    if ((e->type == SDL_AUDIODEVICEADDED || e->type == SDL_AUDIODEVICEREMOVED) && !e->adevice.iscapture) {
        ffa_store(&device_events, 1);
        const int open = ffa_load(&open_device);
        if (e->type == SDL_AUDIODEVICEREMOVED && open && e->adevice.which == (Uint32)open)
            ffa_store(&open_device_lost, 1);
    }
    return 1;
}

static int sdl2_init(AudioPlayer *ap, const char *app_name, char *err, const size_t err_size) {
    // A library must not take over the host's Ctrl-C / SIGTERM handling
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    /* Try to work around an occasional ALSA buffer underflow issue when the
     * period size is NPOT due to ALSA resampling by forcing the buffer size. */
    if (!SDL_getenv("SDL_AUDIO_ALSA_SET_BUFFER_SIZE"))
        SDL_setenv("SDL_AUDIO_ALSA_SET_BUFFER_SIZE", "1", 1);
    if (app_name) {
        SDL_SetHint(SDL_HINT_APP_NAME, app_name);
        SDL_SetHint(SDL_HINT_AUDIO_DEVICE_STREAM_NAME, app_name);
        SDL_SetHint(SDL_HINT_AUDIO_DEVICE_APP_NAME, app_name);
    }
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_STREAM_ROLE, "music");
    SDL_SetHint(SDL_HINT_AUDIO_CATEGORY, "playback");

    if (SDL_InitSubSystem(SDL_INIT_AUDIO | SDL_INIT_EVENTS) != 0) {
        snprintf(err, err_size, "%s", SDL_GetError());
        return AU_ERR_SDL;
    }
    device = 0;
    ffa_store(&device_events, 0);
    ffa_store(&open_device, 0);
    ffa_store(&open_device_lost, 0);
    SDL_AddEventWatch(device_event_watch, ap);
    return AU_OK;
}

static void sdl2_quit(AudioPlayer *ap) {
    SDL_DelEventWatch(device_event_watch, ap); // returns once a watch call in progress has finished
    SDL_QuitSubSystem(SDL_INIT_AUDIO | SDL_INIT_EVENTS);
}

static bool format_supported(const SDL_AudioFormat f) {
    return f == AUDIO_F32SYS || f == AUDIO_S16SYS || f == AUDIO_S32SYS || f == AUDIO_U8;
}

static OutputFormat output_format(const SDL_AudioFormat f) {
    switch (f) {
        case AUDIO_S16SYS: return OUT_S16;
        case AUDIO_S32SYS: return OUT_S32;
        case AUDIO_U8:     return OUT_U8;
        default:           return OUT_F32;
    }
}

static int sdl2_open(AudioPlayer *ap, const bool use_default, const char *device_name, const int device_index,
                     const int want_channels, const int want_rate, OutputOpened *got) {
    SDL_AudioSpec preferred = {0}, wanted = {0}, obtained = {0};
    char *in_use = NULL;

    if (use_default) {
        char *name = NULL;
        if (SDL_GetDefaultAudioInfo(&name, &preferred, 0) != 0) {
            preferred.freq = 48000;
            preferred.channels = 2;
        }
        in_use = av_strdup(name && name[0] ? name : "System default");
        SDL_free(name);
    }
    else {
        in_use = av_strdup(device_name ? device_name : "");
    }
    if (!in_use) return AU_ERR_NO_MEMORY;
    if (!use_default) {
        // Prefer the name: indexes change when devices come and go
        int index = -1;
        const int count = SDL_GetNumAudioDevices(0);
        for (int i = 0; i < count && device_name; i++) {
            const char *n = SDL_GetAudioDeviceName(i, 0);
            if (n && strcmp(n, device_name) == 0) { index = i; break; }
        }
        if (index < 0) index = device_index;
        if (index < 0 || SDL_GetAudioDeviceSpec(index, 0, &preferred) != 0) {
            ff_log(AU_LOG_ERROR, "Failed to get the preferred spec of audio device '%s'", device_name ? device_name : "?");
            av_free(in_use);
            return AU_ERR_DEVICE;
        }
    }

    const bool force_channels = want_channels > 0;
    const bool force_rate = want_rate > 0;
    wanted.freq = force_rate ? want_rate : (preferred.freq > 0 ? preferred.freq : 48000);
    wanted.channels = (Uint8)(force_channels ? want_channels
                                             : ((preferred.channels > 0 && preferred.channels <= 8) ? preferred.channels : 2));
    wanted.format = AUDIO_F32SYS;
    wanted.samples = (Uint16)FFMAX(512, 2 << av_log2((unsigned)(wanted.freq / 40)));
    wanted.callback = sdl_audio_callback;
    wanted.userdata = ap;

    int allowed = SDL_AUDIO_ALLOW_FORMAT_CHANGE | SDL_AUDIO_ALLOW_SAMPLES_CHANGE;
    if (!force_rate) allowed |= SDL_AUDIO_ALLOW_FREQUENCY_CHANGE;
    if (!force_channels) allowed |= SDL_AUDIO_ALLOW_CHANNELS_CHANGE;
    const char *open_name = use_default ? NULL : device_name;

    SDL_AudioDeviceID id = SDL_OpenAudioDevice(open_name, 0, &wanted, &obtained, allowed);
    if (id && (!format_supported(obtained.format) || obtained.channels < 1 || obtained.channels > 8)) {
        // Let SDL convert from float instead
        SDL_CloseAudioDevice(id);
        allowed = SDL_AUDIO_ALLOW_SAMPLES_CHANGE;
        if (!force_rate) allowed |= SDL_AUDIO_ALLOW_FREQUENCY_CHANGE;
        if (!force_channels && obtained.channels >= 1 && obtained.channels <= 8)
            allowed |= SDL_AUDIO_ALLOW_CHANNELS_CHANGE;
        id = SDL_OpenAudioDevice(open_name, 0, &wanted, &obtained, allowed);
    }
    if (!id) {
        ff_log(AU_LOG_ERROR, "SDL_OpenAudioDevice (%d channels, %d Hz): %s", wanted.channels, wanted.freq, SDL_GetError());
        av_free(in_use);
        return AU_ERR_DEVICE;
    }

    device = id;
    ffa_store(&open_device, (int)id);
    got->rate = obtained.freq;
    got->channels = obtained.channels;
    got->format = output_format(obtained.format);
    got->period_frames = obtained.samples;
    got->name = in_use;
    return AU_OK;
}

static void sdl2_close(AudioPlayer *ap) {
    (void)ap;
    if (!device) return;
    ffa_store(&open_device, 0);
    SDL_CloseAudioDevice(device); // waits for a running callback
    device = 0;
}

static void sdl2_set_running(AudioPlayer *ap, const bool running) {
    (void)ap;
    if (device) SDL_PauseAudioDevice(device, running ? 0 : 1);
}

static void sdl2_lock(AudioPlayer *ap) {
    (void)ap;
    if (device) SDL_LockAudioDevice(device);
}

static void sdl2_unlock(AudioPlayer *ap) {
    (void)ap;
    if (device) SDL_UnlockAudioDevice(device);
}

static int sdl2_list_devices(void (*add)(void *ctx, const char *name), void *ctx) {
    const int n = SDL_GetNumAudioDevices(0);
    for (int i = 0; i < n; i++) {
        const char *name = SDL_GetAudioDeviceName(i, 0);
        add(ctx, name ? name : "");
    }
    return n;
}

static int sdl2_poll(AudioPlayer *ap) {
    (void)ap;
    // SDL3 (under sdl2-compat) only delivers device events while the queue is pumped: an application with SDL video
    // does that itself, on the thread SDL requires for video, so it is only done here without video
    if (!SDL_WasInit(SDL_INIT_VIDEO)) SDL_PumpEvents();
    int what = 0;
    if (ffa_exchange(&device_events, 0)) what |= OUTPUT_DEVICES_CHANGED;
    if (ffa_exchange(&open_device_lost, 0) && device) what |= OUTPUT_DEVICE_LOST;
    return what;
}

static const char *sdl2_driver(void) {
    return SDL_GetCurrentAudioDriver();
}

static void sdl2_thread_done(void) {
    SDL_TLSCleanup();
}

const OutputBackend output_sdl2 = {
    .name = "SDL2",
    .init = sdl2_init,
    .quit = sdl2_quit,
    .open = sdl2_open,
    .close = sdl2_close,
    .set_running = sdl2_set_running,
    .lock = sdl2_lock,
    .unlock = sdl2_unlock,
    .list_devices = sdl2_list_devices,
    .poll = sdl2_poll,
    .driver = sdl2_driver,
    .thread_done = sdl2_thread_done,
};
