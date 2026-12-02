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
 * The decoder helper (au_decoder_*()): a file decoded on the caller's thread, without the player. Read, decode,
 * trim to the range or seek target (exact at the file's rate, like the player's trimmer in track.c but without its
 * serials, loops and resampling margins), then one filter graph converts to the format asked for and runs the
 * application's filters. The graph is rebuilt when the decoded format changes (chained Ogg) and after a seek.
 */

#include <math.h>
#include <string.h>
#include "ffaudio_decoder.h"
#include "atomics.h"
#include "decoder_utils.h"
#include "filtergraph.h"
#include "metadata.h"
#include "probe.h"
#include "libavfilter/buffersink.h"
#include "libavfilter/buffersrc.h"

struct AuDecodeOptions {
    int channels, sample_rate;          // 0 = the file's
    double start_seconds, length_seconds;
    char *filters;
    char *http_headers;
};

struct AuDecoder {
    char *path;
    AVFormatContext *ic;
    AVCodecContext *dec;
    int stream;
    bool chained_ogg;
    AVPacket *pkt;
    AVFrame *frame, *cut, *out, *pending;
    FfAtomic interrupted;

    // Output
    char *filters;
    bool use_soxr;
    int out_rate;
    AVChannelLayout out_layout;
    FilterChain graph;
    bool graph_flushed;                 // the end was sent into the graph
    int in_rate, in_format;             // the graph's input
    AVChannelLayout in_layout;          // as the frames had it (unspecified layouts are replaced for the graph)
    int64_t graph_samples;              // input samples sent since the graph was built (their pts)
    int out_used;                       // samples of `out` already handed out

    // The range and the trimmer, in samples of file_rate counted from the container's start
    int file_rate;
    bool has_range;
    int64_t start_sample, end_sample;   // end: INT64_MAX = to the end of the file
    int64_t pts_offset, ts_tol;
    double preroll_s;
    double origin_s;                    // start_sample / file_rate
    int64_t floor;                      // first sample to keep, INT64_MIN = no limit
    int64_t next;                       // the sample expected next, AV_NOPTS_VALUE = unknown
    int64_t base;                       // where frames without timestamps start after a seek
    bool range_done;                    // a frame reached the end of the range: nothing more is decoded

    bool demux_eof, decoder_eof, ended;
    int error;                          // sticky AU_RESULT once something failed

    bool live, seekable;
    double duration_s;
    double position_base_s;             // range time of the last seek (0 from the start)
    int64_t frames_out;                 // frames handed out since then
};

//+-----------------------------------------------------+
//| Options                                             |
//+-----------------------------------------------------+

AuDecodeOptions *au_decode_options_create(void) {
    return av_mallocz(sizeof(AuDecodeOptions));
}

void au_decode_options_free(AuDecodeOptions *o) {
    if (!o) return;
    av_free(o->filters);
    av_free(o->http_headers);
    av_free(o);
}

static int set_string(char **field, const char *s) {
    char *copy = NULL;
    if (s && s[0] && !(copy = av_strdup(s))) return AU_ERR_NO_MEMORY;
    av_free(*field);
    *field = copy;
    return AU_OK;
}

int au_decode_options_set_format(AuDecodeOptions *o, const int channels, const int sample_rate) {
    if (!o || channels < 0 || channels > 8 || (sample_rate != 0 && (sample_rate < 8000 || sample_rate > 384000)))
        return AU_ERR_INVALID_ARGUMENT;
    o->channels = channels;
    o->sample_rate = sample_rate;
    return AU_OK;
}

int au_decode_options_set_range(AuDecodeOptions *o, const double start_seconds, const double length_seconds) {
    if (!o || !isfinite(start_seconds) || !isfinite(length_seconds) || start_seconds < 0 || length_seconds < 0)
        return AU_ERR_INVALID_ARGUMENT;
    o->start_seconds = start_seconds;
    o->length_seconds = length_seconds;
    return AU_OK;
}

