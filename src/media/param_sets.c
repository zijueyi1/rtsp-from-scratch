/**
 * @file param_sets.c
 * @brief Capture of the SPS/PPS pair and its SDP encodings.
 *
 * The two encodings here are the whole point of this module. A description that
 * advertises parameter sets the decoder cannot parse is worse than one that
 * omits them, because the client trusts it and then fails on the first frame
 * with no indication of why. Both values are therefore computed from the actual
 * bytes the encoder emitted, never written as a fixed literal.
 */
#include "media/param_sets.h"

#include <stdio.h>
#include <string.h>

#include "media/annexb.h"
#include "util/base64.h"

void param_sets_init(param_sets_t *ps)
{
    if (ps == NULL) {
        return;
    }
    memset(ps, 0, sizeof(*ps));
}

/** Copy one unit into its slot, replacing whatever was there. */
static bool store(param_set_t *slot, const uint8_t *nal, size_t len)
{
    if (len == 0 || len > PARAM_SET_MAX) {
        return false;
    }
    memcpy(slot->data, nal, len);
    slot->len = len;
    slot->valid = true;
    return true;
}

bool param_sets_offer(param_sets_t *ps, const uint8_t *nal, size_t len)
{
    unsigned type;

    if (ps == NULL || nal == NULL || len == 0) {
        return false;
    }
    type = nal_type_of(nal[0]);

    if (type == NAL_TYPE_PPS) {
        if (!store(&ps->pps, nal, len)) {
            return false;
        }
    } else if (type == NAL_TYPE_SPS) {
        sps_info_t info;

        if (!store(&ps->sps, nal, len)) {
            return false;
        }
        /*
         * The resolution and frame rate come from the SPS, and both feed the
         * description. A SPS this parser cannot read leaves the pair marked
         * incomplete, which keeps a half understood stream from being described.
         */
        if (sps_parse(nal, len, &info)) {
            ps->info = info;
        } else {
            memset(&ps->info, 0, sizeof(ps->info));
        }
    } else {
        return false;
    }

    ps->complete = ps->sps.valid && ps->pps.valid && ps->info.width > 0;
    return ps->complete;
}

size_t param_sets_format_sprop(const param_sets_t *ps, char *dst, size_t dst_size)
{
    size_t need_chars;
    int written;

    if (ps == NULL || dst == NULL || !ps->sps.valid || !ps->pps.valid) {
        return 0;
    }

    /*
     * Both encodes are bounded before touching dst so a short buffer cannot
     * produce a truncated base64 string, which would decode to different bytes
     * than the ones the encoder sent.
     */
    need_chars = sizeof("sprop-parameter-sets=") +
                 BASE64_ENCODED_SIZE(ps->sps.len) + 1 +
                 BASE64_ENCODED_SIZE(ps->pps.len);
    if (dst_size < need_chars + 1) {
        return 0;
    }

    written = snprintf(dst, dst_size, "sprop-parameter-sets=");
    if (written < 0) {
        return 0;
    }
    {
        size_t at = (size_t)written;
        size_t n;

        n = base64_encode(dst + at, dst_size - at, ps->sps.data, ps->sps.len);
        if (n == 0) {
            return 0;
        }
        at += n;

        if (at + 2 > dst_size) {
            return 0;
        }
        dst[at++] = ',';
        dst[at] = '\0';

        n = base64_encode(dst + at, dst_size - at, ps->pps.data, ps->pps.len);
        if (n == 0) {
            return 0;
        }
        at += n;
        return at;
    }
}

size_t param_sets_format_profile_level(const param_sets_t *ps, char *dst, size_t dst_size)
{
    uint32_t value;
    int written;

    if (ps == NULL || dst == NULL || ps->info.width == 0) {
        return 0;
    }
    value = sps_profile_level_id(&ps->info);
    written = snprintf(dst, dst_size, "%06X", (unsigned)value);
    if (written < 0 || (size_t)written >= dst_size) {
        return 0;
    }
    return (size_t)written;
}
