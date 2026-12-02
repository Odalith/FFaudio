/*
 * Plays files through the application's own SDL3 audio output: ffaudio opens no device (AU_HINT_OUTPUT
 * "application"), and SDL3's stream callback takes the mix with au_render(), in the device's own format. Gapless,
 * with 4 s crossfades, ReplayGain (album) and the position as heard (au_set_render_latency()).
 *
 *   render_sdl3 file1 [file2 ...]
 *
 * Commands (a line each): n = skip (crossfaded), p = pause/resume, s <seconds> = seek, + / - = volume, q = quit.
 *
 * The application's SDL3 is its own: a release build of ffaudio has a private SDL3 linked in, which this one does
 * not see.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL3/SDL.h>
#include "ffaudio.h"

static char **files;
static int n_files, next_file = 1;
static int channels, rate;
static float *render_buf;   // allocated before the stream starts: the callback must not allocate
enum { RENDER_FRAMES = 4096 };

// SDL's audio thread: exactly what SDL asks for, in chunks of the preallocated buffer
static void SDLCALL feed(void *user, SDL_AudioStream *stream, int additional_amount, int total_amount) {
    (void)user;
    (void)total_amount;
    int frames = additional_amount / (int)(sizeof(float) * (size_t)channels);
    while (frames > 0) {
        const int n = frames < RENDER_FRAMES ? frames : RENDER_FRAMES;
        au_render(render_buf, n, channels, rate);   // never waits; silence for what is not decoded yet
        SDL_PutAudioStreamData(stream, render_buf, n * channels * (int)sizeof(float));
        frames -= n;
    }
}

static SDL_AtomicInt quit;

// Commands from stdin, on a thread of its own (fgets blocks)
static int SDLCALL read_commands(void *user) {
    (void)user;
    char line[256];
    bool paused = false;
    float volume = 1.0f;
    while (!SDL_GetAtomicInt(&quit) && fgets(line, sizeof(line), stdin)) {
        switch (line[0]) {
            case 'n': au_skip(); break;
            case 'p': paused = !paused; au_pause(paused); break;
            case 's': au_seek(atof(line + 1)); break;
            case '+': volume = volume + 0.1f > 2.0f ? 2.0f : volume + 0.1f; au_set_volume(volume); break;
            case '-': volume = volume - 0.1f < 0.0f ? 0.0f : volume - 0.1f; au_set_volume(volume); break;
            case 'q': SDL_SetAtomicInt(&quit, 1); break;
            default: break;
        }
    }
    SDL_SetAtomicInt(&quit, 1);   // end of input quits too
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s file1 [file2 ...]\n", argv[0]);
        return 2;
    }
    files = argv + 1;
    n_files = argc - 1;

    // The application's own audio output
    if (!SDL_Init(SDL_INIT_AUDIO)) { fprintf(stderr, "SDL_Init: %s\n", SDL_GetError()); return 1; }
    SDL_AudioSpec spec;
    int device_frames = 0;
    if (!SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, &device_frames)) {
        fprintf(stderr, "SDL_GetAudioDeviceFormat: %s\n", SDL_GetError());
        return 1;
    }
    spec.format = SDL_AUDIO_F32;                         // au_render()'s format; the rate and channels are the device's
    if (spec.channels > 8) spec.channels = 8;
    channels = spec.channels;
    rate = spec.freq;
    render_buf = malloc(sizeof(float) * RENDER_FRAMES * (size_t)channels);
    SDL_AudioStream *stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, feed, NULL);
    if (!stream || !render_buf) { fprintf(stderr, "SDL_OpenAudioDeviceStream: %s\n", SDL_GetError()); return 1; }

    au_set_hint(AU_HINT_OUTPUT, "application");
    if (au_init("render_sdl3", NULL, NULL) != AU_OK) return 1;
    // What SDL buffers between the callback and the speakers (about two device periods), so positions match
    au_set_render_latency(2.0 * device_frames / rate);
    const AuCrossfade xf = { .on_track_end = { .seconds = 4.0, .curve = AU_FADE_EQUAL_POWER },
                             .on_skip = { .seconds = 2.0, .curve = AU_FADE_EQUAL_POWER },
                             .on_pause = { .seconds = 0.3, .curve = AU_FADE_EQUAL_POWER } };
    au_set_crossfade(&xf);
    const AuReplayGainSettings rg = { .mode = AU_REPLAYGAIN_ALBUM };
    au_set_replaygain(&rg);
    au_play(files[0], NULL);
    SDL_ResumeAudioStreamDevice(stream);
    printf("%s: %d channels, %d Hz, device period %d frames (ffaudio %s)\n", SDL_GetCurrentAudioDriver(), channels,
           rate, device_frames, au_get_version());
    printf("commands: n skip, p pause, s <seconds> seek, + / - volume, q quit\n");

    SDL_Thread *input = SDL_CreateThread(read_commands, "commands", NULL);
    int ended = 0;
    Uint64 next_print = 0;
    while (!SDL_GetAtomicInt(&quit)) {
        AuEvent e;
        while (au_wait_event(&e, 0.1)) {   // events on this thread: polled, no callback
            switch (e.type) {
                case AU_EVENT_PREPARE_NEXT:
                    if (next_file < n_files) au_queue(files[next_file++], NULL);
                    break;
                case AU_EVENT_TRACK_STARTED: {
                    const AuMediaInfo *info = au_track_info(e.handle);
                    const char *title = info ? au_media_tag(info, "title") : NULL;
                    printf("\nplaying %s\n", title && title[0] ? title : "(no title)");
                    au_media_info_release(info);
                    break;
                }
                case AU_EVENT_TRACK_ENDED:
                    if (e.data.ended.error != AU_OK) printf("\ncould not play: %s\n", e.data.ended.message);
                    if (++ended >= n_files) SDL_SetAtomicInt(&quit, 1);
                    break;
                case AU_EVENT_LOG:
                    if (e.data.log.level >= AU_LOG_WARNING) printf("\nffaudio: %s\n", e.data.log.message);
                    break;
                default: break;
            }
        }
        if (SDL_GetTicks() >= next_print) {
            AuStatus st;
            au_get_status(&st);
            if (st.handle)
                printf("\r%7.1f / %.1f s   ", st.position, st.duration);
            fflush(stdout);
            next_print = SDL_GetTicks() + 500;
        }
    }
    printf("\n");
    SDL_DestroyAudioStream(stream);   // the callback has stopped when this returns
    au_shutdown();
    SDL_Quit();
    free(render_buf);
    if (input) SDL_DetachThread(input);   // it may sit in fgets()
    return 0;
}