int au_decode_options_set_filters(AuDecodeOptions *o, const char *filters) {
    if (!o || au_validate_filters(filters) != AU_OK) return AU_ERR_INVALID_ARGUMENT;
    return set_string(&o->filters, filters);
}

int au_decode_options_set_http_headers(AuDecodeOptions *o, const char *headers) {
    if (!o) return AU_ERR_INVALID_ARGUMENT;
    return set_string(&o->http_headers, headers);
}

//+-----------------------------------------------------+
//| Decoding                                            |
//+-----------------------------------------------------+

static int interrupt_cb(void *opaque) {
    return ffa_load(&((AuDecoder *)opaque)->interrupted) != 0;
}

static int fail(AuDecoder *d, const int result) {
    if (!d->error) d->error = ffa_load(&d->interrupted) ? AU_ERR_CANCELLED : result;
    return d->error;
}

// Seek the demuxer to file sample `sample` (from the container's start); 0 or < 0
static int seek_sample(AuDecoder *d, const int64_t sample) {
    int64_t target = av_rescale(sample, AV_TIME_BASE, d->file_rate);
    if (d->ic->start_time != AV_NOPTS_VALUE) target += d->ic->start_time;
    return avformat_seek_file(d->ic, -1, INT64_MIN, target, INT64_MAX, 0);
}

// Start decoding at file sample `target` exactly: the demuxer goes there less the preroll (or to the start, when it
// can not), the trimmer drops what comes before
static int start_at(AuDecoder *d, const int64_t target) {
    int64_t base = FFMAX(0, target - (int64_t)llround(d->preroll_s * d->file_rate));
    if (seek_sample(d, base) < 0) {
        if (seek_sample(d, 0) < 0) return -1;
        base = 0;
    }
    avcodec_flush_buffers(d->dec);
    free_filter_chain(&d->graph);
    av_frame_unref(d->out);
    av_frame_unref(d->pending);
    d->out_used = 0;
    d->graph_flushed = false;
    d->floor = target > 0 || d->has_range ? target : INT64_MIN;
    d->next = AV_NOPTS_VALUE;
    d->base = base;
    d->range_done = false;
    d->demux_eof = d->decoder_eof = d->ended = false;
    return 0;
}

// The next decoded frame of the audio stream into d->frame: 1, 0 when the decoder is drained, < 0 on errors
static int decode_next(AuDecoder *d) {
    for (;;) {
        int ret = avcodec_receive_frame(d->dec, d->frame);
        if (ret >= 0) return 1;
        if (ret == AVERROR_EOF) return 0;
        if (ret == AVERROR_INVALIDDATA) continue;   // a damaged frame: skipped
        if (ret != AVERROR(EAGAIN)) return fail(d, AU_ERR_FILE);
        if (d->demux_eof) return 0;                  // drained (a decoder that never says EOF)
        ret = av_read_frame(d->ic, d->pkt);
        if (ret < 0) {
            if (ffa_load(&d->interrupted)) return fail(d, AU_ERR_CANCELLED);
            // A failed read (disk error, a transfer that broke off after its reconnects) is not the end of the file
            if (ret != AVERROR_EOF && d->ic->pb && d->ic->pb->error < 0 && d->ic->pb->error != AVERROR_EOF)
                return fail(d, AU_ERR_FILE);
            d->demux_eof = true;
            avcodec_send_packet(d->dec, NULL);
            continue;
        }
        if (d->pkt->stream_index == d->stream) {
            ret = avcodec_send_packet(d->dec, d->pkt);
            if (ret < 0 && ret != AVERROR(EAGAIN) && ret != AVERROR_INVALIDDATA) {
                av_packet_unref(d->pkt);
                return fail(d, AU_ERR_FILE);
            }
        }
        av_packet_unref(d->pkt);
    }
}

