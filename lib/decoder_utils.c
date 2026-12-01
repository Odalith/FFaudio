/*
* Copyright (c) 2003 Fabrice Bellard, 2025 Odalith
 *
 * This file was part of FFmpeg, particularly FFplay.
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

#include "decoder_utils.h"

void decoder_destroy(Decoder *d) {
    av_packet_free(&d->pkt);
    avcodec_free_context(&d->avctx);
}

int decoder_init(Decoder *d, AVCodecContext *avctx, PacketQueue *queue, DecoderGetPacket get_packet, void *ctx) {
    memset(d, 0, sizeof(Decoder));
    d->pkt = av_packet_alloc();
    if (!d->pkt)
        return AVERROR(ENOMEM);
    d->avctx = avctx;
    d->queue = queue;
    d->get_packet = get_packet;
    d->get_ctx = ctx;
    d->start_pts = AV_NOPTS_VALUE;
    d->pkt_serial = -1;
    return 0;
}

int decoder_decode_frame(Decoder *d, AVFrame *frame) {
    int ret = AVERROR(EAGAIN);

    for (;;) {
        if (packet_queue_serial(d->queue) == d->pkt_serial) {
            do {
                if (packet_queue_aborted(d->queue))
                    return -1;

                ret = avcodec_receive_frame(d->avctx, frame);
                if (ret >= 0) {
                    AVRational tb = (AVRational){1, frame->sample_rate};
                    if (frame->pts != AV_NOPTS_VALUE)
                        frame->pts = av_rescale_q(frame->pts, d->avctx->pkt_timebase, tb);
                    else if (d->next_pts != AV_NOPTS_VALUE)
                        frame->pts = av_rescale_q(d->next_pts, d->next_pts_tb, tb);
                    if (frame->pts != AV_NOPTS_VALUE) {
                        d->next_pts = frame->pts + frame->nb_samples;
                        d->next_pts_tb = tb;
                    }
                }

                if (ret == AVERROR_EOF) {
                    d->finished = d->pkt_serial;
                    avcodec_flush_buffers(d->avctx);
                    return 0;
                }
                if (ret >= 0)
                    return 1;
            } while (ret != AVERROR(EAGAIN));
        }

        do {
            if (d->packet_pending) {
                d->packet_pending = 0;
            } else {
                int old_serial = d->pkt_serial;
                if (d->get_packet(d->get_ctx, d->pkt, &d->pkt_serial) < 0)
                    return -1;
                if (old_serial != d->pkt_serial) {
                    avcodec_flush_buffers(d->avctx);
                    d->finished = 0;
                    d->next_pts = d->start_pts;
                    d->next_pts_tb = d->start_pts_tb;
                }
            }
            if (packet_queue_serial(d->queue) == d->pkt_serial)
                break;
            av_packet_unref(d->pkt);
        } while (1);

        if (avcodec_send_packet(d->avctx, d->pkt) == AVERROR(EAGAIN)) {
            av_log(d->avctx, AV_LOG_ERROR, "Receive_frame and send_packet both returned EAGAIN, which is an API violation.\n");
            d->packet_pending = 1; // sent again on the next call instead of being lost
        } else {
            av_packet_unref(d->pkt);
        }
    }
}

// Keep `keep` samples of a frame from sample `head` on; `cut` is a spare frame for a cut at the head. False (frame
// unreferenced) when that fails.
bool ff_cut_frame(AVFrame *frame, AVFrame *cut, const int head, const int keep) {
    if (head <= 0) {
        frame->nb_samples = keep;
        return true;
    }
    av_frame_unref(cut);
    cut->format = frame->format;
    cut->sample_rate = frame->sample_rate;
    cut->nb_samples = keep;
    if (av_channel_layout_copy(&cut->ch_layout, &frame->ch_layout) < 0 || av_frame_get_buffer(cut, 0) < 0 ||
        av_frame_copy_props(cut, frame) < 0) {
        av_frame_unref(cut);
        av_frame_unref(frame);
        return false;
    }
    av_samples_copy(cut->extended_data, frame->extended_data, 0, head, keep, frame->ch_layout.nb_channels,
                    frame->format);
    av_frame_unref(frame);
    av_frame_move_ref(frame, cut);
    return true;
}
