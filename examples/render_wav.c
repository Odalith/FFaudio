/*
 * Renders files through ffaudio into a WAV file (32-bit float, stereo, 48 kHz), as fast as decoding goes: the
 * application output (AU_HINT_OUTPUT "application") and au_render_offline(). Everything the player does is in it:
 * gapless joins, the crossfades and ReplayGain set below.
 *
 *   render_wav out.wav file1 [file2 ...]
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "ffaudio.h"

#define CHANNELS 2
#define RATE 48000

static char **files;
static int n_files, next_file = 1;

// The next file goes in when the player asks for it, so it follows gaplessly (or with the crossfade)
static void on_event(const AuEvent *e, void *user) {
    (void)user;
    if (e->type == AU_EVENT_PREPARE_NEXT && next_file < n_files) au_queue(files[next_file++], NULL);
    if (e->type == AU_EVENT_LOG && e->data.log.level >= AU_LOG_WARNING)
        fprintf(stderr, "ffaudio: %s\n", e->data.log.message);
}

static void put32(FILE *f, uint32_t v) { const uint8_t b[4] = { v, v >> 8, v >> 16, v >> 24 }; fwrite(b, 1, 4, f); }
static void put16(FILE *f, uint16_t v) { const uint8_t b[2] = { v, v >> 8 }; fwrite(b, 1, 2, f); }

// A WAVE_FORMAT_IEEE_FLOAT header for `frames` frames
static void wav_header(FILE *f, const uint32_t frames) {
    const uint32_t data = frames * CHANNELS * 4;
    fwrite("RIFF", 1, 4, f); put32(f, 36 + data); fwrite("WAVEfmt ", 1, 8, f);
    put32(f, 16); put16(f, 3); put16(f, CHANNELS); put32(f, RATE); put32(f, RATE * CHANNELS * 4);
    put16(f, CHANNELS * 4); put16(f, 32);
    fwrite("data", 1, 4, f); put32(f, data);
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s out.wav file1 [file2 ...]\n", argv[0]);
        return 2;
    }
    files = argv + 2;
    n_files = argc - 2;
    FILE *out = fopen(argv[1], "wb");
    if (!out) { perror(argv[1]); return 1; }
    wav_header(out, 0);   // written again with the length at the end

    au_set_hint(AU_HINT_OUTPUT, "application");
    if (au_init("render_wav", on_event, NULL) != AU_OK) { fclose(out); return 1; }
    const AuCrossfade xf = { .on_track_end = { .seconds = 2.0, .curve = AU_FADE_EQUAL_POWER } };
    au_set_crossfade(&xf);
    const AuReplayGainSettings rg = { .mode = AU_REPLAYGAIN_ALBUM };
    au_set_replaygain(&rg);
    au_play(files[0], NULL);

    static float buf[4096 * CHANNELS];
    uint32_t frames = 0;
    int got;
    do {
        got = au_render_offline(buf, 4096, CHANNELS, RATE);
        if (got < 0) break;
        fwrite(buf, sizeof(float) * CHANNELS, (size_t)got, out);
        frames += (uint32_t)got;
    } while (got == 4096);   // fewer: the last file has ended
    au_shutdown();

    fseek(out, 0, SEEK_SET);
    wav_header(out, frames);
    fclose(out);
    printf("%s: %.2f s\n", argv[1], (double)frames / RATE);
    return got < 0 ? 1 : 0;
}