// Cut d->frame to what is decoded for the application: from the floor (range start or seek target) up to the range
// end. False when nothing of it is kept (then it is unreferenced).
static bool trim(AuDecoder *d) {
    AVFrame *f = d->frame;
    if (d->floor == INT64_MIN && !d->has_range) return true;   // nothing to cut: the frame passes untouched
    if (f->sample_rate != d->file_rate) return true;           // another part of a chained file: not cut
    const int64_t n = f->nb_samples;
    int64_t s0;
    if (f->pts != AV_NOPTS_VALUE) {
        const int64_t p = av_rescale_q(f->pts, d->ic->streams[d->stream]->time_base, (AVRational){ 1, d->file_rate })
                          - d->pts_offset;
        s0 = d->next != AV_NOPTS_VALUE && llabs(p - d->next) <= d->ts_tol ? d->next : p;
    }
    else s0 = d->next != AV_NOPTS_VALUE ? d->next : d->base;
    d->next = s0 + n;
    if (d->end_sample != INT64_MAX && s0 + n >= d->end_sample) d->range_done = true;
    const int64_t lo = FFMAX(s0, d->floor), hi = FFMIN(s0 + n, d->end_sample);
    if (hi <= lo) {
        av_frame_unref(f);
        return false;
    }
    if (!ff_cut_frame(f, d->cut, (int)(lo - s0), (int)(hi - lo))) return false;
    if (!d->has_range) d->floor = INT64_MIN;   // a seek target is reached: no more cutting
    return true;
}

static bool same_format(const AuDecoder *d, const AVFrame *f) {
    return f->sample_rate == d->in_rate && f->format == d->in_format && !av_channel_layout_compare(&d->in_layout,
                                                                                                    &f->ch_layout);
}

// A new graph for the format of frame f
static int build_graph(AuDecoder *d, const AVFrame *f) {
    free_filter_chain(&d->graph);
    av_channel_layout_uninit(&d->in_layout);
    if (av_channel_layout_copy(&d->in_layout, &f->ch_layout) < 0) return AU_ERR_NO_MEMORY;
    AVChannelLayout layout = {0};
    if (f->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC || !av_channel_layout_check(&f->ch_layout))
        av_channel_layout_default(&layout, f->ch_layout.nb_channels);
    else if (av_channel_layout_copy(&layout, &f->ch_layout) < 0) return AU_ERR_NO_MEMORY;
    char layout_str[128], args[512];
    int ret = av_channel_layout_describe(&layout, layout_str, sizeof(layout_str));
    av_channel_layout_uninit(&layout);
    if (ret < 0) return AU_ERR_FILE;
    ret = snprintf(args, sizeof(args), "sample_rate=%d:sample_fmt=%s:time_base=1/%d:channel_layout=%s",
                   f->sample_rate, av_get_sample_fmt_name(f->format), f->sample_rate, layout_str);
    if (ret < 0 || ret >= (int)sizeof(args)) return AU_ERR_FILE;
    ret = build_decode_graph(&d->graph, args, d->filters, d->use_soxr, d->out_rate, &d->out_layout);
    if (ret < 0) {
        ff_log(AU_LOG_ERROR, "%s: can not convert to the format asked for: %s", d->path, av_err2str(ret));
        return ret == AVERROR(ENOMEM) ? AU_ERR_NO_MEMORY : AU_ERR_FILE;
    }
    d->in_rate = f->sample_rate;
    d->in_format = f->format;
    d->graph_samples = 0;
    d->graph_flushed = false;
    return AU_OK;
}

static int push(AuDecoder *d, AVFrame *f) {
    f->pts = d->graph_samples;
    d->graph_samples += f->nb_samples;
    const int ret = av_buffersrc_add_frame(d->graph.src, f);   // takes the frame's data
    if (ret < 0) {
        av_frame_unref(f);
        return fail(d, ret == AVERROR(ENOMEM) ? AU_ERR_NO_MEMORY : AU_ERR_FILE);
    }
    return AU_OK;
}

