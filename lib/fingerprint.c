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
 * Audio fingerprints (au_fingerprint_analyze(), since 4.3) with Chromaprint (LGPL 2.1+), AcoustID's: the decoder
 * helper decodes at Chromaprint's own rate and channels (11025 Hz mono, as its fpcalc tool feeds it), the samples go
 * in as 16-bit, and the result is the compressed text AcoustID's lookup takes plus the raw hashes, which
 * au_fingerprint_compare() compares locally (duplicates, without a server).
 *
 * Without Chromaprint (FFAUDIO_CHROMAPRINT=OFF, or not found) the functions exist and return AU_ERR_UNSUPPORTED.
 */

#include <math.h>
#include <string.h>
#include "ffaudio_decoder.h"
#include "decoder_utils.h"
#include "once.h"
#include "threads.h"
#include "libavutil/common.h"
#include "libavutil/mem.h"
#ifdef FFAUDIO_HAVE_CHROMAPRINT
#include <chromaprint.h>
#endif

// The public block, and what compare needs that the struct does not say
typedef struct Fingerprint {
    AuFingerprint pub;
    double item_seconds;         // the time one raw value stands for
} Fingerprint;

#ifdef FFAUDIO_HAVE_CHROMAPRINT
// chromaprint_new() and _free() make and destroy the FFT plan: with FFTW (which some systems' Chromaprint uses) that is
// not thread-safe, so they are serialised (the release builds use FFmpeg's FFT, avtx)
static FfOnce made = FF_ONCE_INIT;
static FfMutex *plan_lock;
static void make_lock(void) { plan_lock = ffa_mutex_create(); }

static ChromaprintContext *context_new(void) {
    ff_once(&made, make_lock);
    if (!plan_lock) return NULL;
    ffa_mutex_lock(plan_lock);
    ChromaprintContext *c = chromaprint_new(CHROMAPRINT_ALGORITHM_DEFAULT);
    ffa_mutex_unlock(plan_lock);
    return c;
}

static void context_free(ChromaprintContext *c) {
    if (!c) return;
    ffa_mutex_lock(plan_lock);
    chromaprint_free(c);
    ffa_mutex_unlock(plan_lock);
}

// One block: the struct, the raw values, the text
static const AuFingerprint *make_result(ChromaprintContext *c, const double duration, const double seconds,
                                        int *err) {
    char *text = NULL;
    uint32_t *raw = NULL;
    int count = 0;
    if (!chromaprint_get_fingerprint(c, &text) || !chromaprint_get_raw_fingerprint(c, &raw, &count) || count < 0) {
        if (text) chromaprint_dealloc(text);
        if (raw) chromaprint_dealloc(raw);
        *err = AU_ERR_FILE;   // too little audio for a fingerprint
        return NULL;
    }
    const size_t text_len = strlen(text) + 1;
    Fingerprint *fp = av_mallocz(sizeof(Fingerprint) + (size_t)count * sizeof(uint32_t) + text_len);
    if (!fp) {
        chromaprint_dealloc(text);
        chromaprint_dealloc(raw);
        *err = AU_ERR_NO_MEMORY;
        return NULL;
    }
    uint32_t *raw_copy = (uint32_t *)(fp + 1);
    char *text_copy = (char *)(raw_copy + count);
    if (count) memcpy(raw_copy, raw, (size_t)count * sizeof(uint32_t));
    memcpy(text_copy, text, text_len);
    chromaprint_dealloc(text);
    chromaprint_dealloc(raw);
    fp->pub.text = text_copy;
    fp->pub.duration = duration;
    fp->pub.seconds = seconds;
    // The one asked for: chromaprint_get_algorithm() is declared but missing from Chromaprint 1.5's library
    fp->pub.algorithm = CHROMAPRINT_ALGORITHM_DEFAULT;
    fp->pub.count = count;
    fp->pub.raw = raw_copy;
    fp->item_seconds = chromaprint_get_item_duration_ms(c) / 1000.0;
    *err = AU_OK;
    return &fp->pub;
}
#endif

