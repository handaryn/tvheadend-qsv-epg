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

#include "internals.h"

#if ENABLE_HWACCELS
#include "hwaccels/hwaccels.h"
#endif


static int
_video_filters_hw_pix_fmt(enum AVPixelFormat pix_fmt)
{
    const AVPixFmtDescriptor *desc;

    if ((desc = av_pix_fmt_desc_get(pix_fmt)) &&
        (desc->flags & AV_PIX_FMT_FLAG_HWACCEL)) {
        return 1;
    }
    return 0;
}


static int
_video_filters_get_filters(TVHContext *self, AVDictionary **opts, char **filters)
{
    char download[48];
    char deint[8];
    char hw_deint[128];
    char scale[24];
    char hw_scale[64];
    char upload[48];
    char hw_denoise[64];
    char hw_sharpness[64];
    char sw_format[48];
#if ENABLE_HWACCELS
    // pix_fmt the graph must output (differs from the encoder pix_fmt when
    // the encoder uploads frames itself, e.g. QSV)
    enum AVPixelFormat out_pix_fmt = hwaccels_encode_get_filter_pix_fmt(self->oavctx);
#else
    enum AVPixelFormat out_pix_fmt = self->oavctx->pix_fmt;
#endif
    int ihw = _video_filters_hw_pix_fmt(self->in_pix_fmt);
    int ohw = _video_filters_hw_pix_fmt(out_pix_fmt);
    int filter_scale = (self->in_height != self->oavctx->height);
    int filter_deint = 0, filter_download = 0, filter_upload = 0;
#if ENABLE_HWACCELS
    int filter_denoise = 0;
    int filter_sharpness = 0;
#endif

    if (tvh_context_get_int_opt(opts, "tvh_filter_deint", &filter_deint)) {
        return -1;
    }
    // the QSV encoder takes the surfaces as they are, nothing is converted
    // later (the size is fixed even when the stream is changed)
    if (self->in_pix_fmt == AV_PIX_FMT_QSV && ohw &&
        (self->in_width != self->oavctx->width ||
         self->in_sw_pix_fmt != self->oavctx->sw_pix_fmt)) {
        filter_scale = 1;
    }
    // the same for the explicit upload (the software frames)
    if (!ohw && out_pix_fmt != self->oavctx->pix_fmt &&
        self->in_width != self->oavctx->width) {
        filter_scale = 1;
    }
#if ENABLE_VAAPI
    filter_denoise = self->profile->filter_hw_denoise;
    filter_sharpness = self->profile->filter_hw_sharpness;
#endif
    //  in --> out  |  download   |   upload 
    // -------------|-------------|------------
    //  hw --> hw   |     0       |     0
    //  sw --> hw   |     0       |     1
    //  hw --> sw   |     1       |     0
    //  sw --> sw   |     0       |     0
    filter_download = (ihw && (!ohw)) ? 1 : 0;
    filter_upload = ((!ihw) && ohw) ? 1 : 0;

    memset(deint, 0, sizeof(deint));
    memset(hw_deint, 0, sizeof(hw_deint));
#if ENABLE_HWACCELS
    if (filter_deint) {
        // when hwaccel is enabled we have two options:
        if (ihw) {
            // hw deint
            hwaccels_get_deint_filter(self->iavctx, hw_deint, sizeof(hw_deint));
        }
        else {
            // sw deint
            if (str_snprintf(deint, sizeof(deint), "yadif")) {
                return -1;
            }
        }
    }
#else
    if (filter_deint) {
        if (str_snprintf(deint, sizeof(deint), "yadif")) {
            return -1;
        }
    }
#endif

    memset(scale, 0, sizeof(scale));
    memset(hw_scale, 0, sizeof(hw_scale));
#if ENABLE_HWACCELS
    if (filter_scale) {
        // when hwaccel is enabled we have two options:
        if (ihw) {
            // hw scale
            hwaccels_get_scale_filter(self->iavctx, self->oavctx, hw_scale, sizeof(hw_scale));
        }
        else {
            // sw scale; the explicit upload (QSV) needs the exact encoder size
            if (!ohw && out_pix_fmt != self->oavctx->pix_fmt) {
                if (str_snprintf(scale, sizeof(scale), "scale=w=%d:h=%d",
                                 self->oavctx->width, self->oavctx->height)) {
                    return -1;
                }
            }
            else if (str_snprintf(scale, sizeof(scale), "scale=w=-2:h=%d",
                                  self->oavctx->height)) {
                return -1;
            }
        }
    }
#else
    if (filter_scale) {
        if (str_snprintf(scale, sizeof(scale), "scale=w=-2:h=%d",
                         self->oavctx->height)) {
            return -1;
        }
    }
#endif

    memset(hw_denoise, 0, sizeof(hw_denoise));
#if ENABLE_HWACCELS
    if (filter_denoise) {
        // used only when hwaccel is enabled
        if (ihw) {
            // hw scale
            hwaccels_get_denoise_filter(self->iavctx, filter_denoise, hw_denoise, sizeof(hw_denoise));
        }
    }
#endif

    memset(hw_sharpness, 0, sizeof(hw_sharpness));
#if ENABLE_HWACCELS
    if (filter_sharpness) {
        // used only when hwaccel is enabled
        if (ihw) {
            // hw scale
            hwaccels_get_sharpness_filter(self->iavctx, filter_sharpness, hw_sharpness, sizeof(hw_sharpness));
        }
    }
#endif

#if ENABLE_HWACCELS
    if (hw_deint[0] && hw_scale[0]) {
        hwaccels_merge_filters(self->iavctx, hw_deint, sizeof(hw_deint), hw_scale);
    }
    // no filter required.
#else
    if (deint[0] == '\0' && scale[0] == '\0') {
        filter_download = filter_upload = 0;
    }
#endif

    memset(download, 0, sizeof(download));
    if (filter_download &&
        str_snprintf(download, sizeof(download), "hwdownload,format=pix_fmts=%s",
                     av_get_pix_fmt_name(self->in_sw_pix_fmt))) {
        return -1;
    }

    memset(upload, 0, sizeof(upload));
    if (filter_upload &&
        str_snprintf(upload, sizeof(upload), "format=pix_fmts=%s|%s,hwupload",
                     av_get_pix_fmt_name(self->oavctx->sw_pix_fmt),
                     av_get_pix_fmt_name(self->oavctx->pix_fmt))) {
        return -1;
    }

    // explicit software conversion (e.g. yuv420p -> nv12) when the encoder
    // pix_fmt is a hw format that is uploaded outside of the filter graph
    memset(sw_format, 0, sizeof(sw_format));
    if (!ohw && out_pix_fmt != self->oavctx->pix_fmt &&
        str_snprintf(sw_format, sizeof(sw_format), "format=pix_fmts=%s",
                     av_get_pix_fmt_name(out_pix_fmt))) {
        return -1;
    }

    // note: str_join() skips the empty strings
    if (!(*filters = str_join(",", hw_deint, hw_scale, hw_denoise, hw_sharpness, download, deint, scale, upload, sw_format, NULL))) {
        return -1;
    }

    return 0;
}


