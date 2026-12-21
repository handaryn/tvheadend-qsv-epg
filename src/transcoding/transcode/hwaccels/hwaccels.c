/*
 *  tvheadend - Transcoding
 *
 *  Copyright (C) 2016 Tvheadend
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "hwaccels.h"
#include "../internals.h"

#if ENABLE_VAAPI
#include "vaapi.h"
#endif
#if ENABLE_QSV
#include "qsv.h"
#endif

#include <libavutil/pixdesc.h>


/* decoding ================================================================= */

#if LIBAVCODEC_VERSION_MAJOR < 58
/* lifted from libavcodec/utils.c */
static AVHWAccel *
find_hwaccel(enum AVCodecID codec_id, enum AVPixelFormat pix_fmt)
{
    AVHWAccel *hwaccel = NULL;
    while ((hwaccel = av_hwaccel_next(hwaccel))) {
        if (hwaccel->id == codec_id && hwaccel->pix_fmt == pix_fmt) {
            return hwaccel;
        }
    }
    return NULL;
}
static inline int check_pix_fmt(AVCodecContext *avctx, enum AVPixelFormat pix_fmt)
{
    return find_hwaccel(avctx->codec_id, pix_fmt) == NULL;
}
#else
static const AVCodecHWConfig *
find_hwconfig(const AVCodec *codec, enum AVPixelFormat pix_fmt)
{
    const AVCodecHWConfig *hwcfg = NULL;
    int i;

    for (i = 0;; i++) {
        hwcfg = avcodec_get_hw_config(codec, i);
        if (!hwcfg)
            break;
        if (hwcfg->pix_fmt == pix_fmt)
            return hwcfg;
    }
    return NULL;
}
static inline int check_pix_fmt(AVCodecContext *avctx, enum AVPixelFormat pix_fmt)
{
    return find_hwconfig(avctx->codec, pix_fmt) == NULL;
}
#endif

static int
hwaccels_decode_setup_context(AVCodecContext *avctx,
                              const enum AVPixelFormat pix_fmt)
{
    TVHContext *ctx = avctx->opaque;
    const AVPixFmtDescriptor *desc;

    if (check_pix_fmt(avctx, pix_fmt)) {
        desc = av_pix_fmt_desc_get(pix_fmt);
        tvherror(LS_TRANSCODE, "no HWAccel for the pixel format '%s'", desc ? desc->name : "<unk>");
        return AVERROR(ENOENT);
    }
    switch (pix_fmt) {
#if ENABLE_VAAPI
        case AV_PIX_FMT_VAAPI:
            if (vaapi_decode_setup_context(avctx))
                return -1;
            ctx->hw_accel_ifmt = pix_fmt;
            return 0;
#endif
#if ENABLE_QSV
        case AV_PIX_FMT_QSV:
            if (qsv_decode_setup_context(avctx))
                return -1;
            ctx->hw_accel_ifmt = pix_fmt;
            return 0;
#endif
        default:
            break;
    }
    return -1;
}


const AVCodec *
hwaccels_decode_find_decoder(const AVCodec *oavcodec, enum AVCodecID codec_id)
{
#if ENABLE_QSV
    if (qsv_is_codec(oavcodec)) {
        return qsv_decode_find_decoder(codec_id);
    }
#endif
    return NULL;
}


int
hwaccels_decode_is_dedicated(const AVCodec *avcodec)
{
#if ENABLE_QSV
    return av_codec_is_decoder(avcodec) && qsv_is_codec(avcodec);
#else
    return 0;
#endif
}


int
hwaccels_decode_open(AVCodecContext *avctx, int extra_hw_frames)
{
#if ENABLE_QSV
    if (qsv_is_codec(avctx->codec)) {
        return qsv_decode_open(avctx, extra_hw_frames);
    }
#endif
    return 0;
}


enum AVPixelFormat
hwaccels_decode_get_format(AVCodecContext *avctx,
                           const enum AVPixelFormat *pix_fmts)
{
    enum AVPixelFormat pix_fmt = AV_PIX_FMT_NONE;
    const AVPixFmtDescriptor *desc;
    int i;

#if ENABLE_QSV
    /* the only alternative of a QSV decoder is to copy each frame to the system
       memory, it is better to fail and to fall back to the native decoder */
    if (qsv_is_codec(avctx->codec)) {
        return hwaccels_decode_setup_context(avctx, AV_PIX_FMT_QSV) ?
               AV_PIX_FMT_NONE : AV_PIX_FMT_QSV;
    }
#endif
    for (i = 0; pix_fmts[i] != AV_PIX_FMT_NONE; i++) {
        pix_fmt = pix_fmts[i];
        if ((desc = av_pix_fmt_desc_get(pix_fmt))) {
            tvhtrace(LS_TRANSCODE, "hwaccels: [%s] trying pix_fmt: %s", avctx->codec->name, desc->name);
            if ((desc->flags & AV_PIX_FMT_FLAG_HWACCEL) &&
                !hwaccels_decode_setup_context(avctx, pix_fmt)) {
                break;
            }
        }
    }
    return pix_fmt;
}


void
hwaccels_decode_close_context(AVCodecContext *avctx)
{
    TVHContext *ctx = avctx->opaque;

    /* do not check avctx->pix_fmt, the decoder might have switched to
       software decoding in the meantime */
#if ENABLE_VAAPI
    if (ctx->hw_accel_ictx) { // only VAAPI sets the context
        vaapi_decode_close_context(avctx);
        ctx->hw_accel_ictx = NULL;
    }
#endif
#if ENABLE_QSV
    if (qsv_is_codec(avctx->codec)) {
        qsv_decode_close_context(avctx);
    }
#endif
    ctx->hw_accel_ifmt = AV_PIX_FMT_NONE;
}


