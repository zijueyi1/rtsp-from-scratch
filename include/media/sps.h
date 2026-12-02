#ifndef RTSP_SPS_H
#define RTSP_SPS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * @file sps.h
 * @brief Reading the fields of an H.264 sequence parameter set.
 *
 * The SDP needs three things that live inside the SPS: the profile and level
 * bytes for `profile-level-id`, and the picture size a player reports so a user
 * can tell which stream they are looking at. All three come from a bit level
 * parse, because the SPS is Exp-Golomb coded rather than byte aligned.
 */

/** Fields extracted from a sequence parameter set. */
typedef struct {
    unsigned profile_idc;
    unsigned constraint_flags; /**< the byte between profile and level */
    unsigned level_idc;
    unsigned seq_parameter_set_id;
    unsigned chroma_format_idc;
    unsigned bit_depth_luma;
    unsigned bit_depth_chroma;
    unsigned log2_max_frame_num;
    unsigned pic_order_cnt_type;
    unsigned log2_max_pic_order_cnt_lsb;
    unsigned max_num_ref_frames;
    unsigned pic_width_in_mbs;
    unsigned pic_height_in_map_units;
    unsigned frame_mbs_only;
    unsigned crop_left;
    unsigned crop_right;
    unsigned crop_top;
    unsigned crop_bottom;

    /** Derived, ready for display. */
    unsigned width;
    unsigned height;
    unsigned fps; /**< from the VUI timing info, 0 when absent */
    bool fixed_frame_rate;
} sps_info_t;

/**
 * Parse a sequence parameter set.
 *
 * @param nal        NAL unit bytes, starting at the NAL header
 * @param len        NAL length including the header byte
 * @param out        destination, filled only on success
 * @return true when the parse completed; a truncated or unsupported SPS returns
 *         false rather than a partially filled struct
 */
bool sps_parse(const uint8_t *nal, size_t len, sps_info_t *out);

/**
 * Build the three byte `profile-level-id` value used in SDP.
 *
 * @return the value as a 24 bit integer, most significant byte first
 */
uint32_t sps_profile_level_id(const sps_info_t *sps);

#endif /* RTSP_SPS_H */
