#ifndef RTSP_PARAM_SETS_H
#define RTSP_PARAM_SETS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "media/sps.h"

/** Upper bound on a parameter set, from the specification's own limits. */
#define PARAM_SET_MAX 1024

/**
 * @file param_sets.h
 * @brief The SPS and PPS pair a stream description needs.
 *
 * A decoder needs both parameter sets before it can decode anything. They arrive
 * in band, repeated before every IDR, but a client that joins and asks for a
 * description has not received any media yet, so the description has to carry
 * them out of band. This module holds the copied bytes and produces the base64
 * forms the `fmtp` attribute needs.
 */

/** One parameter set, copied out of the stream. */
typedef struct {
    uint8_t data[PARAM_SET_MAX];
    size_t len;
    bool valid;
} param_set_t;

/** A matched SPS and PPS pair plus the fields derived from the SPS. */
typedef struct {
    param_set_t sps;
    param_set_t pps;
    sps_info_t info;
    bool complete;
} param_sets_t;

/** Reset to empty. */
void param_sets_init(param_sets_t *ps);

/**
 * Offer a NAL unit; SPS and PPS units are copied, everything else is ignored.
 *
 * @return true when this unit completed the pair
 */
bool param_sets_offer(param_sets_t *ps, const uint8_t *nal, size_t len);

/**
 * Write `sprop-parameter-sets=<b64sps>,<b64pps>` into @p dst.
 *
 * @return the number of characters written, or 0 when the pair is incomplete or
 *         the buffer is too small
 */
size_t param_sets_format_sprop(const param_sets_t *ps, char *dst, size_t dst_size);

/**
 * Write the pair as a SDP `profile-level-id` value in upper case hex.
 *
 * @return characters written, or 0 on failure
 */
size_t param_sets_format_profile_level(const param_sets_t *ps, char *dst, size_t dst_size);

#endif /* RTSP_PARAM_SETS_H */
