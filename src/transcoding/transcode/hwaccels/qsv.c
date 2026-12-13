/*
 *  tvheadend - Transcoding
 *
 *  Copyright (C) 2026 Tvheadend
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

/*
 * Intel Quick Sync Video (oneVPL / libvpl) encode support.
 *
 * Data flow for an encoder whose pix_fmt is AV_PIX_FMT_QSV:
 *
 *   decoder (sw or VAAPI) -> filter graph (deint/scale, hwdownload if
 *   needed, format=nv12) -> qsv_encode_upload_frame() -> h264/hevc/av1_qsv
 *
 * tvheadend opens the encoder *before* the filter graph is built, while the
 * QSV encoders need their hw_frames_ctx at avcodec_open2() time. Therefore
 * the QSV frame pool is created here (pre-open) and shared by the encoder
 * and the explicit upload, so every uploaded surface comes from the very
 * pool the encoder session was initialised with.
 */

#include "qsv.h"
#include "../internals.h"

#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>


/* Fixed surface pool (hwcontext_qsv does not support dynamic pools).
 * The base covers encoder/upload slack; the codec profile adds the frames
 * the encoder may hold (async_depth + look-ahead + B-frames) through
 * AVCodecContext.extra_hw_frames (unused by libavcodec for encoders). */
#define QSV_POOL_SIZE_BASE      16
#define QSV_POOL_SIZE_MAX       256
#define QSV_SW_FORMAT           AV_PIX_FMT_NV12


/* device cache ============================================================= */

typedef struct tvh_qsv_device {
    LIST_ENTRY(tvh_qsv_device) link;
    char *name;
    AVBufferRef *hw_device_ref;
} TVHQSVDevice;

static LIST_HEAD(, tvh_qsv_device) tvhqsv_devices;
static tvh_mutex_t tvhqsv_lock;


/* returns a new reference (caller must unref) or NULL */
static AVBufferRef *
tvhqsv_device_get(const char *device)
{
    TVHQSVDevice *qd;
    AVDictionary *opts = NULL;
    AVBufferRef *ref = NULL;
    int ret;

    if (tvh_str_default(device, NULL) == NULL)
        device = QSV_DEFAULT_DEVICE;

    tvh_mutex_lock(&tvhqsv_lock);
    LIST_FOREACH(qd, &tvhqsv_devices, link) {
        if (strcmp(qd->name, device) == 0)
            break;
    }
    if (qd == NULL) {
        if ((qd = calloc(1, sizeof(*qd))) == NULL ||
            (qd->name = strdup(device)) == NULL) {
            free(qd);
            goto unlock;
        }
        LIST_INSERT_HEAD(&tvhqsv_devices, qd, link);
    }
    if (qd->hw_device_ref == NULL) {
        /* For AV_HWDEVICE_TYPE_QSV the 'device' argument selects the MFX
         * implementation; the DRM render node is passed as 'child_device'
         * so a specific GPU (e.g. Intel Arc on renderD129) can be chosen. */
        tvhtrace(LS_TRANSCODE, "qsv: trying device: %s", device);
        av_dict_set(&opts, "child_device", device, 0);
        ret = av_hwdevice_ctx_create(&qd->hw_device_ref, AV_HWDEVICE_TYPE_QSV,
                                     "auto", opts, 0);
        av_dict_free(&opts);
        if (ret < 0) {
            tvherror(LS_TRANSCODE,
                     "qsv: failed to create a QSV device for '%s': %s",
                     device, av_err2str(ret));
            qd->hw_device_ref = NULL;
            goto unlock;
        }
        tvhinfo(LS_TRANSCODE, "qsv: created QSV device for '%s'", device);
    }
    ref = av_buffer_ref(qd->hw_device_ref);
unlock:
    tvh_mutex_unlock(&tvhqsv_lock);
    return ref;
}


/* encoding ================================================================= */

