/*
 *  tvheadend - Codec Profiles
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
 * Intel Quick Sync Video (oneVPL / libvpl) encoders:
 *   h264_qsv, hevc_qsv, av1_qsv (Intel Arc / Meteor Lake and newer)
 *
 * The encoder always runs on AV_PIX_FMT_QSV surfaces. Software frames
 * (YUV420P from DVB/IPTV decoders) are converted to NV12 by the filter
 * graph and uploaded to the QSV frame pool right before encoding; see
 * src/transcoding/transcode/hwaccels/qsv.c.
 */


#include "transcoding/codec/internals.h"
#include "transcoding/transcode/hwaccels/qsv.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/ioctl.h>


/* constants ================================================================ */

/* AV_PROFILE_* replaced FF_PROFILE_* in FFmpeg 6.1 (same value) */
#ifdef AV_PROFILE_UNKNOWN
#define QSV_PROFILE_UNKNOWN             AV_PROFILE_UNKNOWN
#else
#define QSV_PROFILE_UNKNOWN             FF_PROFILE_UNKNOWN
#endif

/* MFX profile ids (mfxstructures.h), passed verbatim via "profile" */
#define QSV_PROFILE_AVC_BASELINE        66
#define QSV_PROFILE_AVC_MAIN            77
#define QSV_PROFILE_AVC_HIGH            100
#define QSV_PROFILE_HEVC_MAIN           1
#define QSV_PROFILE_AV1_MAIN            1

/* "preset" -> mfxInfoMFX.TargetUsage (1 = best quality .. 7 = best speed) */
#define QSV_PRESET_DEFAULT              0
#define QSV_PRESET_VERYSLOW             1
#define QSV_PRESET_SLOWER               2
#define QSV_PRESET_SLOW                 3
#define QSV_PRESET_MEDIUM               4   /* balanced */
#define QSV_PRESET_FAST                 5
#define QSV_PRESET_FASTER               6
#define QSV_PRESET_VERYFAST             7

/* rate control; FFmpeg's qsvenc derives the mfx RC method from options */
#define QSV_RC_AUTO                     0
#define QSV_RC_CBR                      1
#define QSV_RC_VBR                      2
#define QSV_RC_ICQ                      3
#define QSV_RC_CQP                      4

/* MFX level == level * 10 for AVC, HEVC and AV1; 0 = let the driver pick */
#define QSV_LEVEL_AUTO                  0

#define QSV_DEFAULT_BIT_RATE            4000    /* kb/s */
#define QSV_DEFAULT_QUALITY             25
#define QSV_DEFAULT_ASYNC_DEPTH         4       /* FFmpeg default */
#define QSV_DEFAULT_LA_DEPTH            40      /* MFX default */


/* qsv ====================================================================== */

typedef struct {
    TVHVideoCodecProfile;
    int preset;
    int rc_mode;
    int global_quality;
    double max_bit_rate;
    int look_ahead;
    int look_ahead_depth;
    int async_depth;
    int gop_size;
    int bf;
    int level;
} tvh_codec_profile_qsv_t;


static int
tvh_codec_profile_qsv_bit_rate(tvh_codec_profile_qsv_t *self)
{
    return self->bit_rate > 0 ? (int)self->bit_rate : QSV_DEFAULT_BIT_RATE;
}


