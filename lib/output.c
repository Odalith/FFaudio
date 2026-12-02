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
 * The output, whatever the backend (output.h): opening and closing it, the mixer's buffers and the output format the
 * tracks convert to. Control thread.
 */

#include "output.h"
#include "chaos.h"

#define VOLUME_RAMP_SECONDS 0.010

// SDL's channel order for each channel count (SDL_audio.h; the same in SDL2 and SDL3), as an FFmpeg layout.
// FFmpeg's native order sorts channels by their bit, which gives the same order in every case.
AVChannelLayout output_channel_layout(const int channels) {
    switch (channels) {
        case 1: return (AVChannelLayout)AV_CHANNEL_LAYOUT_MONO;
        case 2: return (AVChannelLayout)AV_CHANNEL_LAYOUT_STEREO;
        case 3: return (AVChannelLayout)AV_CHANNEL_LAYOUT_2POINT1;                    // FL FR LFE
        case 4: return (AVChannelLayout)AV_CHANNEL_LAYOUT_QUAD;                       // FL FR BL BR
        case 5: return (AVChannelLayout)AV_CHANNEL_LAYOUT_MASK(5,                     // FL FR LFE BL BR (4.1)
                    AV_CH_FRONT_LEFT | AV_CH_FRONT_RIGHT | AV_CH_LOW_FREQUENCY | AV_CH_BACK_LEFT | AV_CH_BACK_RIGHT);
        case 6: return (AVChannelLayout)AV_CHANNEL_LAYOUT_5POINT1;                    // FL FR FC LFE SL SR
        case 7: return (AVChannelLayout)AV_CHANNEL_LAYOUT_6POINT1;
        case 8: return (AVChannelLayout)AV_CHANNEL_LAYOUT_7POINT1;
        default: return (AVChannelLayout)AV_CHANNEL_LAYOUT_STEREO;
    }
}

static int format_bytes(const OutputFormat f) {
    switch (f) {
        case OUT_S16: return 2;
        case OUT_U8:  return 1;
        case OUT_S32:
        case OUT_F32:
        default:      return 4;
    }
}

static const char *format_name(const OutputFormat f) {
    switch (f) {
        case OUT_S16: return "s16";
        case OUT_S32: return "s32";
        case OUT_U8:  return "u8";
        case OUT_F32:
        default:      return "float";
    }
}

void output_set_running(AudioPlayer *ap, const bool running) {
    CHAOS("output_set_running");
    if (!ap->device_open || ap->device_running == running) return;
    ap->device_running = running;
    ap->output->set_running(ap, running);
}

void output_close(AudioPlayer *ap) {
    CHAOS("output_close");
    if (ap->device_open) {
        ap->output->close(ap); // waits for a running callback
        ap->device_open = false;
    }
    ap->device_running = false;

    ffa_mutex_lock(ap->format_mutex);
    ap->output_ready = false;
    av_freep(&ap->device_in_use);
    ffa_mutex_unlock(ap->format_mutex);

    av_freep(&ap->mixer.mix_buf);
    av_freep(&ap->mixer.voice_buf);
    ap->mixer.buf_frames = 0;
}

int output_open(AudioPlayer *ap, const bool use_default, const char *device_name, const int device_index) {
    CHAOS("output_open");
    OutputOpened got = {0};
    // A forced channel count / rate (au_set_output_format()) wins over the device's preference; the backend converts
    const int ret = ap->output->open(ap, use_default, device_name, device_index, ap->output_channels,
                                     ap->output_sample_rate, &got);
    if (ret < 0) {
        av_free(got.name);
        return ret;
    }

    Mixer *m = &ap->mixer;
    m->rate = got.rate;
    m->channels = got.channels;
    m->format = got.format;
    m->bytes_per_sample = format_bytes(got.format);
    m->vol_ramp_frames = FFMAX(1, (int)(VOLUME_RAMP_SECONDS * got.rate));
    // Nothing has played on this device yet: start at the volume set (it may have been set after au_init(), before
    // the device opened), not with a ramp from an older value
    m->vol_gain = ffa_load(&ap->muted) ? 0.0f : atomic_get_float(&ap->volume);
    m->buf_frames = FFMAX(1024, got.period_frames);
    m->mix_buf = av_malloc_array((size_t)m->buf_frames * m->channels, sizeof(float));
    m->voice_buf = av_malloc_array((size_t)m->buf_frames * m->channels, sizeof(float));
    if (!m->dither_state) m->dither_state = 0x9E3779B9u;
    if (!m->mix_buf || !m->voice_buf) {
        ap->output->close(ap);
        av_freep(&m->mix_buf);
        av_freep(&m->voice_buf);
        av_free(got.name);
        return AU_ERR_NO_MEMORY;
    }

    ap->device_open = true;
    ap->device_running = false;

    ffa_mutex_lock(ap->format_mutex);
    ap->audio_target.freq = got.rate;
    av_channel_layout_uninit(&ap->audio_target.ch_layout);
    ap->audio_target.ch_layout = output_channel_layout(got.channels);
    ap->audio_target.fmt = AV_SAMPLE_FMT_FLT;
    ap->output_ready = true;
    av_free(ap->device_in_use);
    ap->device_in_use = got.name;
    ffa_cond_broadcast(ap->format_cond);
    ffa_mutex_unlock(ap->format_mutex);

    ff_log(AU_LOG_INFO, "Opened audio output '%s' (%s): %d Hz, %d channels, %s, %d frames per buffer",
           use_default ? "system default" : (device_name ? device_name : "?"), ap->output->name, got.rate,
           got.channels, format_name(got.format), got.period_frames);
    return AU_OK;
}
