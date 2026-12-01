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
 * Waveform data (au_waveform_analyze()) on the decoder helper. The file is first gathered into fine bins, about four
 * per point sized from the duration it announces (which may be wrong), and those are reduced to the points once
 * the real length is known.
 */

#include <float.h>
#include <math.h>
#include <string.h>
#include "ffaudio_decoder.h"
#include "libavutil/common.h"
#include "libavutil/mem.h"

typedef struct Bin {
    float min, max;
    double sum_sq;
    int64_t samples;
} Bin;

typedef struct Bins {
    Bin *v;
    size_t n, cap;
} Bins;

static bool bins_push(Bins *b, const Bin *bin) {
    if (b->n == b->cap) {
        const size_t cap = b->cap ? b->cap * 2 : 1024;
        Bin *v = av_realloc_array(b->v, cap, sizeof(Bin));
        if (!v) return false;
        b->v = v;
        b->cap = cap;
    }
    b->v[b->n++] = *bin;
    return true;
}

static void bin_reset(Bin *b) {
    b->min = FLT_MAX;
    b->max = -FLT_MAX;
    b->sum_sq = 0;
    b->samples = 0;
}

static void bin_merge(Bin *into, const Bin *b) {
    if (b->samples == 0) return;
    into->min = FFMIN(into->min, b->min);
    into->max = FFMAX(into->max, b->max);
    into->sum_sq += b->sum_sq;
    into->samples += b->samples;
}

// The points from the fine bins: each point merges the bins in its share, or (fewer bins than points) takes the bin
// under its middle
static const AuWaveform *reduce(const Bins *bins, const int points, const int64_t frames, const int rate) {
    AuWaveform *w = av_mallocz(sizeof(AuWaveform) + 3 * (size_t)points * sizeof(float));
    if (!w) return NULL;
    float *mn = (float *)(w + 1), *mx = mn + points, *rms = mx + points;
    for (int p = 0; p < points; p++) {
        Bin acc;
        bin_reset(&acc);
        if (bins->n > 0) {
            size_t a = (size_t)((double)p * bins->n / points), e = (size_t)((double)(p + 1) * bins->n / points);
            if (e <= a) {
                a = FFMIN(bins->n - 1, (size_t)((p + 0.5) * bins->n / points));
                e = a + 1;
            }
            for (size_t i = a; i < e; i++) bin_merge(&acc, &bins->v[i]);
        }
        mn[p] = acc.samples ? acc.min : 0;
        mx[p] = acc.samples ? acc.max : 0;
        rms[p] = acc.samples ? (float)sqrt(acc.sum_sq / acc.samples) : 0;
    }
    w->count = points;
    w->duration = rate > 0 ? (double)frames / rate : 0;
    w->seconds_per_point = w->duration / points;
    w->min = mn;
    w->max = mx;
    w->rms = rms;
    return w;
}

const AuWaveform *au_waveform_analyze(const char *path, const AuDecodeOptions *options, const int points,
                                      const AuWaveformProgressFn progress, void *user, int *out_error) {
    int dummy;
    int *err = out_error ? out_error : &dummy;
    *err = AU_ERR_INVALID_ARGUMENT;
    if (!path || points < 1 || points > 1000000) return NULL;
    AuDecoder *d = au_decoder_open(path, options, err);
    if (!d) return NULL;
    const AuWaveform *result = NULL;
    Bins bins = {0};
    float *buf = NULL;
    const double duration = au_decoder_duration(d);
    if (duration < 0) {
        const AuMediaInfo *info = au_decoder_info(d);
        const bool live = info && info->live;   // it would never end
        au_media_info_release(info);
        if (live) {
            *err = AU_ERR_UNSUPPORTED;
            goto end;
        }
    }
    const int ch = au_decoder_channels(d), rate = au_decoder_sample_rate(d);
    const int64_t estimate = duration > 0 ? llround(duration * rate) : -1;
    const int64_t per_bin = estimate > 0 ? FFMAX(1, estimate / ((int64_t)points * 4)) : 256;
    const int block = 4096;
    *err = AU_ERR_NO_MEMORY;
    if (!(buf = av_malloc_array((size_t)block * ch, sizeof(float)))) goto end;

    Bin cur;
    bin_reset(&cur);
    int64_t in_bin = 0, frames = 0, next_report = 0;
    int n;
    while ((n = au_decoder_read(d, buf, block)) > 0) {
        for (int i = 0; i < n; i++) {
            const float *f = buf + (size_t)i * ch;
            for (int c = 0; c < ch; c++) {
                const float v = f[c];
                if (v < cur.min) cur.min = v;
                if (v > cur.max) cur.max = v;
                cur.sum_sq += (double)v * v;
            }
            cur.samples += ch;
            if (++in_bin == per_bin) {
                if (!bins_push(&bins, &cur)) goto end;
                bin_reset(&cur);
                in_bin = 0;
            }
        }
        frames += n;
        if (progress && frames >= next_report) {
            next_report = frames + rate / 10;   // about every 0.1 s of audio
            const double fraction = estimate > 0 ? FFMIN(1.0, (double)frames / estimate) : -1;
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
    if (in_bin > 0 && !bins_push(&bins, &cur)) goto end;
    if (progress) progress(1.0, user);
    if ((result = reduce(&bins, points, frames, rate))) *err = AU_OK;

end:
    av_free(buf);
    av_free(bins.v);
    au_decoder_close(d);
    return result;
}

void au_waveform_release(const AuWaveform *w) {
    av_free((void *)w);
}
