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

#include "packet_queue_utils.h"
#include "chaos.h"

int packet_queue_put_private(PacketQueue *q, AVPacket *pkt)
{
    MyAVPacketList pkt1;
    int ret;

    if (ffa_load(&q->abort_request))
       return -1;


    pkt1.pkt = pkt;
    pkt1.serial = ffa_load(&q->serial);

    ret = av_fifo_write(q->pkt_list, &pkt1, 1);
    if (ret < 0)
        return ret;
    q->nb_packets++;
    q->size += pkt1.pkt->size + sizeof(pkt1);
    q->duration += pkt1.pkt->duration;
    /* XXX: should duplicate packet data in DV case */
    ffa_cond_signal(q->cond);
    return 0;
}

int packet_queue_put(PacketQueue *q, AVPacket *pkt)
{
    CHAOS("packet_queue_put");
    AVPacket *pkt1;
    int ret;

    pkt1 = av_packet_alloc();
    if (!pkt1) {
        av_packet_unref(pkt);
        return -1;
    }
    av_packet_move_ref(pkt1, pkt);

    ffa_mutex_lock(q->mutex);
    ret = packet_queue_put_private(q, pkt1);
    ffa_mutex_unlock(q->mutex);

    if (ret < 0)
        av_packet_free(&pkt1);

    return ret;
}

int packet_queue_put_nullpacket(PacketQueue *q, AVPacket *pkt, int stream_index)
{
    pkt->stream_index = stream_index;
    return packet_queue_put(q, pkt);
}

/* packet queue handling */
int packet_queue_init(PacketQueue *q)
{
    memset(q, 0, sizeof(PacketQueue));
    q->pkt_list = av_fifo_alloc2(1, sizeof(MyAVPacketList), AV_FIFO_FLAG_AUTO_GROW);
    if (!q->pkt_list)
        return AVERROR(ENOMEM);
    q->mutex = ffa_mutex_create();
    if (!q->mutex) {
        av_log(NULL, AV_LOG_FATAL, "No memory for a packet queue lock\n");
        return AVERROR(ENOMEM);
    }
    q->cond = ffa_cond_create();
    if (!q->cond) {
        av_log(NULL, AV_LOG_FATAL, "No memory for a packet queue condition\n");
        return AVERROR(ENOMEM);
    }
    ffa_store(&q->abort_request, 1);
    return 0;
}

void packet_queue_flush(PacketQueue *q)
{
    CHAOS("packet_queue_flush");
    MyAVPacketList pkt1;

    ffa_mutex_lock(q->mutex);
    if (q->pkt_list) {
        while (av_fifo_read(q->pkt_list, &pkt1, 1) >= 0)
            av_packet_free(&pkt1.pkt);
    }
    q->nb_packets = 0;
    q->size = 0;
    q->duration = 0;
    ffa_store(&q->serial, ffa_load(&q->serial) + 1);
    ffa_mutex_unlock(q->mutex);
}

void packet_queue_destroy(PacketQueue *q)
{
    if (!q) return;

    packet_queue_flush(q);
    av_fifo_freep2(&q->pkt_list);
    ffa_mutex_destroy(q->mutex);
    ffa_cond_destroy(q->cond);
}

void packet_queue_abort(PacketQueue *q)
{
    CHAOS("packet_queue_abort");
    ffa_mutex_lock(q->mutex);

    ffa_store(&q->abort_request, 1);

    ffa_cond_signal(q->cond);

    ffa_mutex_unlock(q->mutex);
}

void packet_queue_start(PacketQueue *q)
{
    ffa_mutex_lock(q->mutex);
    ffa_store(&q->abort_request, 0);
    ffa_store(&q->serial, ffa_load(&q->serial) + 1);
    ffa_mutex_unlock(q->mutex);
}

/* return < 0 if aborted, 0 if no packet and > 0 if packet.  */
int packet_queue_get(PacketQueue *q, AVPacket *pkt, int block, int *serial)
{
    CHAOS("packet_queue_get");
    MyAVPacketList pkt1;
    int ret;

    ffa_mutex_lock(q->mutex);

    for (;;) {
        if (ffa_load(&q->abort_request)) {
            ret = -1;
            break;
        }

        if (av_fifo_read(q->pkt_list, &pkt1, 1) >= 0) {
            q->nb_packets--;
            q->size -= pkt1.pkt->size + sizeof(pkt1);
            q->duration -= pkt1.pkt->duration;
            av_packet_move_ref(pkt, pkt1.pkt);
            if (serial)
                *serial = pkt1.serial;
            av_packet_free(&pkt1.pkt);
            ret = 1;
            break;
        } else if (!block) {
            ret = 0;
            break;
        } else {
            ffa_cond_wait(q->cond, q->mutex);
        }
    }
    ffa_mutex_unlock(q->mutex);
    return ret;
}