const AuFingerprint *au_fingerprint_analyze(const char *path, const AuDecodeOptions *options, const double max_seconds,
                                            const AuFingerprintProgressFn progress, void *user, int *out_error) {
    int dummy;
    int *err = out_error ? out_error : &dummy;
    *err = AU_ERR_INVALID_ARGUMENT;
    if (!path || !(max_seconds >= 0) || !isfinite(max_seconds)) return NULL;
#ifndef FFAUDIO_HAVE_CHROMAPRINT
    (void)options; (void)progress; (void)user;
    *err = AU_ERR_UNSUPPORTED;
    return NULL;
#else
    ChromaprintContext *c = context_new();
    if (!c) {
        *err = AU_ERR_NO_MEMORY;
        return NULL;
    }
    const int rate = chromaprint_get_sample_rate(c), channels = chromaprint_get_num_channels(c);
    const AuFingerprint *result = NULL;
    float *buf = NULL;
    int16_t *pcm = NULL;
    AuDecoder *d = ff_decoder_open_format(path, options, channels, rate, err);
    if (!d) goto end;
    const double duration = au_decoder_duration(d);
    if (duration < 0) {
        const AuMediaInfo *info = au_decoder_info(d);
        const bool live = info && info->live;
        au_media_info_release(info);
        if (live && max_seconds <= 0) {   // it would never end
            *err = AU_ERR_UNSUPPORTED;
            goto end;
        }
    }
    const int block = 4096;
    *err = AU_ERR_NO_MEMORY;
    if (!(buf = av_malloc_array((size_t)block * channels, sizeof(float))) ||
        !(pcm = av_malloc_array((size_t)block * channels, sizeof(int16_t))))
        goto end;
    if (!chromaprint_start(c, rate, channels)) {
        *err = AU_ERR_INVALID_ARGUMENT;
        goto end;
    }
    const int64_t limit = max_seconds > 0 ? llround(max_seconds * rate) : INT64_MAX;
    const double target = max_seconds > 0 ? (duration > 0 ? FFMIN(max_seconds, duration) : max_seconds) : duration;
    int64_t frames = 0, next_report = 0;
    int n = 0;
    while (frames < limit && (n = au_decoder_read(d, buf, (int)FFMIN((int64_t)block, limit - frames))) > 0) {
        for (int i = 0; i < n * channels; i++) {
            const float v = buf[i] * 32767.0f;
            pcm[i] = (int16_t)(v >= 32767.0f ? 32767 : (v <= -32768.0f ? -32768 : lrintf(v)));
        }
        if (!chromaprint_feed(c, pcm, n * channels)) {
            *err = AU_ERR_NO_MEMORY;
            goto end;
        }
        frames += n;
        if (progress && frames >= next_report) {
            next_report = frames + rate / 10;   // about every 0.1 s of audio
            const double fraction = target > 0 ? FFMIN(1.0, (double)frames / rate / target) : -1;
            if (!progress(fraction, user)) {
                *err = AU_ERR_CANCELLED;
                goto end;
            }
        }
    }
    if (n < 0) {
        *err = n;
        goto end;
    }
    if (!chromaprint_finish(c)) {
        *err = AU_ERR_FILE;
        goto end;
    }
    if (progress) progress(1.0, user);
    // The whole length: what the file says, or what was decoded when it said nothing and all of it was read
    const double whole = duration >= 0 ? duration : (frames < limit ? (double)frames / rate : -1);
    result = make_result(c, whole, (double)frames / rate, err);

end:
    av_free(buf);
    av_free(pcm);
    au_decoder_close(d);
    context_free(c);
    return result;
#endif
}

void au_fingerprint_release(const AuFingerprint *fingerprint) {
    av_free((void *)fingerprint);
}

static int popcount32(uint32_t x) {
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_popcount(x);
#else
    int n = 0;
    for (; x; x &= x - 1) n++;
    return n;
#endif
}

int au_fingerprint_compare(const AuFingerprint *a, const AuFingerprint *b, const double max_offset_seconds,
                           double *out_score, double *out_offset_seconds) {
    if (out_score) *out_score = 0;
    if (out_offset_seconds) *out_offset_seconds = 0;
    if (!a || !b || a->count <= 0 || b->count <= 0 || a->algorithm != b->algorithm || !(max_offset_seconds >= 0) ||
        !isfinite(max_offset_seconds))
        return AU_ERR_INVALID_ARGUMENT;
    const double item = ((const Fingerprint *)a)->item_seconds > 0 ? ((const Fingerprint *)a)->item_seconds : 0.1238;
    const int max_shift = (int)FFMIN((double)(a->count + b->count), floor(max_offset_seconds / item));
    // Overlaps shorter than half the shorter fingerprint say too little
    const int min_overlap = FFMAX(1, FFMIN(a->count, b->count) / 2);
    double best = -1;
    int best_shift = 0;
    // Shifts 0, 1, -1, 2, -2, ...: of equally good matches (a steady tone matches itself anywhere) the nearest wins
    for (int k = 0; k <= 2 * max_shift; k++) {
        const int shift = (k % 2 ? 1 : -1) * ((k + 1) / 2);   // a[i] against b[i + shift]
        const int i0 = FFMAX(0, -shift), i1 = FFMIN(a->count, b->count - shift);
        const int overlap = i1 - i0;
        if (overlap < min_overlap) continue;
        int64_t bits = 0;
        for (int i = i0; i < i1; i++) bits += popcount32(a->raw[i] ^ b->raw[i + shift]);
        const double score = 1.0 - (double)bits / (32.0 * overlap);
        if (score > best) {
            best = score;
            best_shift = shift;
        }
    }
    if (best < 0) return AU_ERR_INVALID_ARGUMENT;   // no overlap long enough within max_offset_seconds
    if (out_score) *out_score = best;
    if (out_offset_seconds) *out_offset_seconds = best_shift * item;
    return AU_OK;
}