static int
tvh_codec_profile_qsv_open(tvh_codec_profile_qsv_t *self, AVDictionary **opts)
{
    int quality = self->global_quality > 0 ? self->global_quality
                                           : QSV_DEFAULT_QUALITY;
    int bit_rate, extra_frames;

    // frames are uploaded to QSV surfaces before encoding
    AV_DICT_SET_INT(opts, "pix_fmt", AV_PIX_FMT_QSV, 0);

    if (self->preset != QSV_PRESET_DEFAULT) {
        AV_DICT_SET_INT(opts, "preset",
                        MINMAX(self->preset, QSV_PRESET_VERYSLOW,
                               QSV_PRESET_VERYFAST), 0);
    }
    // only force low power (VDEnc) when asked; "auto" lets the runtime pick,
    // which matters on Arc / Xe where VDEnc is the only encode engine
    if (self->low_power) {
        AV_DICT_SET_INT(opts, "low_power", 1, 0);
    }
    if (self->async_depth > 0) {
        AV_DICT_SET_INT(opts, "async_depth", self->async_depth, 0);
    }
    if (self->gop_size > 0) {
        AV_DICT_SET_INT(opts, "g", self->gop_size, 0);
    }
    if (self->bf >= 0) {
        AV_DICT_SET_INT(opts, "bf", self->bf, 0);
    }
    if (self->level != QSV_LEVEL_AUTO) {
        AV_DICT_SET_INT(opts, "level", self->level, 0);
    }

    switch (self->rc_mode) {
        case QSV_RC_CQP:
            // qsvenc: +qscale -> CQP, QP = global_quality / FF_QP2LAMBDA
            AV_DICT_SET_FLAGS(opts, "+qscale");
            AV_DICT_SET_INT(opts, "global_quality",
                            MINMAX(quality, 1, 51) * FF_QP2LAMBDA, 0);
            break;
        case QSV_RC_ICQ:
            // qsvenc: global_quality > 0 and no maxrate -> ICQ (LA_ICQ w/ LA)
            AV_DICT_SET_INT(opts, "global_quality", MINMAX(quality, 1, 51), 0);
            break;
        case QSV_RC_CBR:
            // qsvenc: maxrate == bitrate -> CBR
            bit_rate = tvh_codec_profile_qsv_bit_rate(self);
            AV_DICT_SET_INT(opts, "b", (int64_t)bit_rate * 1000, 0);
            AV_DICT_SET_INT(opts, "maxrate", (int64_t)bit_rate * 1000, 0);
            AV_DICT_SET_INT(opts, "bufsize", (int64_t)bit_rate * 2000, 0);
            break;
        case QSV_RC_VBR:
            bit_rate = tvh_codec_profile_qsv_bit_rate(self);
            AV_DICT_SET_INT(opts, "b", (int64_t)bit_rate * 1000, 0);
            if (self->max_bit_rate > bit_rate) {
                AV_DICT_SET_INT(opts, "maxrate",
                                (int64_t)(self->max_bit_rate * 1000), 0);
                AV_DICT_SET_INT(opts, "bufsize",
                                (int64_t)(self->max_bit_rate * 2000), 0);
            }
            break;
        case QSV_RC_AUTO:
        default:
            if (self->bit_rate > 0) {
                AV_DICT_SET_BIT_RATE(opts, self->bit_rate);
                if (self->max_bit_rate > 0) {
                    AV_DICT_SET_INT(opts, "maxrate",
                                    (int64_t)(self->max_bit_rate * 1000), 0);
                }
            } else if (self->global_quality > 0) {
                AV_DICT_SET_INT(opts, "global_quality",
                                MINMAX(self->global_quality, 1, 51), 0);
            } else {
                AV_DICT_SET_INT(opts, "b", QSV_DEFAULT_BIT_RATE * 1000, 0);
            }
            break;
    }

    // size the QSV surface pool for what the encoder may hold on to
    extra_frames = self->async_depth > 0 ? self->async_depth
                                         : QSV_DEFAULT_ASYNC_DEPTH;
    extra_frames += self->bf > 0 ? self->bf : (self->bf < 0 ? 8 : 0);
    if (self->look_ahead) {
        extra_frames += self->look_ahead_depth > 0 ? self->look_ahead_depth
                                                   : QSV_DEFAULT_LA_DEPTH;
    }
    AV_DICT_SET_INT(opts, "tvh_hw_extra_frames", extra_frames, 0);
    return 0;
}


/* device list: Intel render nodes (i915 / xe) ============================== */

typedef struct {
    int version_major;
    int version_minor;
    int version_patchlevel;
    size_t name_len;
    char *name;
    size_t date_len;
    char *date;
    size_t desc_len;
    char *desc;
} qsv_drm_version_t;

#define QSV_DRM_IOCTL_VERSION _IOWR('d', 0x00, qsv_drm_version_t)