// Feed the graph: one more decoded frame, or the end. AU_OK, or an error.
static int feed(AuDecoder *d) {
    if (d->pending->nb_samples > 0 || d->pending->buf[0]) return AU_OK;   // waits for the old graph to drain
    for (;;) {
        int got = 0;
        if (!d->range_done && !d->decoder_eof) {
            got = decode_next(d);
            if (got < 0) return got;
            if (got == 0) d->decoder_eof = true;
        }
        if (got == 0) {
            if (d->graph.graph && !d->graph_flushed) {
                d->graph_flushed = true;
                if (av_buffersrc_add_frame(d->graph.src, NULL) < 0) return fail(d, AU_ERR_FILE);
                return AU_OK;
            }
            if (!d->graph.graph) d->ended = true;   // no audio at all (or none in the range)
            return AU_OK;
        }
        if (!trim(d)) continue;
        if (!d->graph.graph) {
            const int ret = build_graph(d, d->frame);
            if (ret != AU_OK) { av_frame_unref(d->frame); return fail(d, ret); }
        }
        else if (!same_format(d, d->frame)) {
            // Flush what the old graph holds first; the frame waits in `pending`
            av_frame_move_ref(d->pending, d->frame);
            d->graph_flushed = true;
            if (av_buffersrc_add_frame(d->graph.src, NULL) < 0) return fail(d, AU_ERR_FILE);
            return AU_OK;
        }
        return push(d, d->frame);
    }
}

int au_decoder_read(AuDecoder *d, float *out, const int frames) {
    if (!d || !out || frames <= 0) return AU_ERR_INVALID_ARGUMENT;
    if (ffa_load(&d->interrupted)) return fail(d, AU_ERR_CANCELLED);
    if (d->error) return d->error;
    const int ch = d->out_layout.nb_channels;
    int filled = 0;
    while (filled < frames) {
        if (d->out->buf[0] && d->out_used < d->out->nb_samples) {
            const int n = FFMIN(d->out->nb_samples - d->out_used, frames - filled);
            memcpy(out + (size_t)filled * ch, (const float *)d->out->data[0] + (size_t)d->out_used * ch,
                   (size_t)n * ch * sizeof(float));
            d->out_used += n;
            filled += n;
            continue;
        }
        av_frame_unref(d->out);
        d->out_used = 0;
        if (d->ended) break;
        if (d->graph.graph) {
            const int ret = av_buffersink_get_frame(d->graph.sink, d->out);
            if (ret >= 0) continue;
            if (ret == AVERROR_EOF) {
                free_filter_chain(&d->graph);
                if (d->pending->buf[0]) {
                    // The format changed: the next graph starts with the frame that changed it
                    const int r = build_graph(d, d->pending);
                    if (r != AU_OK) return fail(d, r);
                    av_frame_move_ref(d->frame, d->pending);
                    if (push(d, d->frame) != AU_OK) return d->error;
                }
                else d->ended = true;
                continue;
            }
            if (ret != AVERROR(EAGAIN)) return fail(d, AU_ERR_FILE);
        }
        const int ret = feed(d);
        if (ret != AU_OK) {
            if (filled > 0) break;   // hand out what there is; the error comes with the next call
            return ret;
        }
    }
    d->frames_out += filled;
    return filled;
}

int au_decoder_seek(AuDecoder *d, double seconds) {
    if (!d || !isfinite(seconds)) return AU_ERR_INVALID_ARGUMENT;
    if (ffa_load(&d->interrupted)) return fail(d, AU_ERR_CANCELLED);
    if (d->error) return d->error;
    if (!d->seekable) return AU_ERR_UNSUPPORTED;
    seconds = FFMAX(0.0, seconds);
    if (d->duration_s >= 0) seconds = FFMIN(seconds, d->duration_s);
    const int64_t target = d->start_sample + llround(seconds * d->file_rate);
    if (start_at(d, target) < 0) {
        ff_log(AU_LOG_WARNING, "%s: could not seek to %.3f s", d->path, seconds);
        return fail(d, AU_ERR_FILE);
    }
    d->position_base_s = seconds;
    d->frames_out = 0;
    return AU_OK;
}

