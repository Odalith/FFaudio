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
 * Decoded audio for the application instead of the player: a file or URL as float samples in the format asked for
 * (export, transcoding, feeding another audio engine, analysis), and waveform data for a seek bar or an overview.
 *
 *   AuDecodeOptions *o = au_decode_options_create();
 *   au_decode_options_set_format(o, 2, 48000);          // 0 = the file's own channels / rate
 *   AuDecoder *d = au_decoder_open("/music/song.flac", o, NULL);
 *   au_decode_options_free(o);                          // au_decoder_open() took a copy
 *   float buf[4096 * 2];
 *   int n;
 *   while ((n = au_decoder_read(d, buf, 4096)) > 0) consume(buf, n);   // n frames of 2 interleaved channels
 *   au_decoder_close(d);
 *
 * Works without au_init() and does not affect playback. What comes out is the file's audio as decoded: the player's
 * settings (ReplayGain, volume, crossfades, its filters and speed) are not applied. FFmpeg removes encoder delay and
 * padding (MP3 with a LAME header, AAC with iTunSMPB, Opus), so a decoded file has exactly its content. Channels
 * are in FFmpeg's order (as WAV: front left, front right, centre, LFE, back left, back right, side left, side right).
 * Since 4.2.
 */

#ifndef FFAUDIO_DECODER_H
#define FFAUDIO_DECODER_H

#include <stdbool.h>
#include "ffaudio.h"