static int
qsv_probe_device(const char *device, char *name, size_t namelen)
{
    qsv_drm_version_t dv;
    char dname[64];
    int fd;

    if ((fd = open(device, O_RDWR | O_CLOEXEC)) < 0)
        return -1;
    memset(&dv, 0, sizeof(dv));
    memset(dname, 0, sizeof(dname));
    dv.name = dname;
    dv.name_len = sizeof(dname) - 1;
    if (ioctl(fd, QSV_DRM_IOCTL_VERSION, &dv) < 0) {
        close(fd);
        return -1;
    }
    close(fd);
    // QSV only exists on Intel GPUs
    if (strcmp(dname, "i915") && strcmp(dname, "xe"))
        return -1;
    snprintf(name, namelen, "%s (%s v%d.%d.%d)", device, dname,
             dv.version_major, dv.version_minor, dv.version_patchlevel);
    return 0;
}

static htsmsg_t *
codec_profile_qsv_class_device_list(void *obj, const char *lang)
{
    htsmsg_t *result = htsmsg_create_list();
    char device[32], name[128];
    int i;

    for (i = 128; i < 160; i++) {
        snprintf(device, sizeof(device), "/dev/dri/renderD%d", i);
        if (qsv_probe_device(device, name, sizeof(name)) == 0)
            htsmsg_add_msg(result, NULL, htsmsg_create_key_val(device, name));
    }
    return result;
}


/* qsv class ================================================================ */

static htsmsg_t *
codec_profile_qsv_class_preset_list(void *obj, const char *lang)
{
    static const struct strtab tab[] = {
        {N_("Default"),             QSV_PRESET_DEFAULT},
        {N_("Very slow"),           QSV_PRESET_VERYSLOW},
        {N_("Slower"),              QSV_PRESET_SLOWER},
        {N_("Slow"),                QSV_PRESET_SLOW},
        {N_("Medium (balanced)"),   QSV_PRESET_MEDIUM},
        {N_("Fast"),                QSV_PRESET_FAST},
        {N_("Faster"),              QSV_PRESET_FASTER},
        {N_("Very fast"),           QSV_PRESET_VERYFAST},
    };
    return strtab2htsmsg(tab, 1, lang);
}

static htsmsg_t *
codec_profile_qsv_class_rc_list(void *obj, const char *lang)
{
    static const struct strtab tab[] = {
        {N_("Auto"),                            QSV_RC_AUTO},
        {N_("CBR (constant bitrate)"),          QSV_RC_CBR},
        {N_("VBR (variable bitrate)"),          QSV_RC_VBR},
        {N_("ICQ (intelligent constant quality)"), QSV_RC_ICQ},
        {N_("CQP (constant QP)"),               QSV_RC_CQP},
    };
    return strtab2htsmsg(tab, 1, lang);
}