int
qsv_encode_setup_context(AVCodecContext *avctx)
{
    TVHContext *ctx = avctx->opaque;
    AVBufferRef *device_ref = NULL, *frames_ref = NULL;
    AVHWFramesContext *frames_ctx = NULL;
    enum AVPixelFormat sw_fmt = QSV_SW_FORMAT;
    int ret;

    if (avctx->width <= 0 || avctx->height <= 0) {
        tvherror(LS_TRANSCODE, "qsv: invalid encoder size %dx%d",
                 avctx->width, avctx->height);
        return AVERROR(EINVAL);
    }

    /* Auto-select 10-bit P010 for 10-bit HDR sources on HEVC / AV1 QSV */
    if (ctx && ctx->iavctx &&
        (avctx->codec_id == AV_CODEC_ID_HEVC || avctx->codec_id == AV_CODEC_ID_AV1)) {
        enum AVPixelFormat in_fmt =
            ctx->iavctx->sw_pix_fmt != AV_PIX_FMT_NONE ?
            ctx->iavctx->sw_pix_fmt : ctx->iavctx->pix_fmt;
        const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(in_fmt);
        if (desc && desc->comp[0].depth > 8) {
            sw_fmt = AV_PIX_FMT_P010LE;
            if (avctx->codec_id == AV_CODEC_ID_HEVC && avctx->profile <= 0)
                avctx->profile = FF_PROFILE_HEVC_MAIN_10;
        }
    }

    if (!(device_ref = tvhqsv_device_get(ctx->profile->device))) {
        return AVERROR(ENODEV);
    }

    if (!(frames_ref = av_hwframe_ctx_alloc(device_ref))) {
        av_buffer_unref(&device_ref);
        return AVERROR(ENOMEM);
    }
    frames_ctx = (AVHWFramesContext *)frames_ref->data;
    frames_ctx->format            = AV_PIX_FMT_QSV;
    frames_ctx->sw_format         = sw_fmt;
    frames_ctx->width             = avctx->width;
    frames_ctx->height            = avctx->height;
    frames_ctx->initial_pool_size =
        MINMAX(QSV_POOL_SIZE_BASE + MAX(avctx->extra_hw_frames, 0),
               QSV_POOL_SIZE_BASE, QSV_POOL_SIZE_MAX);

    if ((ret = av_hwframe_ctx_init(frames_ref)) < 0) {
        tvherror(LS_TRANSCODE,
                 "qsv: failed to initialise %dx%d %s frame pool (%d surfaces): %s",
                 avctx->width, avctx->height,
                 av_get_pix_fmt_name(sw_fmt),
                 frames_ctx->initial_pool_size, av_err2str(ret));
        av_buffer_unref(&frames_ref);
        av_buffer_unref(&device_ref);
        return ret;
    }

    tvhinfo(LS_TRANSCODE, "qsv: %dx%d %s frame pool with %d surfaces",
            avctx->width, avctx->height, av_get_pix_fmt_name(sw_fmt),
            frames_ctx->initial_pool_size);

    /* the frames context keeps its own reference to the device */
    av_buffer_unref(&device_ref);

    av_buffer_unref(&avctx->hw_frames_ctx);
    avctx->hw_frames_ctx = frames_ref; // ownership transferred
    avctx->sw_pix_fmt    = sw_fmt;
    return 0;
}


int
qsv_encode_upload_frame(AVCodecContext *avctx, AVFrame *avframe)
{
    AVFrame *hwframe = NULL;
    int ret;

    if (avframe->format == AV_PIX_FMT_QSV) {
        return 0; // already a QSV surface
    }
    if (!avctx->hw_frames_ctx) {
        tvherror(LS_TRANSCODE, "qsv: upload without a frame pool");
        return AVERROR(EINVAL);
    }
    if (avframe->format != avctx->sw_pix_fmt) {
        tvherror(LS_TRANSCODE, "qsv: unexpected input pix_fmt '%s' (want '%s')",
                 av_get_pix_fmt_name(avframe->format),
                 av_get_pix_fmt_name(avctx->sw_pix_fmt));
        return AVERROR(EINVAL);
    }

    if (avframe->width  != avctx->width ||
        avframe->height != avctx->height) {
        tvherror(LS_TRANSCODE, "qsv: frame size %dx%d does not match "
                 "encoder size %dx%d",
                 avframe->width, avframe->height, avctx->width, avctx->height);
        return AVERROR(EINVAL);
    }

    if (!(hwframe = av_frame_alloc())) {
        return AVERROR(ENOMEM);
    }
    if ((ret = av_hwframe_get_buffer(avctx->hw_frames_ctx, hwframe, 0)) < 0) {
        tvherror(LS_TRANSCODE, "qsv: failed to get a surface: %s",
                 av_err2str(ret));
        goto fail;
    }
    if ((ret = av_hwframe_transfer_data(hwframe, avframe, 0)) < 0) {
        tvherror(LS_TRANSCODE, "qsv: failed to upload frame: %s",
                 av_err2str(ret));
        goto fail;
    }
    if ((ret = av_frame_copy_props(hwframe, avframe)) < 0) {
        goto fail;
    }

    /* replace the software frame in place with the hardware frame */
    av_frame_unref(avframe);
    av_frame_move_ref(avframe, hwframe);
    av_frame_free(&hwframe);
    return 0;

fail:
    av_frame_free(&hwframe);
    return ret;
}


void
qsv_encode_close_context(AVCodecContext *avctx)
{
    /* the encoder may still hold its own references; this only drops ours */
    av_buffer_unref(&avctx->hw_frames_ctx);
}


/* module =================================================================== */

void
qsv_init(void)
{
    LIST_INIT(&tvhqsv_devices);
    tvh_mutex_init(&tvhqsv_lock, NULL);
}


void
qsv_done(void)
{
    TVHQSVDevice *qd;

    tvh_mutex_lock(&tvhqsv_lock);
    while ((qd = LIST_FIRST(&tvhqsv_devices)) != NULL) {
        LIST_REMOVE(qd, link);
        av_buffer_unref(&qd->hw_device_ref);
        free(qd->name);
        free(qd);
    }
    tvh_mutex_unlock(&tvhqsv_lock);
}
