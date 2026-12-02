/**
 * @file sps.c
 * @brief Bit level parse of an H.264 sequence parameter set.
 *
 * The SPS is Exp-Golomb coded and has a shape that depends on the profile, so
 * the parser cannot simply read fixed offsets. Every field is consumed in the
 * order the specification defines; getting that order wrong makes the picture
 * size come out as a plausible but wrong number, which is harder to notice than
 * a parse failure.
 */
#include "media/sps.h"

#include "media/annexb.h"

#include <string.h>

/** A bit reader over a byte buffer, most significant bit first. */
typedef struct {
    const uint8_t *data;
    size_t bit_len;
    size_t bit_pos;
    bool error;
} bit_reader_t;

/** Bytes of RBSP emulation prevention to strip before reading. */
#define RBSP_MAX 4096

static void br_init(bit_reader_t *br, const uint8_t *data, size_t len)
{
    br->data = data;
    br->bit_len = len * 8;
    br->bit_pos = 0;
    br->error = false;
}

static unsigned br_u(bit_reader_t *br, unsigned count)
{
    unsigned value = 0;
    unsigned i;

    if (count > 32 || br->bit_pos + count > br->bit_len) {
        br->error = true;
        return 0;
    }
    for (i = 0; i < count; ++i) {
        size_t bit = br->bit_pos + i;
        unsigned byte = br->data[bit >> 3];
        unsigned shift = 7 - (unsigned)(bit & 7u);

        value = (value << 1) | ((byte >> shift) & 1u);
    }
    br->bit_pos += count;
    return value;
}

/** Unsigned Exp-Golomb, the coding used for almost every field in the SPS. */
static unsigned br_ue(bit_reader_t *br)
{
    unsigned leading_zeros = 0;
    unsigned suffix;

    while (!br->error) {
        if (br->bit_pos >= br->bit_len) {
            br->error = true;
            return 0;
        }
        if (br_u(br, 1) != 0) {
            break;
        }
        leading_zeros += 1;
        /*
         * A legitimate code never has more than 31 leading zeros. Beyond that
         * the stream is corrupt, and continuing would shift by an undefined
         * amount and read out of bounds.
         */
        if (leading_zeros > 31) {
            br->error = true;
            return 0;
        }
    }
    if (leading_zeros == 0) {
        return 0;
    }
    suffix = br_u(br, leading_zeros);
    if (br->error) {
        return 0;
    }
    return (1u << leading_zeros) - 1u + suffix;
}

/** Signed Exp-Golomb: the unsigned value mapped onto the alternating sequence. */
static int br_se(bit_reader_t *br)
{
    unsigned code = br_ue(br);
    int magnitude = (int)((code + 1) / 2);

    return (code & 1u) != 0 ? magnitude : -magnitude;
}

/**
 * Remove emulation prevention bytes.
 *
 * The encoder inserts 0x03 after any 0x0000 that would otherwise be followed by
 * a byte of 0x00, 0x01, 0x02 or 0x03, so the payload never contains a start
 * code. A parser that reads the raw bytes sees those 0x03 bytes as data and
 * every subsequent field shifts.
 *
 * @return the RBSP length, or 0 when the destination is too small
 */
static size_t strip_emulation_prevention(const uint8_t *src, size_t len,
                                         uint8_t *dst, size_t dst_size)
{
    size_t in;
    size_t out = 0;
    unsigned zeros = 0;

    for (in = 0; in < len; ++in) {
        if (zeros >= 2 && src[in] == 0x03) {
            /*
             * Drop the 0x03 and reset the run: the next byte is payload again,
             * even when it is itself a zero.
             */
            zeros = 0;
            continue;
        }
        if (out >= dst_size) {
            return 0;
        }
        dst[out++] = src[in];
        if (src[in] == 0x00) {
            zeros += 1;
        } else {
            zeros = 0;
        }
    }
    return out;
}