static void decoder_free(AuDecoder *d) {
    if (!d) return;
    free_filter_chain(&d->graph);
    av_frame_free(&d->frame);
    av_frame_free(&d->cut);
    av_frame_free(&d->out);
    av_frame_free(&d->pending);
    av_packet_free(&d->pkt);
    avcodec_free_context(&d->dec);
    avformat_close_input(&d->ic);
    av_channel_layout_uninit(&d->out_layout);
    av_channel_layout_uninit(&d->in_layout);
    av_free(d->filters);
    av_free(d->path);
    av_free(d);
}

AuDecoder *au_decoder_open(const char *path, const AuDecodeOptions *options, int *out_error) {
    int dummy;
    int *err = out_error ? out_error : &dummy;
    *err = AU_ERR_INVALID_ARGUMENT;
    if (!path || !path[0]) return NULL;
    const AuDecodeOptions none = {0};
    const AuDecodeOptions *o = options ? options : &none;

    AuDecoder *d = av_mallocz(sizeof(AuDecoder));
    *err = AU_ERR_NO_MEMORY;
    if (!d) return NULL;
    d->stream = -1;
    if (!(d->path = av_strdup(path)) || (o->filters && !(d->filters = av_strdup(o->filters))) ||
        !(d->pkt = av_packet_alloc()) || !(d->frame = av_frame_alloc()) || !(d->cut = av_frame_alloc()) ||
        !(d->out = av_frame_alloc()) || !(d->pending = av_frame_alloc()))
        goto fail;

    const AVIOInterruptCB interrupt = { interrupt_cb, d };
    FfOpenStep failed;
    int ret = ff_open_audio_input(path, o->http_headers, &interrupt, &d->ic, &d->stream, &d->chained_ogg, &failed);
    if (ret < 0) {
        *err = ret == AVERROR(ENOMEM) ? AU_ERR_NO_MEMORY : AU_ERR_FILE;
        goto fail;
    }
    if ((ret = ff_open_decoder(d->ic->streams[d->stream], 4, &d->dec)) < 0) {
        *err = ret == AVERROR(ENOMEM) ? AU_ERR_NO_MEMORY : AU_ERR_FILE;
        goto fail;
    }
    d->file_rate = d->dec->sample_rate;
    if (d->file_rate <= 0 || d->dec->ch_layout.nb_channels <= 0) {
        *err = AU_ERR_FILE;
        goto fail;
    }

    const bool has_duration = d->ic->duration != AV_NOPTS_VALUE && d->ic->duration > 0;
    d->live = au_is_network_url(path) && !has_duration;
    d->seekable = !d->live && !d->chained_ogg;
    const bool wants_range = o->start_seconds > 0 || o->length_seconds > 0;
    if (wants_range && d->live) {
        ff_log(AU_LOG_ERROR, "%s: a live stream has no range to decode", path);
        *err = AU_ERR_UNSUPPORTED;
        goto fail;
    }

    // Output format
    d->out_rate = o->sample_rate > 0 ? o->sample_rate : d->file_rate;
    if (o->channels > 0) av_channel_layout_default(&d->out_layout, o->channels);
    else if (d->dec->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC || !av_channel_layout_check(&d->dec->ch_layout))
        av_channel_layout_default(&d->out_layout, d->dec->ch_layout.nb_channels);
    else if (av_channel_layout_copy(&d->out_layout, &d->dec->ch_layout) < 0) goto fail;
    if (d->out_layout.nb_channels > 8) {
        // More than the player and the options allow (e.g. 22.2): mixed down to 7.1
        av_channel_layout_uninit(&d->out_layout);
        d->out_layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_7POINT1;
    }
    d->use_soxr = filtergraph_soxr_available();
    d->in_format = -1;

    // The range in samples of the file's rate, as the player works it out (track.c, range_set_rate())
    const AVStream *st = d->ic->streams[d->stream];
    const AVCodecParameters *par = st->codecpar;
    const AVCodecDescriptor *desc = avcodec_descriptor_get(par->codec_id);
    if (par->seek_preroll > 0 && par->sample_rate > 0) d->preroll_s = (double)par->seek_preroll / par->sample_rate;
    else if (desc && (desc->props & AV_CODEC_PROP_LOSSY)) d->preroll_s = 0.1;
    d->pts_offset = d->ic->start_time != AV_NOPTS_VALUE
        ? av_rescale_rnd(d->ic->start_time, d->file_rate, AV_TIME_BASE, AV_ROUND_NEAR_INF) : 0;
    const int64_t unit = st->time_base.num > 0 && st->time_base.den > 0
        ? av_rescale_rnd(st->time_base.num, d->file_rate, st->time_base.den, AV_ROUND_UP) : 1;
    d->ts_tol = FFMAX(1, unit) + 1;
    d->has_range = wants_range;
    d->start_sample = wants_range ? llround(o->start_seconds * d->file_rate) : 0;
    d->end_sample = o->length_seconds > 0 ? llround((o->start_seconds + o->length_seconds) * d->file_rate)
                                          : INT64_MAX;
    d->origin_s = (double)d->start_sample / d->file_rate;
    const double file_s = has_duration ? d->ic->duration / (double)AV_TIME_BASE : -1;
    double dur = file_s >= 0 ? FFMAX(0.0, file_s - d->origin_s) : -1;
    if (d->end_sample != INT64_MAX) {
        const double len = (double)(d->end_sample - d->start_sample) / d->file_rate;
        dur = dur >= 0 ? FFMIN(dur, len) : len;
    }
    d->duration_s = d->live ? -1 : dur;
    d->floor = d->has_range ? d->start_sample : INT64_MIN;
    d->next = AV_NOPTS_VALUE;
    if (d->start_sample > 0) {
        if (d->seekable) {
            if (start_at(d, d->start_sample) < 0)
                ff_log(AU_LOG_WARNING, "%s: could not seek to %.3f s, decoding from the start", path, d->origin_s);
        }
        // A chained Ogg file can not seek: decoded from the start, the trimmer drops what comes before the range
    }
    *err = AU_OK;
    return d;

fail:
    decoder_free(d);
    return NULL;
}

