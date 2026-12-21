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


#ifndef TVH_TRANSCODING_TRANSCODE_HWACCELS_QSV_H__
#define TVH_TRANSCODING_TRANSCODE_HWACCELS_QSV_H__


#include "tvheadend.h"

#include <libavcodec/avcodec.h>


#define QSV_DEFAULT_DEVICE "/dev/dri/renderD128"


/* common =================================================================== */

/* h264_qsv, hevc_qsv, mpeg2_qsv, ... (decoder or encoder) */
int
qsv_is_codec(const AVCodec *avcodec);


/* decoding ================================================================= */

const AVCodec *
qsv_decode_find_decoder(enum AVCodecID codec_id);

int
qsv_decode_open(AVCodecContext *avctx, int extra_hw_frames);

int
qsv_decode_setup_context(AVCodecContext *avctx);

void
qsv_decode_close_context(AVCodecContext *avctx);

int
qsv_get_scale_filter(AVCodecContext *iavctx, AVCodecContext *oavctx,
                     char *filter, size_t filter_len);

int
qsv_get_deint_filter(AVCodecContext *avctx, char *filter, size_t filter_len);

void
qsv_merge_filters(char *filter, size_t filter_len, char *filter2);


/* encoding ================================================================= */

int
qsv_encode_setup_context(AVCodecContext *avctx);

int
qsv_encode_set_frames(AVCodecContext *avctx, AVBufferRef *hw_frames_ref);

int
qsv_encode_upload_frame(AVCodecContext *avctx, AVFrame *avframe);

void
qsv_encode_close_context(AVCodecContext *avctx);


/* module =================================================================== */

void
qsv_init(void);

void
qsv_done(void);


#endif // TVH_TRANSCODING_TRANSCODE_HWACCELS_QSV_H__