/** Skip the VUI's colour description block, which precedes the timing info. */
static void skip_vui_colour(bit_reader_t *br)
{
    unsigned aspect_ratio_info_present = br_u(br, 1);
    unsigned overscan_info_present;
    unsigned video_signal_type_present;
    unsigned chroma_loc_info_present;

    if (aspect_ratio_info_present != 0) {
        unsigned aspect_ratio_idc = br_u(br, 8);

        /* 255 is Extended_SAR, which carries an explicit width and height. */
        if (aspect_ratio_idc == 255) {
            (void)br_u(br, 16);
            (void)br_u(br, 16);
        }
    }
    overscan_info_present = br_u(br, 1);
    if (overscan_info_present != 0) {
        (void)br_u(br, 1);
    }
    video_signal_type_present = br_u(br, 1);
    if (video_signal_type_present != 0) {
        (void)br_u(br, 3);  /* video_format */
        (void)br_u(br, 1);  /* video_full_range_flag */
        if (br_u(br, 1) != 0) {
            (void)br_u(br, 8);  /* colour_primaries */
            (void)br_u(br, 8);  /* transfer_characteristics */
            (void)br_u(br, 8);  /* matrix_coefficients */
        }
    }
    chroma_loc_info_present = br_u(br, 1);
    if (chroma_loc_info_present != 0) {
        (void)br_ue(br);  /* chroma_sample_loc_type_top_field */
        (void)br_ue(br);  /* chroma_sample_loc_type_bottom_field */
    }
}

/**
 * Read the VUI for timing information.
 *
 * Only `num_units_in_tick` and `time_scale` matter here. The frame rate follows
 * from them: a tick is `num_units_in_tick / time_scale` seconds, and the clock
 * counts two ticks per frame when `fixed_frame_rate_flag` is set, because the
 * field is defined for interlaced material where a frame is two fields.
 */
static void parse_vui_timing(bit_reader_t *br, sps_info_t *out)
{
    if (br_u(br, 1) == 0) {
        return;
    }
    skip_vui_colour(br);

    if (br_u(br, 1) != 0) {
        unsigned num_units_in_tick = br_u(br, 32);
        unsigned time_scale = br_u(br, 32);

        if (num_units_in_tick > 0 && time_scale > 0) {
            unsigned rate = time_scale / (2u * num_units_in_tick);

            /*
             * Guard against a nonsensical quotient from a corrupt stream: the
             * timestamp step is derived from this later, so a wild value would
             * produce a clock that no client can follow.
             */
            if (rate >= 1 && rate <= 240) {
                out->fps = rate;
            }
        }
    }
    out->fixed_frame_rate = br_u(br, 1) != 0;
}