static const codec_profile_class_t codec_profile_qsv_class = {
    {
        .ic_super      = (idclass_t *)&codec_profile_video_class,
        .ic_class      = "codec_profile_qsv",
        .ic_caption    = N_("qsv"),
        .ic_properties = (const property_t[]){
            {
                .type     = PT_STR,
                .id       = "device",
                .name     = N_("Device"),
                .desc     = N_("Intel DRM render node used for Quick Sync "
                               "(e.g. /dev/dri/renderD128 for the iGPU, "
                               "/dev/dri/renderD129 for an Intel Arc card)."),
                .group    = 3,
                .off      = offsetof(TVHCodecProfile, device),
                .list     = codec_profile_qsv_class_device_list,
                .def.s    = QSV_DEFAULT_DEVICE,
            },
            {
                .type     = PT_INT,
                .id       = "preset",
                .name     = N_("Preset"),
                .desc     = N_("Speed / quality trade-off (target usage)."),
                .group    = 3,
                .get_opts = codec_profile_class_get_opts,
                .off      = offsetof(tvh_codec_profile_qsv_t, preset),
                .list     = codec_profile_qsv_class_preset_list,
                .def.i    = QSV_PRESET_DEFAULT,
            },
            {
                .type     = PT_INT,
                .id       = "rc_mode",
                .name     = N_("Rate control"),
                .desc     = N_("Rate control method. Auto: bitrate if set, "
                               "otherwise ICQ if quality is set, otherwise "
                               "VBR at 4000 kb/s."),
                .group    = 3,
                .get_opts = codec_profile_class_get_opts,
                .off      = offsetof(tvh_codec_profile_qsv_t, rc_mode),
                .list     = codec_profile_qsv_class_rc_list,
                .def.i    = QSV_RC_AUTO,
            },
            {
                .type     = PT_DBL,
                .id       = "bit_rate",
                .name     = N_("Bitrate (kb/s) (0=auto)"),
                .desc     = N_("Target bitrate for CBR / VBR "
                               "(0 = 4000 kb/s)."),
                .group    = 3,
                .get_opts = codec_profile_class_get_opts,
                .off      = offsetof(TVHCodecProfile, bit_rate),
                .def.d    = 0,
            },
            {
                .type     = PT_DBL,
                .id       = "max_bit_rate",
                .name     = N_("Max bitrate (kb/s) (0=auto)"),
                .desc     = N_("Peak bitrate for VBR (ignored for CBR)."),
                .group    = 3,
                .get_opts = codec_profile_class_get_opts,
                .off      = offsetof(tvh_codec_profile_qsv_t, max_bit_rate),
                .def.d    = 0,
            },
            {
                .type     = PT_INT,
                .id       = "global_quality",
                .name     = N_("Quality (ICQ / QP) (0=auto)"),
                .desc     = N_("ICQ quality or constant QP [1-51], lower is "
                               "better (0 = 25)."),
                .group    = 3,
                .get_opts = codec_profile_class_get_opts,
                .off      = offsetof(tvh_codec_profile_qsv_t, global_quality),
                .intextra = INTEXTRA_RANGE(0, 51, 1),
                .def.i    = 0,
            },
            {
                .type     = PT_BOOL,
                .id       = "look_ahead",
                .name     = N_("Look-ahead"),
                .desc     = N_("Enable look-ahead bitrate control (H.264: LA "
                               "for VBR/ICQ; HEVC/AV1: extended BRC)."),
                .group    = 5,
                .opts     = PO_EXPERT,
                .get_opts = codec_profile_class_get_opts,
                .off      = offsetof(tvh_codec_profile_qsv_t, look_ahead),
                .def.i    = 0,
            },
            {
                .type     = PT_INT,
                .id       = "look_ahead_depth",
                .name     = N_("Look-ahead depth (0=auto)"),
                .desc     = N_("Number of frames to look ahead [0-100]."),
                .group    = 5,
                .opts     = PO_EXPERT,
                .get_opts = codec_profile_class_get_opts,
                .off      = offsetof(tvh_codec_profile_qsv_t, look_ahead_depth),
                .intextra = INTEXTRA_RANGE(0, 100, 1),
                .def.i    = 0,
            },
            {
                .type     = PT_BOOL,
                .id       = "low_power",
                .name     = N_("Low power (VDEnc)"),
                .desc     = N_("Force the low power fixed-function encoder. "
                               "Unchecked = auto (runtime default)."),
                .group    = 5,
                .opts     = PO_EXPERT,
                .get_opts = codec_profile_class_get_opts,
                .off      = offsetof(TVHCodecProfile, low_power),
                .def.i    = 0,
            },
            {
                .type     = PT_INT,
                .id       = "async_depth",
                .name     = N_("Async depth (0=auto)"),
                .desc     = N_("Maximum processing parallelism [0-16] "
                               "(0 = 4)."),
                .group    = 5,
                .opts     = PO_EXPERT,
                .get_opts = codec_profile_class_get_opts,
                .off      = offsetof(tvh_codec_profile_qsv_t, async_depth),
                .intextra = INTEXTRA_RANGE(0, 16, 1),
                .def.i    = 0,
            },
            {
                .type     = PT_INT,
                .id       = "gop_size",
                .name     = N_("GOP size (0=auto)"),
                .desc     = N_("Keyframe interval in frames (0 = 3 seconds)."),
                .group    = 5,
                .opts     = PO_EXPERT,
                .get_opts = codec_profile_class_get_opts,
                .off      = offsetof(tvh_codec_profile_qsv_t, gop_size),
                .intextra = INTEXTRA_RANGE(0, 1000, 1),
                .def.i    = 0,
            },
            {
                .type     = PT_INT,
                .id       = "bf",
                .name     = N_("B-frames (-1=auto)"),
                .desc     = N_("Maximum number of consecutive B-frames "
                               "[-1-16]."),
                .group    = 5,
                .opts     = PO_EXPERT,
                .get_opts = codec_profile_class_get_opts,
                .off      = offsetof(tvh_codec_profile_qsv_t, bf),
                .intextra = INTEXTRA_RANGE(-1, 16, 1),
                .def.i    = 0,
            },
            {}
        }
    },
    .open = (codec_profile_open_meth)tvh_codec_profile_qsv_open,
};