AuDecoder *ff_decoder_open_format(const char *path, const AuDecodeOptions *options, const int channels,
                                  const int sample_rate, int *out_error) {
    AuDecodeOptions o = options ? *options : (AuDecodeOptions){0};   // the strings stay the caller's: only read
    o.channels = channels;
    o.sample_rate = sample_rate;
    return au_decoder_open(path, &o, out_error);
}

int au_decoder_channels(const AuDecoder *d) { return d ? d->out_layout.nb_channels : 0; }
int au_decoder_sample_rate(const AuDecoder *d) { return d ? d->out_rate : 0; }
double au_decoder_duration(const AuDecoder *d) { return d ? d->duration_s : -1; }

double au_decoder_position(const AuDecoder *d) {
    return d && d->out_rate > 0 ? d->position_base_s + (double)d->frames_out / d->out_rate : 0;
}

const AuMediaInfo *au_decoder_info(const AuDecoder *d) {
    if (!d) return NULL;
    MediaDraft draft;
    if (media_draft_from_context(&draft, d->ic, d->stream, d->path, d->chained_ogg) < 0) return NULL;
    const AuMediaInfo *info = media_info_freeze(&draft);
    media_draft_free(&draft);
    return info;
}

void au_decoder_interrupt(AuDecoder *d) {
    if (d) ffa_store(&d->interrupted, 1);
}

void au_decoder_close(AuDecoder *d) {
    decoder_free(d);
}