bool sps_parse(const uint8_t *nal, size_t len, sps_info_t *out)
{
    uint8_t rbsp[RBSP_MAX];
    size_t rbsp_len;
    bit_reader_t br;
    sps_info_t info;
    unsigned separate_colour_plane;

    if (nal == NULL || out == NULL || len < 2) {
        return false;
    }
    if (nal_type_of(nal[0]) != NAL_TYPE_SPS) {
        return false;
    }

    memset(&info, 0, sizeof(info));
    rbsp_len = strip_emulation_prevention(nal + 1, len - 1, rbsp, sizeof(rbsp));
    if (rbsp_len == 0) {
        return false;
    }
    br_init(&br, rbsp, rbsp_len);

    info.profile_idc = br_u(&br, 8);
    info.constraint_flags = br_u(&br, 8);
    info.level_idc = br_u(&br, 8);
    info.seq_parameter_set_id = br_ue(&br);

    /*
     * The high profiles add chroma format and bit depths before the picture
     * geometry. Profiles in this set are the ones defined with that extension;
     * a baseline or main SPS omits the block entirely.
     */
    info.chroma_format_idc = 1;
    info.bit_depth_luma = 8;
    info.bit_depth_chroma = 8;
    switch (info.profile_idc) {
    case 100: case 110: case 122: case 244: case 44:
    case 83: case 86: case 118: case 128: case 138: case 139: case 134: case 135:
        info.chroma_format_idc = br_ue(&br);
        if (info.chroma_format_idc == 3) {
            separate_colour_plane = br_u(&br, 1);
            (void)separate_colour_plane;
        }
        info.bit_depth_luma = br_ue(&br) + 8;
        info.bit_depth_chroma = br_ue(&br) + 8;
        /* qpprime_y_zero_transform_bypass_flag, then seq_scaling_matrix_present */
        (void)br_u(&br, 1);
        if (br_u(&br, 1) != 0) {
            unsigned count = info.chroma_format_idc != 3 ? 8u : 12u;
            unsigned i;

            for (i = 0; i < count; ++i) {
                if (br_u(&br, 1) != 0) {
                    unsigned size = i < 6 ? 16u : 64u;
                    unsigned last_scale = 8;
                    unsigned next_scale = 8;
                    unsigned j;

                    for (j = 0; j < size; ++j) {
                        if (next_scale != 0) {
                            int delta = br_se(&br);

                            next_scale = (unsigned)((int)last_scale + delta + 256) % 256;
                        }
                        if (next_scale != 0) {
                            last_scale = next_scale;
                        }
                    }
                }
            }
        }
        break;
    default:
        break;
    }

    info.log2_max_frame_num = br_ue(&br) + 4;
    info.pic_order_cnt_type = br_ue(&br);
    if (info.pic_order_cnt_type == 0) {
        info.log2_max_pic_order_cnt_lsb = br_ue(&br) + 4;
    } else if (info.pic_order_cnt_type == 1) {
        unsigned i;
        unsigned cycle;

        (void)br_u(&br, 1);  /* delta_pic_order_always_zero_flag */
        (void)br_se(&br);    /* offset_for_non_ref_pic */
        (void)br_se(&br);    /* offset_for_top_to_bottom_field */
        cycle = br_ue(&br);
        if (cycle > 255) {
            return false;
        }
        for (i = 0; i < cycle; ++i) {
            (void)br_se(&br);
        }
    }

    info.max_num_ref_frames = br_ue(&br);
    (void)br_u(&br, 1);  /* gaps_in_frame_num_value_allowed_flag */

    info.pic_width_in_mbs = br_ue(&br) + 1;
    info.pic_height_in_map_units = br_ue(&br) + 1;
    info.frame_mbs_only = br_u(&br, 1);

    if (info.frame_mbs_only == 0) {
        (void)br_u(&br, 1);  /* mb_adaptive_frame_field_flag */
    }
    (void)br_u(&br, 1);  /* direct_8x8_inference_flag */

    if (br_u(&br, 1) != 0) {
        info.crop_left = br_ue(&br);
        info.crop_right = br_ue(&br);
        info.crop_top = br_ue(&br);
        info.crop_bottom = br_ue(&br);
    }

    parse_vui_timing(&br, &info);

    if (br.error) {
        return false;
    }

    /*
     * Geometry, following the derivation in the specification. The crop unit
     * depends on the chroma format and on whether the picture is a frame: for
     * 4:2:0 frame coded content one crop unit is two luma samples in both
     * directions.
     */
    {
        unsigned width = info.pic_width_in_mbs * 16;
        unsigned height = (2 - info.frame_mbs_only) * info.pic_height_in_map_units * 16;
        unsigned crop_unit_x = 1;
        unsigned crop_unit_y = (2 - info.frame_mbs_only);

        if (info.chroma_format_idc == 1 || info.chroma_format_idc == 2) {
            crop_unit_x = 2;
            crop_unit_y *= 2;
        } else if (info.chroma_format_idc == 3) {
            crop_unit_x = 1;
            crop_unit_y *= 1;
        }

        width -= (info.crop_left + info.crop_right) * crop_unit_x;
        height -= (info.crop_top + info.crop_bottom) * crop_unit_y;
        info.width = width;
        info.height = height;
    }

    *out = info;
    return true;
}

uint32_t sps_profile_level_id(const sps_info_t *sps)
{
    if (sps == NULL) {
        return 0;
    }
    return ((uint32_t)(sps->profile_idc & 0xFFu) << 16) |
           ((uint32_t)(sps->constraint_flags & 0xFFu) << 8) |
           (uint32_t)(sps->level_idc & 0xFFu);
}