static int
tvh_video_context_open_decoder(TVHContext *self, AVDictionary **opts)
{
#if ENABLE_HWACCELS
    int hwaccel = -1;
    if ((hwaccel = tvh_codec_profile_video_get_hwaccel(self->profile)) < 0) {
        return -1;
    }
    if (hwaccel) {
        self->iavctx->get_format = hwaccels_decode_get_format;
    }
    mystrset(&self->hw_accel_device, self->profile->device);
    if (hwaccel && hwaccels_decode_is_dedicated(self->iavctx->codec)) {
        // the surfaces might go directly to the encoder: the decoder pool must
        // cover also the frames which the encoder holds
        AVDictionary *oopts = NULL;
        int extra = 0, ret;
        if (!(ret = tvh_codec_profile_open(self->profile, &oopts))) {
            ret = tvh_context_get_int_opt(&oopts, "tvh_hw_extra_frames", &extra);
        }
        av_dict_free(&oopts);
        if (ret || (ret = hwaccels_decode_open(self->iavctx, extra))) {
            return ret;
        }
    }
#endif
    self->iavctx->time_base = av_make_q(1, 90000); // MPEG-TS uses a fixed timebase of 90kHz
    return 0;
}


static int
tvh_video_context_notify_gh(TVHContext *self)
{
    /* notify global headers that we're live */
    /* the video packets might be delayed */
    th_pkt_t *pkt = NULL;

    if (self->gh_notified) { // the decoder was replaced
        return 0;
    }
    self->gh_notified = 1;
    pkt = pkt_alloc(self->stream->type, NULL, 0,
                    self->src_pkt->pkt_pts,
                    self->src_pkt->pkt_dts,
                    self->src_pkt->pkt_pcr);
    if (pkt) {
        return tvh_context_deliver(self, pkt);
    }
    return -1;
}


