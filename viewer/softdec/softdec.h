/* SPDX-License-Identifier: GPL-3.0-or-later
 * Software video decoding for host builds of the viewer: a shared library with its own static FFmpeg
 * (H.264, HEVC, VP9 decoders and swscale), every FFmpeg symbol hidden so it cannot clash with the kit's
 * shared FFmpeg in the same process. The TV decodes in hardware and does not use this.
 */
#ifndef LWV_SOFTDEC_H
#define LWV_SOFTDEC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { LWV_SOFTDEC_H264 = 1, LWV_SOFTDEC_HEVC = 2, LWV_SOFTDEC_VP9 = 3 };

typedef struct lwv_softdec lwv_softdec;

/* NULL if the codec is not built in. */
lwv_softdec *lwv_softdec_open(int codec);
/* One access unit (Annex-B for H.264 and HEVC); data NULL drains. 0, or < 0 on error. */
int lwv_softdec_send(lwv_softdec *d, const uint8_t *data, size_t size, int64_t pts_us);
/* A decoded picture as RGBA, scaled down to fit max_w x max_h (0: no limit). 1: a picture (*rgba stays
 * valid until the next call), 0: needs more input, < 0: error or drained. */
int lwv_softdec_receive(lwv_softdec *d, int max_w, int max_h, const uint8_t **rgba, int *w, int *h, int64_t *pts_us);
void lwv_softdec_flush(lwv_softdec *d);
void lwv_softdec_close(lwv_softdec *d);
const char *lwv_softdec_version(void);

#ifdef __cplusplus
}
#endif

#endif
