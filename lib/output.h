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
 * The output: where the mixer's audio goes (since 4.3). A backend (OutputBackend) opens and runs a device, or hands
 * the audio to the application; the mixer (mixer.c) is the same for all of them. The control thread calls the
 * generic functions below, which call the player's backend (AudioPlayer.output).
 */
#ifndef FFAUDIO_OUTPUT_H
#define FFAUDIO_OUTPUT_H

#include "globals.h"

// What a backend's open() got
typedef struct OutputOpened {
    int rate;
    int channels;
    OutputFormat format;
    int period_frames;          // frames per callback (the device's buffer), 0 when unknown
    char *name;                 // av_malloc'd: the device in use (the default resolved when the backend can tell)
} OutputOpened;

// What a backend's poll() saw since the last call (a bit mask)
enum {
    OUTPUT_DEVICES_CHANGED = 1, // an output device was added or removed: compare the list
    OUTPUT_DEVICE_LOST = 2,     // the open device is gone: open the default instead
    OUTPUT_REOPEN = 4,          // open the output again: the format it should be in changed (a render in a new format,
                                // the default device's new format)
    OUTPUT_RENAMED = 8,         // the system default moved to another device (the backend set device_in_use)
};

typedef struct OutputBackend {
    const char *name;
    // au_init(), before the control thread starts. An AU_RESULT; on failure, `err` says why.
    int (*init)(AudioPlayer *ap, const char *app_name, char *err, size_t err_size);
    // au_shutdown(), after the control thread has ended, before the player is freed
    void (*quit)(AudioPlayer *ap);
    // Control thread: open a device (paused) in the channels and rate asked for (0 = its own), fill `got`.
    // AU_ERR_NOTHING_TO_DO: nothing to open yet; the backend asks for an open later (poll(): OUTPUT_REOPEN).
    int (*open)(AudioPlayer *ap, bool use_default, const char *name, int index, int channels, int rate,
                OutputOpened *got);
    // Control thread: close it; returns once a running callback has returned
    void (*close)(AudioPlayer *ap);
    void (*set_running)(AudioPlayer *ap, bool running);
    // Exclude the render (the device callback) while held. Any thread; a no-op without an open device.
    void (*lock)(AudioPlayer *ap);
    void (*unlock)(AudioPlayer *ap);
    // Any thread: call `add` for each output device; the count, or < 0
    int (*list_devices)(void (*add)(void *ctx, const char *name), void *ctx);
    // Control thread, every round: what happened to the devices (OUTPUT_* bits)
    int (*poll)(AudioPlayer *ap);
    // The driver in use, for the log ("pulseaudio", "wasapi", ...); NULL when there is none
    const char *(*driver)(void);
    // The end of a thread that called into the backend (the control thread): free what the backend keeps per thread
    // (SDL's error buffer), which only its own threads free by themselves
    void (*thread_done)(void);
    // Optional. A track worker put decoded audio in its ring, reached its end, or ended (output_audio_ready())
    void (*audio_ready)(AudioPlayer *ap);
} OutputBackend;

#ifdef FFAUDIO_HAVE_SDL2
extern const OutputBackend output_sdl2;
#endif
#ifdef FFAUDIO_HAVE_SDL3
extern const OutputBackend output_sdl3;
#endif
extern const OutputBackend output_app;

// Track workers: decoded audio is waiting (or the track ended), for an offline render waiting for it
static inline void output_audio_ready(AudioPlayer *ap) {
    if (ap->output->audio_ready) ap->output->audio_ready(ap);
}

// Control thread: open the configured device (custom or default). Leaves it paused.
int output_open(AudioPlayer *ap, bool use_default, const char *device_name, int device_index);

// Control thread: close the device (waits for a running callback to return)
void output_close(AudioPlayer *ap);

// Control thread: start/stop the device's callback
void output_set_running(AudioPlayer *ap, bool running);

// The device's channel order for each channel count (SDL's, the same in SDL2 and SDL3), as an FFmpeg layout
AVChannelLayout output_channel_layout(int channels);

// The render: fill `out` with `frames` frames in the mixer's format (Mixer.format), with the backend's lock held (the
// device callback). The status for the getters says the audio is heard `latency` seconds after this block has played
// (< 0: one more block, as a device buffer), interpolated by the wall clock between calls when `interpolate`.
// Returns how many frames, from the start, hold audio from a track (the rest is silence after the last one ended).
int mixer_render(AudioPlayer *ap, uint8_t *out, int frames, double latency, bool interpolate);

// Sample a fade's curve (NULL = linear). Control thread: it calls AuFade.custom.
void fade_curve_build(FadeCurve *out, const AuFade *fade);

// Device lock held: start a fade-out of `outgoing` and a fade-in of `incoming` over `seconds` with `curve`.
// Either track may be NULL. Returns false, changing nothing, when the fade is shorter than one frame (or no device is
// open yet); the caller then cuts.
bool mixer_start_transition(AudioPlayer *ap, TrackState *outgoing, TrackState *incoming, double seconds,
                            const FadeCurve *curve);

// Control thread, device lock held: fade the master gain for pause (to 0) or resume (to 1)
void mixer_set_pause(AudioPlayer *ap, bool paused, double seconds, const FadeCurve *curve);

#endif //FFAUDIO_OUTPUT_H