static int
tvh_video_context_open_filters(TVHContext *self, AVDictionary **opts);


/* The QSV decoders do not set the frame rate and the aspect ratio, use the
   values from our parser. */
static void
tvh_video_context_stream_params(TVHContext *self)
{
    th_pkt_t *pkt = self->src_pkt;
    AVRational sar = { 0, 1 };

    if (pkt->pkt_duration > 1) {
        av_reduce(&self->iavctx->framerate.num, &self->iavctx->framerate.den,
                  90000, pkt->pkt_duration, INT_MAX);
    }
    if (pkt->v.pkt_aspect_num && pkt->v.pkt_aspect_den &&
        self->stream->es_width > 0 && self->stream->es_height > 0) {
        // display aspect ratio -> sample aspect ratio, with the size from
        // which the parser calculated it (it might differ from the decoded
        // size, e.g. it does not know the HEVC conformance window)
        av_reduce(&sar.num, &sar.den,
                  (int64_t)pkt->v.pkt_aspect_num * self->stream->es_height,
                  (int64_t)pkt->v.pkt_aspect_den * self->stream->es_width, 65535);
    }
    self->iavctx->sample_aspect_ratio = sar;
}


static int
tvh_video_context_open_encoder(TVHContext *self, AVDictionary **opts)
{
    AVRational ticks_per_frame;
    int64_t ticks;
    int zero_copy = 0;

    avfilter_graph_free(&self->avfltgraph); // a failed open
    self->iavfltctx = self->oavfltctx = NULL;

    if (tvh_context_get_int_opt(opts, "pix_fmt", &self->oavctx->pix_fmt) ||
        tvh_context_get_int_opt(opts, "width", &self->oavctx->width) ||
        tvh_context_get_int_opt(opts, "height", &self->oavctx->height)) {
        return -1;
    }

#if ENABLE_HWACCELS
    // hw encoders with a self-managed frame pool (QSV) size it from this
    if (tvh_context_get_int_opt(opts, "tvh_hw_extra_frames",
                                &self->oavctx->extra_hw_frames)) {
        return -1;
    }
    self->oavctx->coded_width = self->oavctx->width;
    self->oavctx->coded_height = self->oavctx->height;
    if (hwaccels_encode_setup_context(self->oavctx, self->profile->low_power)) {
        return -1;
    }
#endif

    if (self->in_pix_fmt == AV_PIX_FMT_QSV) {
        zero_copy = self->oavctx->pix_fmt == AV_PIX_FMT_QSV;
        tvh_video_context_stream_params(self);
    }

    // Preserve HDR / BT.2020 / HLG / PQ color metadata on output encoder
    if (self->iavctx->color_primaries != AVCOL_PRI_UNSPECIFIED)
        self->oavctx->color_primaries = self->iavctx->color_primaries;
    if (self->iavctx->color_trc != AVCOL_TRC_UNSPECIFIED)
        self->oavctx->color_trc = self->iavctx->color_trc;
    if (self->iavctx->colorspace != AVCOL_SPC_UNSPECIFIED)
        self->oavctx->colorspace = self->iavctx->colorspace;
    if (self->iavctx->color_range != AVCOL_RANGE_UNSPECIFIED)
        self->oavctx->color_range = self->iavctx->color_range;

    // XXX: is this a safe assumption?
    if (!self->iavctx->framerate.num) {
        self->iavctx->framerate = av_make_q(30, 1);
    }
    self->oavctx->framerate = self->iavctx->framerate;
    // We assume 90kHz as timebase which is mandatory for MPEG-TS
    ticks = (INT64_C(90000) * self->iavctx->framerate.den) / self->iavctx->framerate.num;
    self->oavctx->ticks_per_frame = MINMAX(ticks, 1, INT_MAX);
    ticks_per_frame = av_make_q(self->oavctx->ticks_per_frame, 1);
    self->oavctx->time_base = av_inv_q(av_mul_q(
        self->oavctx->framerate, ticks_per_frame));
    self->oavctx->gop_size = ceil(av_q2d(av_inv_q(av_mul_q(
        self->oavctx->time_base, ticks_per_frame))));
    self->oavctx->gop_size *= 3;

    self->oavctx->sample_aspect_ratio = self->iavctx->sample_aspect_ratio;

#if ENABLE_HWACCELS
    if (zero_copy) {
        // the encoder must be opened with the frame pool of the filter graph
        int ret = tvh_video_context_open_filters(self, opts);
        if (!ret) {
            ret = hwaccels_encode_set_frames(self->oavctx,
                      av_buffersink_get_hw_frames_ctx(self->oavfltctx));
        }
        return ret;
    }
#endif
    return 0;
}