/* h264_qsv ================================================================= */

static const AVProfile qsv_h264_profiles[] = {
    { QSV_PROFILE_AVC_BASELINE, "Baseline" },
    { QSV_PROFILE_AVC_MAIN,     "Main" },
    { QSV_PROFILE_AVC_HIGH,     "High" },
    { QSV_PROFILE_UNKNOWN },
};

static int
tvh_codec_profile_qsv_h264_open(tvh_codec_profile_qsv_t *self,
                                AVDictionary **opts)
{
    // LA bitrate control: VBR -> LA, ICQ -> LA_ICQ (not valid for CQP/CBR)
    if (self->look_ahead &&
        self->rc_mode != QSV_RC_CQP && self->rc_mode != QSV_RC_CBR) {
        AV_DICT_SET_INT(opts, "look_ahead", 1, 0);
        if (self->look_ahead_depth > 0) {
            AV_DICT_SET_INT(opts, "look_ahead_depth",
                            self->look_ahead_depth, 0);
        }
    }
    return 0;
}

static htsmsg_t *
codec_profile_qsv_class_level_list_h264(void *obj, const char *lang)
{
    static const struct strtab tab[] = {
        {N_("Auto"), QSV_LEVEL_AUTO},
        {"1.0", 10}, {"1.1", 11}, {"1.2", 12}, {"1.3", 13},
        {"2.0", 20}, {"2.1", 21}, {"2.2", 22},
        {"3.0", 30}, {"3.1", 31}, {"3.2", 32},
        {"4.0", 40}, {"4.1", 41}, {"4.2", 42},
        {"5.0", 50}, {"5.1", 51}, {"5.2", 52},
        {"6.0", 60}, {"6.1", 61}, {"6.2", 62},
    };
    return strtab2htsmsg(tab, 1, lang);
}

static const codec_profile_class_t codec_profile_qsv_h264_class = {
    {
        .ic_super      = (idclass_t *)&codec_profile_qsv_class,
        .ic_class      = "codec_profile_qsv_h264",
        .ic_caption    = N_("qsv_h264"),
        .ic_properties = (const property_t[]){
            {
                .type     = PT_INT,
                .id       = "level",
                .name     = N_("Level"),
                .desc     = N_("Override the level."),
                .group    = 4,
                .opts     = PO_EXPERT,
                .off      = offsetof(tvh_codec_profile_qsv_t, level),
                .list     = codec_profile_qsv_class_level_list_h264,
                .def.i    = QSV_LEVEL_AUTO,
            },
            {}
        }
    },
    .open = (codec_profile_open_meth)tvh_codec_profile_qsv_h264_open,
};

TVHVideoCodec tvh_codec_qsv_h264 = {
    .name            = "h264_qsv",
    .size            = sizeof(tvh_codec_profile_qsv_t),
    .idclass         = &codec_profile_qsv_h264_class,
    .profiles        = qsv_h264_profiles,
    .profile_init    = tvh_codec_profile_video_init,
    .profile_destroy = tvh_codec_profile_video_destroy,
};


/* hevc_qsv / av1_qsv shared ================================================ */

static int
tvh_codec_profile_qsv_extbrc_open(tvh_codec_profile_qsv_t *self,
                                  AVDictionary **opts)
{
    // HEVC / AV1 look-ahead is only available through extended BRC
    if (self->look_ahead && self->rc_mode != QSV_RC_CQP) {
        AV_DICT_SET_INT(opts, "extbrc", 1, 0);
        AV_DICT_SET_INT(opts, "look_ahead_depth",
                        self->look_ahead_depth > 0 ? self->look_ahead_depth
                                                   : QSV_DEFAULT_LA_DEPTH, 0);
    }
    return 0;
}


