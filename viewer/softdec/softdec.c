/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "softdec.h"

#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
#include <stdlib.h>

#define EXPORT __attribute__((visibility("default")))

struct lwv_softdec {
    AVCodecContext *ctx;
    AVPacket *pkt;
    AVFrame *frame;
    struct SwsContext *sws;
    int sws_w, sws_h, sws_fmt, out_w, out_h;
    uint8_t *rgba;
    size_t rgba_size;
};

EXPORT lwv_softdec *lwv_softdec_open(int codec) {
    enum AVCodecID id = codec == LWV_SOFTDEC_H264 ? AV_CODEC_ID_H264
                      : codec == LWV_SOFTDEC_HEVC ? AV_CODEC_ID_HEVC
                      : codec == LWV_SOFTDEC_VP9  ? AV_CODEC_ID_VP9
                                                  : AV_CODEC_ID_NONE;
    const AVCodec *c = avcodec_find_decoder(id);
    if (c == NULL) return NULL;
    lwv_softdec *d = calloc(1, sizeof *d);
    if (d == NULL) return NULL;
    d->ctx = avcodec_alloc_context3(c);
    d->pkt = av_packet_alloc();
    d->frame = av_frame_alloc();
    if (d->ctx == NULL || d->pkt == NULL || d->frame == NULL) {
        lwv_softdec_close(d);
        return NULL;
    }
    d->ctx->thread_count = 0; /* as many as the CPU has */
    d->ctx->pkt_timebase = (AVRational){1, 1000000};
    if (avcodec_open2(d->ctx, c, NULL) < 0) {
        lwv_softdec_close(d);
        return NULL;
    }
    return d;
}

EXPORT int lwv_softdec_send(lwv_softdec *d, const uint8_t *data, size_t size, int64_t pts_us) {
    if (data == NULL) return avcodec_send_packet(d->ctx, NULL) == 0 ? 0 : -1;
    av_packet_unref(d->pkt);
    if (av_new_packet(d->pkt, (int)size) < 0) return -1;
    for (size_t i = 0; i < size; ++i) d->pkt->data[i] = data[i];
    d->pkt->pts = pts_us;
    d->pkt->dts = AV_NOPTS_VALUE;
    const int r = avcodec_send_packet(d->ctx, d->pkt);
    return r == 0 || r == AVERROR(EAGAIN) ? 0 : -1;
}

EXPORT int lwv_softdec_receive(lwv_softdec *d, int max_w, int max_h, const uint8_t **rgba, int *w, int *h, int64_t *pts_us) {
    const int r = avcodec_receive_frame(d->ctx, d->frame);
    if (r == AVERROR(EAGAIN)) return 0;
    if (r < 0) return -1;
    int ow = d->frame->width, oh = d->frame->height;
    if (max_w > 0 && max_h > 0 && (ow > max_w || oh > max_h)) {
        const double s = ow * (double)max_h > oh * (double)max_w ? (double)max_w / ow : (double)max_h / oh;
        ow = (int)(ow * s) & ~1;
        oh = (int)(oh * s) & ~1;
    }
    if (d->sws == NULL || d->sws_w != d->frame->width || d->sws_h != d->frame->height || d->sws_fmt != d->frame->format ||
        d->out_w != ow || d->out_h != oh) {
        sws_freeContext(d->sws);
        d->sws = sws_getContext(d->frame->width, d->frame->height, d->frame->format, ow, oh, AV_PIX_FMT_RGBA,
                                SWS_BILINEAR, NULL, NULL, NULL);
        d->sws_w = d->frame->width;
        d->sws_h = d->frame->height;
        d->sws_fmt = d->frame->format;
        d->out_w = ow;
        d->out_h = oh;
        if (d->sws == NULL) return -1;
    }
    const size_t need = (size_t)ow * oh * 4;
    if (d->rgba_size < need) {
        free(d->rgba);
        d->rgba = malloc(need);
        d->rgba_size = d->rgba != NULL ? need : 0;
        if (d->rgba == NULL) return -1;
    }
    uint8_t *dst[4] = {d->rgba, NULL, NULL, NULL};
    int stride[4] = {ow * 4, 0, 0, 0};
    sws_scale(d->sws, (const uint8_t *const *)d->frame->data, d->frame->linesize, 0, d->frame->height, dst, stride);
    *rgba = d->rgba;
    *w = ow;
    *h = oh;
    *pts_us = d->frame->best_effort_timestamp != AV_NOPTS_VALUE ? d->frame->best_effort_timestamp : d->frame->pts;
    av_frame_unref(d->frame);
    return 1;
}

EXPORT void lwv_softdec_flush(lwv_softdec *d) { avcodec_flush_buffers(d->ctx); }

EXPORT void lwv_softdec_close(lwv_softdec *d) {
    if (d == NULL) return;
    sws_freeContext(d->sws);
    av_frame_free(&d->frame);
    av_packet_free(&d->pkt);
    avcodec_free_context(&d->ctx);
    free(d->rgba);
    free(d);
}

EXPORT const char *lwv_softdec_version(void) { return av_version_info(); }