#ifdef __cplusplus
extern "C" {
#endif

    // What to decode and how, for au_decoder_open() and au_waveform_analyze(), which copy it: one object can serve
    // many files and be freed at any time. Used by one thread at a time. Each setter returns AU_OK, or
    // AU_ERR_INVALID_ARGUMENT (also for a NULL object) or AU_ERR_NO_MEMORY, and leaves the object unchanged on error.
    typedef struct AuDecodeOptions AuDecodeOptions;

    // A new object with every option at its default (the file's own format, the whole file); NULL without memory
    FFAUDIO_API AuDecodeOptions *au_decode_options_create(void);
    // NULL is fine
    FFAUDIO_API void au_decode_options_free(AuDecodeOptions *options);

    // The format of the samples handed out: channels 1..8, sample_rate 8000..384000 Hz; 0 = the file's own. More
    // channels are mixed down with FFmpeg's standard matrix (as AU_DOWNMIX_FULL_LEVEL), fewer are mixed up; other
    // rates are resampled (with soxr when FFmpeg has it).
    FFAUDIO_API int au_decode_options_set_format(AuDecodeOptions *options, int channels, int sample_rate);

    // A range of the file, as au_play_options_set_range(): start this far in, decode this long (0 = to the end).
    // Exact to the sample at the file's rate; positions, seeks and the duration then count from the range's start.
    // Not for live streams (au_decoder_open() refuses it with AU_ERR_UNSUPPORTED).
    FFAUDIO_API int au_decode_options_set_range(AuDecodeOptions *options, double start_seconds, double length_seconds);

    // An FFmpeg filter graph (NULL or "" = none) run after the conversion to the format above, e.g. an equalizer
    // built with the filter builder. Checked like au_validate_filters().
    FFAUDIO_API int au_decode_options_set_filters(AuDecodeOptions *options, const char *filters);

    // Network files only: extra HTTP request headers, one "Name: value" per line (as au_play_options_set_http_headers())
    FFAUDIO_API int au_decode_options_set_http_headers(AuDecodeOptions *options, const char *headers);

    //+-----------------------------------------------------+
    //| Decoder                                             |
    //+-----------------------------------------------------+

    // An open file being decoded. Used by one thread at a time (except au_decoder_interrupt()).
    typedef struct AuDecoder AuDecoder;

    // Open a file or URL (options may be NULL: defaults; they are copied). It blocks while the file is opened. NULL
    // on error: *out_error (may be NULL) is AU_ERR_FILE (can not be opened, or has no audio), AU_ERR_UNSUPPORTED (a
    // range of a live stream), AU_ERR_INVALID_ARGUMENT or AU_ERR_NO_MEMORY. URLs use the network settings of
    // au_set_network() and the protocol restrictions of streams.
    FFAUDIO_API AuDecoder *au_decoder_open(const char *path, const AuDecodeOptions *options, int *out_error);

    // Decode up to `frames` frames into `out` (frames x channels floats, interleaved). Returns the number of frames
    // written (> 0; fewer than asked is not the end), 0 at the end, or a negative AU_RESULT: AU_ERR_FILE (a read
    // or decoding error), AU_ERR_CANCELLED (after au_decoder_interrupt()), AU_ERR_INVALID_ARGUMENT. Blocks while
    // a network file waits for data. Damaged parts of a file are skipped, as the player does.
    FFAUDIO_API int au_decoder_read(AuDecoder *decoder, float *out, int frames);

    // Continue from this many seconds into the file (into the range, with one), exact to the sample at the file's
    // rate; clamped to the duration. AU_ERR_UNSUPPORTED for live streams.
    FFAUDIO_API int au_decoder_seek(AuDecoder *decoder, double seconds);

    // The format au_decoder_read() hands out
    FFAUDIO_API int au_decoder_channels(const AuDecoder *decoder);
    FFAUDIO_API int au_decoder_sample_rate(const AuDecoder *decoder);

    // Seconds of audio in the file (in the range, with one); -1 when unknown (a live stream, some network files)
    FFAUDIO_API double au_decoder_duration(const AuDecoder *decoder);

    // Seconds into the file (the range) of the next frame au_decoder_read() hands out
    FFAUDIO_API double au_decoder_position(const AuDecoder *decoder);

    // The file's tags and format, as au_probe() gives them, without opening it again; release it with
    // au_media_info_release(). NULL without memory.
    FFAUDIO_API const AuMediaInfo *au_decoder_info(const AuDecoder *decoder);

    // From any thread: end a read that waits (a network file that stalls) and every one after it with
    // AU_ERR_CANCELLED. Afterwards the decoder is only good for au_decoder_close(). Do not call it after (or while)
    // the decoder is closed.
    FFAUDIO_API void au_decoder_interrupt(AuDecoder *decoder);

    // NULL is fine
    FFAUDIO_API void au_decoder_close(AuDecoder *decoder);

    //+-----------------------------------------------------+
    //| Waveform                                            |
    //+-----------------------------------------------------+
    // A file's outline for a seek bar or an overview: the lowest and highest sample and the RMS level of each of
    // `points` equal slices of it, over all channels together (a phase-cancelling mix to mono would hide content; ask
    // for 1 channel in the options to get the waveform of the mono mix instead).
    //
    //   const AuWaveform *w = au_waveform_analyze("/music/song.flac", NULL, 800, NULL, NULL, NULL);
    //   for (int i = 0; i < w->count; i++) draw_bar(i, w->min[i], w->max[i]);
    //   au_waveform_release(w);

    // Called while a file is analysed; fraction is 0..1 (or < 0 when the duration is unknown). Return false to
    // cancel.
    typedef bool (*AuWaveformProgressFn)(double fraction, void *user);

    // One immutable block, valid until au_waveform_release(). Library-allocated: may gain fields at the end.
    typedef struct AuWaveform {
        int count;                   // points
        double seconds_per_point;    // duration / count
        double duration;             // seconds of audio analysed
        const float *min, *max;      // count values each: the lowest and highest sample of each slice (-1..1 for
                                     // most files; a float file can go beyond)
        const float *rms;            // count values: the RMS level of each slice (linear, a full-scale sine is 0.707)
    } AuWaveform;

    // Decode a file (options may be NULL; their range, format, filters and headers apply) and reduce it to `points`
    // slices, 1..1000000. It blocks for the whole decode (well under a second for a local song); call it from a
    // worker thread. The duration a file announces may be off (VBR MP3 without a header, some network files): the
    // slices are made from what was really decoded. NULL on error: *out_error (may be NULL) as au_decoder_open(),
    // AU_ERR_CANCELLED when progress returned false, AU_ERR_UNSUPPORTED for a live stream.
    FFAUDIO_API const AuWaveform *au_waveform_analyze(const char *path, const AuDecodeOptions *options, int points,
                                                      AuWaveformProgressFn progress, void *user, int *out_error);

    // NULL is fine
    FFAUDIO_API void au_waveform_release(const AuWaveform *waveform);

    //+-----------------------------------------------------+
    //| Audio fingerprints                                  |
    //+-----------------------------------------------------+
    // A recording's acoustic fingerprint (Chromaprint, the one AcoustID uses), to look it up in AcoustID's database
    // (and from there MusicBrainz's) or to find the same recording in two files locally, whatever their format.
    // Since 4.3; in a build without Chromaprint (FFAUDIO_CHROMAPRINT=OFF) the functions return AU_ERR_UNSUPPORTED.
    //
    //   const AuFingerprint *fp = au_fingerprint_analyze("/music/song.flac", NULL, AU_FINGERPRINT_ACOUSTID_SECONDS,
    //                                                    NULL, NULL, NULL);
    //   // AcoustID: https://api.acoustid.org/v2/lookup?client=<your key>&meta=recordings
    //   //           &duration=<lround(fp->duration)>&fingerprint=<fp->text>
    //   au_fingerprint_release(fp);

    // Called while a file is analysed; fraction is 0..1 (or < 0 when the length is unknown). Return false to cancel.
    typedef bool (*AuFingerprintProgressFn)(double fraction, void *user);

    // One immutable block, valid until au_fingerprint_release(). Library-allocated: may gain fields at the end.
    typedef struct AuFingerprint {
        const char *text;            // compressed and base64 (URL-safe): AcoustID's `fingerprint`, fpcalc's output
        double duration;             // seconds in the file (or the range): AcoustID's `duration`; -1 unknown
        double seconds;              // seconds of audio the fingerprint covers
        int algorithm;               // Chromaprint's algorithm number (its default, the one AcoustID uses)
        int count;                   // raw values, one per ~0.124 s of audio
        const uint32_t *raw;         // the hashes au_fingerprint_compare() compares
    } AuFingerprint;

    // What AcoustID fingerprints (fpcalc's default): the first two minutes
    #define AU_FINGERPRINT_ACOUSTID_SECONDS 120.0

    // Decode a file or URL (options may be NULL; their range, filters and HTTP headers apply, their format does not:
    // Chromaprint takes 11025 Hz mono) and fingerprint the first max_seconds of it (0 = all of it; pass
    // AU_FINGERPRINT_ACOUSTID_SECONDS for AcoustID). It blocks for the decode (about a tenth of a second for two
    // minutes of a local file); call it from a worker thread. NULL on error: *out_error (may be NULL) as
    // au_decoder_open(), AU_ERR_CANCELLED when progress returned false, AU_ERR_FILE when the audio is too short for a
    // fingerprint (a few seconds), AU_ERR_UNSUPPORTED for a live stream with max_seconds 0 or without Chromaprint.
    FFAUDIO_API const AuFingerprint *au_fingerprint_analyze(const char *path, const AuDecodeOptions *options,
                                                            double max_seconds, AuFingerprintProgressFn progress,
                                                            void *user, int *out_error);

    // NULL is fine
    FFAUDIO_API void au_fingerprint_release(const AuFingerprint *fingerprint);

    // How alike two fingerprints are: the share of matching bits (0..1) where they match best, b shifted by up to
    // max_offset_seconds either way against a (for files that start with different silence); an overlap must cover
    // at least half of the shorter one. About 0.5 is unrelated audio; the same recording gives 0.9 or more, also
    // from another format or sample rate. *out_offset_seconds (may be NULL): where b matches best, > 0 when the same
    // audio comes that much later in b. AU_ERR_INVALID_ARGUMENT for NULL or empty fingerprints, different
    // algorithms, max_offset_seconds < 0, or no long enough overlap.
    FFAUDIO_API int au_fingerprint_compare(const AuFingerprint *a, const AuFingerprint *b, double max_offset_seconds,
                                           double *out_score, double *out_offset_seconds);

#ifdef __cplusplus
} // extern "C"
#endif

#endif //FFAUDIO_DECODER_H