/* hevc_qsv ================================================================= */

static const AVProfile qsv_hevc_profiles[] = {
    { QSV_PROFILE_HEVC_MAIN, "Main" },
    { QSV_PROFILE_UNKNOWN },
};

static htsmsg_t *
codec_profile_qsv_class_level_list_hevc(void *obj, const char *lang)
{
    static const struct strtab tab[] = {
        {N_("Auto"), QSV_LEVEL_AUTO},
        {"1.0", 10},
        {"2.0", 20}, {"2.1", 21},
        {"3.0", 30}, {"3.1", 31},
        {"4.0", 40}, {"4.1", 41},
        {"5.0", 50}, {"5.1", 51}, {"5.2", 52},
        {"6.0", 60}, {"6.1", 61}, {"6.2", 62},
    };
    return strtab2htsmsg(tab, 1, lang);
}

static const codec_profile_class_t codec_profile_qsv_hevc_class = {
    {
        .ic_super      = (idclass_t *)&codec_profile_qsv_class,
        .ic_class      = "codec_profile_qsv_hevc",
        .ic_caption    = N_("qsv_hevc"),
        .ic_properties = (const property_t[]){
            {
                .type     = PT_INT,
                .id       = "level",
                .name     = N_("Level"),
                .desc     = N_("Override the level."),
                .group    = 4,
                .opts     = PO_EXPERT,
                .off      = offsetof(tvh_codec_profile_qsv_t, level),
                .list     = codec_profile_qsv_class_level_list_hevc,
                .def.i    = QSV_LEVEL_AUTO,
            },
            {}
        }
    },
    .open = (codec_profile_open_meth)tvh_codec_profile_qsv_extbrc_open,
};

TVHVideoCodec tvh_codec_qsv_hevc = {
    .name            = "hevc_qsv",
    .size            = sizeof(tvh_codec_profile_qsv_t),
    .idclass         = &codec_profile_qsv_hevc_class,
    .profiles        = qsv_hevc_profiles,
    .profile_init    = tvh_codec_profile_video_init,
    .profile_destroy = tvh_codec_profile_video_destroy,
};


/* av1_qsv ================================================================== */

static const AVProfile qsv_av1_profiles[] = {
    { QSV_PROFILE_AV1_MAIN, "Main" },
    { QSV_PROFILE_UNKNOWN },
};

static htsmsg_t *
codec_profile_qsv_class_level_list_av1(void *obj, const char *lang)
{
    static const struct strtab tab[] = {
        {N_("Auto"), QSV_LEVEL_AUTO},
        {"2.0", 20}, {"2.1", 21},
        {"3.0", 30}, {"3.1", 31},
        {"4.0", 40}, {"4.1", 41},
        {"5.0", 50}, {"5.1", 51}, {"5.2", 52}, {"5.3", 53},
        {"6.0", 60}, {"6.1", 61}, {"6.2", 62}, {"6.3", 63},
    };
    return strtab2htsmsg(tab, 1, lang);
}

static const codec_profile_class_t codec_profile_qsv_av1_class = {
    {
        .ic_super      = (idclass_t *)&codec_profile_qsv_class,
        .ic_class      = "codec_profile_qsv_av1",
        .ic_caption    = N_("qsv_av1"),
        .ic_properties = (const property_t[]){
            {
                .type     = PT_INT,
                .id       = "level",
                .name     = N_("Level"),
                .desc     = N_("Override the level."),
                .group    = 4,
                .opts     = PO_EXPERT,
                .off      = offsetof(tvh_codec_profile_qsv_t, level),
                .list     = codec_profile_qsv_class_level_list_av1,
                .def.i    = QSV_LEVEL_AUTO,
            },
            {}
        }
    },
    .open = (codec_profile_open_meth)tvh_codec_profile_qsv_extbrc_open,
};

TVHVideoCodec tvh_codec_qsv_av1 = {
    .name            = "av1_qsv",
    .size            = sizeof(tvh_codec_profile_qsv_t),
    .idclass         = &codec_profile_qsv_av1_class,
    .profiles        = qsv_av1_profiles,
    .profile_init    = tvh_codec_profile_video_init,
    .profile_destroy = tvh_codec_profile_video_destroy,
};