static int
tvh_video_context_open_filters(TVHContext *self, AVDictionary **opts)
{
    char source_args[128];
    char *filters = NULL;
#if ENABLE_HWACCELS
    enum AVPixelFormat sink_pix_fmt = hwaccels_encode_get_filter_pix_fmt(self->oavctx);
#else
    enum AVPixelFormat sink_pix_fmt = self->oavctx->pix_fmt;
#endif

    // source args
    memset(source_args, 0, sizeof(source_args));
    if (str_snprintf(source_args, sizeof(source_args),
            "video_size=%dx%d:pix_fmt=%s:time_base=%d/%d:pixel_aspect=%d/%d",
            self->in_width,
            self->in_height,
            av_get_pix_fmt_name(self->in_pix_fmt),
            self->iavctx->time_base.num,
            self->iavctx->time_base.den,
            self->iavctx->sample_aspect_ratio.num,
            self->iavctx->sample_aspect_ratio.den)) {
        return -1;
    }

    // filters
    if (_video_filters_get_filters(self, opts, &filters)) {
        return -1;
    }

    int ret = tvh_context_open_filters(self,
        "buffer", source_args,              // source
        strlen(filters) ? filters : "null", // filters
        "buffersink",                       // sink
        "pix_fmts", &sink_pix_fmt,          // sink option: pix_fmt
        sizeof(sink_pix_fmt),
        NULL);                              // _IMPORTANT!_
    str_clear(filters);
    return ret;
}


static int
tvh_video_context_open(TVHContext *self, TVHOpenPhase phase, AVDictionary **opts)
{
    switch (phase) {
        case OPEN_DECODER:
            return tvh_video_context_open_decoder(self, opts);
        case OPEN_DECODER_POST:
            return tvh_video_context_notify_gh(self);
        case OPEN_ENCODER:
            return tvh_video_context_open_encoder(self, opts);
        case OPEN_ENCODER_POST:
            if (self->avfltgraph) { // already opened (zero-copy)
                return 0;
            }
            return tvh_video_context_open_filters(self, opts);
        default:
            break;
    }
    return 0;
}


static int
tvh_video_context_encode(TVHContext *self, AVFrame *avframe)
{
    // zero-copy: the best effort timestamp was set before the filter graph;
    // vpp_qsv may delay the frames and keeps only pts correct
    if (self->in_pix_fmt != AV_PIX_FMT_QSV || avframe->pts == AV_NOPTS_VALUE) {
        avframe->pts = avframe->best_effort_timestamp;
    }
    if (avframe->pts <= self->pts) {
        tvh_context_log(self, LOG_WARNING,
                        "Invalid pts (%"PRId64") <= last (%"PRId64"), dropping frame",
                        avframe->pts, self->pts);
        return AVERROR(EAGAIN);
    }
    self->pts = avframe->pts;
#if LIBAVUTIL_VERSION_MAJOR > 58 || (LIBAVUTIL_VERSION_MAJOR == 58 && LIBAVUTIL_VERSION_MINOR > 2)
    if (avframe->flags & AV_FRAME_FLAG_INTERLACED) {
        self->oavctx->field_order =
            (avframe->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST) ? AV_FIELD_TB : AV_FIELD_BT;
    }
    else {
        self->oavctx->field_order = AV_FIELD_PROGRESSIVE;
    }
#else
    if (avframe->interlaced_frame) {
        self->oavctx->field_order =
            avframe->top_field_first ? AV_FIELD_TB : AV_FIELD_BT;
    }
    else {
        self->oavctx->field_order = AV_FIELD_PROGRESSIVE;
    }
#endif
#if ENABLE_HWACCELS
    // software frame -> encoder hw frame pool (no-op unless needed)
    int ret = hwaccels_encode_upload_frame(self->oavctx, avframe);
    if (ret) {
        tvh_context_log(self, LOG_ERR, "hw frame upload failed: %s",
                        av_err2str(ret));
        return ret;
    }
#endif
    return 0;
}