int
hwaccels_get_scale_filter(AVCodecContext *iavctx, AVCodecContext *oavctx,
                          char *filter, size_t filter_len)
{
    TVHContext *ctx = iavctx->opaque;

    if (ctx->hw_accel_ifmt == ctx->in_pix_fmt) {
        switch (ctx->in_pix_fmt) {
#if ENABLE_VAAPI
            case AV_PIX_FMT_VAAPI:
                return vaapi_get_scale_filter(iavctx, oavctx, filter, filter_len);
#endif
#if ENABLE_QSV
            case AV_PIX_FMT_QSV:
                return qsv_get_scale_filter(iavctx, oavctx, filter, filter_len);
#endif
            default:
                break;
        }
    }
    
    return -1;
}


int
hwaccels_get_deint_filter(AVCodecContext *avctx, char *filter, size_t filter_len)
{
    TVHContext *ctx = avctx->opaque;

    if (ctx->hw_accel_ifmt == ctx->in_pix_fmt) {
        switch (ctx->in_pix_fmt) {
#if ENABLE_VAAPI
            case AV_PIX_FMT_VAAPI:
                return vaapi_get_deint_filter(avctx, filter, filter_len);
#endif
#if ENABLE_QSV
            case AV_PIX_FMT_QSV:
                return qsv_get_deint_filter(avctx, filter, filter_len);
#endif
            default:
                break;
        }
    }
    
    return -1;
}

void
hwaccels_merge_filters(AVCodecContext *avctx, char *filter, size_t filter_len,
                       char *filter2)
{
#if ENABLE_QSV
    TVHContext *ctx = avctx->opaque;

    if (ctx->in_pix_fmt == AV_PIX_FMT_QSV) {
        qsv_merge_filters(filter, filter_len, filter2);
    }
#endif
}

int
hwaccels_get_denoise_filter(AVCodecContext *avctx, int value, char *filter, size_t filter_len)
{
    TVHContext *ctx = avctx->opaque;

    if (ctx->hw_accel_ifmt == ctx->in_pix_fmt) {
        switch (ctx->in_pix_fmt) {
#if ENABLE_VAAPI
            case AV_PIX_FMT_VAAPI:
                return vaapi_get_denoise_filter(avctx, value, filter, filter_len);
#endif
            default:
                break;
        }
    }
    
    return -1;
}

int
hwaccels_get_sharpness_filter(AVCodecContext *avctx, int value, char *filter, size_t filter_len)
{
    TVHContext *ctx = avctx->opaque;

    if (ctx->hw_accel_ifmt == ctx->in_pix_fmt) {
        switch (ctx->in_pix_fmt) {
#if ENABLE_VAAPI
            case AV_PIX_FMT_VAAPI:
                return vaapi_get_sharpness_filter(avctx, value, filter, filter_len);
#endif
            default:
                break;
        }
    }
    
    return -1;
}

/* encoding ================================================================= */

int
hwaccels_encode_setup_context(AVCodecContext *avctx, int low_power)
{
    switch (avctx->pix_fmt) {
#if ENABLE_VAAPI
        case AV_PIX_FMT_VAAPI:
            return vaapi_encode_setup_context(avctx, low_power);
#endif
#if ENABLE_QSV
        case AV_PIX_FMT_QSV:
            return qsv_encode_setup_context(avctx);
#endif
        default:
            break;
    }
    return 0;
}


int
hwaccels_encode_upload_frame(AVCodecContext *avctx, AVFrame *avframe)
{
    switch (avctx->pix_fmt) {
#if ENABLE_QSV
        case AV_PIX_FMT_QSV:
            return qsv_encode_upload_frame(avctx, avframe);
#endif
        default:
            break;
    }
    return 0;
}


int
hwaccels_encode_set_frames(AVCodecContext *avctx, AVBufferRef *hw_frames_ref)
{
    switch (avctx->pix_fmt) {
#if ENABLE_QSV
        case AV_PIX_FMT_QSV:
            return qsv_encode_set_frames(avctx, hw_frames_ref);
#endif
        default:
            break;
    }
    return 0;
}


enum AVPixelFormat
hwaccels_encode_get_filter_pix_fmt(AVCodecContext *avctx)
{
#if ENABLE_QSV
    TVHContext *ctx = avctx->opaque;
#endif

    switch (avctx->pix_fmt) {
#if ENABLE_QSV
        case AV_PIX_FMT_QSV:
            // zero-copy from the decoder, otherwise the software frames
            // are uploaded explicitly after the filter graph
            return ctx->in_pix_fmt == AV_PIX_FMT_QSV ? AV_PIX_FMT_QSV
                                                     : avctx->sw_pix_fmt;
#endif
        default:
            break;
    }
    return avctx->pix_fmt;
}


void
hwaccels_encode_close_context(AVCodecContext *avctx)
{
    switch (avctx->pix_fmt) {
#if ENABLE_VAAPI
        case AV_PIX_FMT_VAAPI:
            vaapi_encode_close_context(avctx);
            break;
#endif
#if ENABLE_QSV
        case AV_PIX_FMT_QSV:
            qsv_encode_close_context(avctx);
            break;
#endif
        default:
            break;
    }
}


/* module =================================================================== */

void
hwaccels_init(void)
{
#if ENABLE_QSV
    qsv_init();
#endif
}


void
hwaccels_done(void)
{
#if ENABLE_VAAPI
    vaapi_done();
#endif
#if ENABLE_QSV
    qsv_done();
#endif
}
