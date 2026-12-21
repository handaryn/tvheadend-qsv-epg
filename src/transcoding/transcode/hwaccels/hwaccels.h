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


#ifndef TVH_TRANSCODING_TRANSCODE_HWACCELS_H__
#define TVH_TRANSCODING_TRANSCODE_HWACCELS_H__


#include "tvheadend.h"

#include <libavcodec/avcodec.h>


/* decoding ================================================================= */

/* dedicated hw decoder for this encoder (QSV) or NULL */
const AVCodec *
hwaccels_decode_find_decoder(const AVCodec *oavcodec, enum AVCodecID codec_id);

/* is this a decoder returned by hwaccels_decode_find_decoder()? */
int
hwaccels_decode_is_dedicated(const AVCodec *avcodec);

/* called before a dedicated decoder is opened, may be called repeatedly */
int
hwaccels_decode_open(AVCodecContext *avctx, int extra_hw_frames);

enum AVPixelFormat
hwaccels_decode_get_format(AVCodecContext *avctx,
                           const enum AVPixelFormat *pix_fmts);

void
hwaccels_decode_close_context(AVCodecContext *avctx);

int
hwaccels_get_scale_filter(AVCodecContext *iavctx, AVCodecContext *oavctx,
                          char *filter, size_t filter_len);

int
hwaccels_get_deint_filter(AVCodecContext *avctx, char *filter, size_t filter_len);

/* append the second filter to the first one when both can be done in one pass
 * (the second one is cleared then) */
void
hwaccels_merge_filters(AVCodecContext *avctx, char *filter, size_t filter_len,
                       char *filter2);

int
hwaccels_get_denoise_filter(AVCodecContext *avctx, int value, char *filter, size_t filter_len);

int
hwaccels_get_sharpness_filter(AVCodecContext *avctx, int value, char *filter, size_t filter_len);


/* encoding ================================================================= */

int
hwaccels_encode_setup_context(AVCodecContext *avctx, int low_power);

/* use the hw frame pool of the filter graph (before the encoder is opened) */
int
hwaccels_encode_set_frames(AVCodecContext *avctx, AVBufferRef *hw_frames_ref);

/* upload a software frame to the encoder's hw frame pool when the encoder
 * does not get hw frames from the filter graph (QSV); no-op otherwise */
int
hwaccels_encode_upload_frame(AVCodecContext *avctx, AVFrame *avframe);

/* pix_fmt the filter graph must output for this encoder */
enum AVPixelFormat
hwaccels_encode_get_filter_pix_fmt(AVCodecContext *avctx);

void
hwaccels_encode_close_context(AVCodecContext *avctx);


/* module =================================================================== */

void
hwaccels_init(void);

void
hwaccels_done(void);


#endif // TVH_TRANSCODING_TRANSCODE_HWACCELS_H__