static int
tvh_video_context_ship(TVHContext *self, AVPacket *avpkt)
{
    if (avpkt->size < 0 || avpkt->pts < avpkt->dts) {
        tvh_context_log(self, LOG_ERR, "encode failed");
        return -1;
    }
    return avpkt->size;
}


static int
tvh_video_context_wrap(TVHContext *self, AVPacket *avpkt, th_pkt_t *pkt)
{   
    enum AVPictureType pict_type = self->oavframe->pict_type;

    if (pict_type == AV_PICTURE_TYPE_NONE && avpkt->flags & AV_PKT_FLAG_KEY) {
        pict_type = AV_PICTURE_TYPE_I;
    }
    if (pict_type == AV_PICTURE_TYPE_NONE) {
        // some codecs do not set pict_type but set AV_FRAME_FLAG_KEY, in this case,
        // we assume that when AV_FRAME_FLAG_KEY is set the frame is an I-frame
        // (all the others are assumed to be P-frames)
#if LIBAVUTIL_VERSION_MAJOR > 58 || (LIBAVUTIL_VERSION_MAJOR == 58 && LIBAVUTIL_VERSION_MINOR > 2)
        if (self->oavframe->flags & AV_FRAME_FLAG_KEY) {
            pict_type = AV_PICTURE_TYPE_I;
        }
        else {
            pict_type = AV_PICTURE_TYPE_P;
        }
#else
        if (self->oavframe->key_frame) {
            pict_type = AV_PICTURE_TYPE_I;
        }
        else {
            pict_type = AV_PICTURE_TYPE_P;
        }
#endif
    }

    switch (pict_type) {
        case AV_PICTURE_TYPE_I:
            pkt->v.pkt_frametype = PKT_I_FRAME;
            break;
        case AV_PICTURE_TYPE_P:
            pkt->v.pkt_frametype = PKT_P_FRAME;
            break;
        case AV_PICTURE_TYPE_B:
            pkt->v.pkt_frametype = PKT_B_FRAME;
            break;
        case AV_PICTURE_TYPE_NONE:
            break;
        default:
            tvh_context_log(self, LOG_WARNING, "unknown picture type: %d",
                            pict_type);
            break;
    }
    pkt->pkt_duration   = avpkt->duration;
    pkt->pkt_commercial = self->src_pkt->pkt_commercial;
    pkt->v.pkt_field      = (self->oavctx->field_order > AV_FIELD_PROGRESSIVE);
    pkt->v.pkt_aspect_num = self->src_pkt->v.pkt_aspect_num;
    pkt->v.pkt_aspect_den = self->src_pkt->v.pkt_aspect_den;
    return 0;
}


static void
tvh_video_context_close(TVHContext *self)
{
#if ENABLE_HWACCELS
    if (self->oavctx) {
        hwaccels_encode_close_context(self->oavctx);
    }
    if (self->iavctx) {
        hwaccels_decode_close_context(self->iavctx);
    }
#endif
}


TVHContextType TVHVideoContext = {
    .media_type = AVMEDIA_TYPE_VIDEO,
    .open       = tvh_video_context_open,
    .encode     = tvh_video_context_encode,
    .ship       = tvh_video_context_ship,
    .wrap       = tvh_video_context_wrap,
    .close      = tvh_video_context_close,
};
