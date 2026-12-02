/**
 * @file annexb.c
 * @brief Start code scanning for H.264 elementary streams.
 */
#include "media/annexb.h"

#include <string.h>

/**
 * Sequential bit reader over an RBSP, MSB first.
 *
 * Deliberately minimal: the only field this file needs is `first_mb_in_slice`, and
 * a full slice header parser would drag in the SPS for frame_num widths. Two
 * bytes of state and one accessor is enough.
 */
typedef struct {
    const uint8_t *data;
    size_t len;
    size_t bit;
    bool error;
} rbsp_bits_t;

/** Read one bit, or set the error flag at end of data. */
static unsigned bits_get(rbsp_bits_t *br)
{
    unsigned value;

    if (br->bit >= br->len * 8) {
        br->error = true;
        return 0;
    }
    value = (unsigned)((br->data[br->bit >> 3] >> (7 - (br->bit & 7u))) & 0x1u);
    br->bit += 1;
    return value;
}

/** Unsigned Exp-Golomb: leading zeros, then a one, then that many bits. */
static unsigned bits_ue(rbsp_bits_t *br)
{
    unsigned leading_zeros = 0;
    unsigned suffix = 0;
    unsigned i;

    while (bits_get(br) == 0) {
        leading_zeros += 1;
        if (leading_zeros > 31) {
            br->error = true;
            return 0;
        }
    }
    for (i = 0; i < leading_zeros; ++i) {
        suffix = (suffix << 1) | bits_get(br);
    }
    if (br->error) {
        return 0;
    }
    return (1u << leading_zeros) - 1u + suffix;
}

bool nal_first_mb_in_slice(const nal_unit_t *nal, unsigned *out)
{
    uint8_t rbsp[64];
    size_t in;
    size_t used = 0;
    unsigned zeros = 0;
    rbsp_bits_t br;

    if (nal == NULL || out == NULL || nal->data == NULL || nal->len < 2) {
        return false;
    }
    if (!nal_is_slice(nal_type_of(nal->data[0]))) {
        return false;
    }

    /*
     * Strip emulation prevention bytes. The slice header is RBSP, and a 0x03 that
     * the encoder inserted would otherwise be read as payload, shifting every
     * following bit. Only the head of the header is needed, so a small window
     * suffices.
     */
    for (in = 1; in < nal->len && used < sizeof(rbsp); ++in) {
        if (zeros >= 2 && nal->data[in] == 0x03) {
            zeros = 0;
            continue;
        }
        rbsp[used++] = nal->data[in];
        zeros = nal->data[in] == 0x00 ? zeros + 1 : 0;
    }
    if (used == 0) {
        return false;
    }

    br.data = rbsp;
    br.len = used;
    br.bit = 0;
    br.error = false;

    *out = bits_ue(&br);
    return !br.error;
}

/**
 * Locate the next start code at or after @p from.
 *
 * @param base   first byte of the original buffer, the floor for a look back
 * @param from   first byte this search may start at
 * @param end    one past the last byte of the buffer
 * @param code   set to the first byte of the start code, three or four wide
 * @param body   set to the first byte after the start code
 * @return true when a code was found
 */
static bool find_start_code(const uint8_t *base, const uint8_t *from,
                            const uint8_t *end, const uint8_t **code,
                            const uint8_t **body)
{
    const uint8_t *p = from;

    while (p + 3 <= end) {
        if (p[0] == 0x00 && p[1] == 0x00 && p[2] == 0x01) {
            const uint8_t *start = p;

            /*
             * A zero immediately before the three byte pattern makes it the
             * four byte form. The look back has to stay inside the buffer: a hit
             * at the very first byte cannot be the four byte form because there
             * is nothing to its left in this buffer.
             */
            if (start > base && start[-1] == 0x00) {
                start -= 1;
            }
            *code = start;
            *body = p + 3;
            return true;
        }
        ++p;
    }
    return false;
}

void annexb_iter_init(annexb_iter_t *it, const uint8_t *data, size_t len)
{
    const uint8_t *code = NULL;
    const uint8_t *body = NULL;

    it->base = data;
    it->cursor = data;
    it->unit_start = data;
    it->end = data + len;

    if (data == NULL || len == 0) {
        it->cursor = it->end;
        it->base = it->end;
        it->unit_start = it->end;
        return;
    }

    /*
     * Skip anything before the first start code, so a capture that begins mid
     * unit or with junk is recovered instead of rejected.
     */
    if (!find_start_code(it->base, data, it->end, &code, &body)) {
        it->cursor = it->end;
        it->unit_start = it->end;
        return;
    }
    it->cursor = body;
    it->unit_start = code;
}

bool annexb_iter_next(annexb_iter_t *it, nal_unit_t *out)
{
    const uint8_t *code = NULL;
    const uint8_t *body = NULL;
    const uint8_t *nal_end;
    bool found;

    for (;;) {
        if (it->cursor >= it->end) {
            return false;
        }

        /*
         * The iterator sits just past a start code, so this unit runs to the
         * next one. Searching from the current position rather than from the
         * unit start keeps a zero byte inside the payload from being read as a
         * code prefix.
         */
        found = find_start_code(it->base, it->cursor, it->end, &code, &body);
        nal_end = found ? code : it->end;

        out->data = it->cursor;
        out->len = (size_t)(nal_end - it->cursor);
        out->start = it->unit_start;

        /*
         * Trailing zeros belong to the following start code, not to this unit.
         * Leaving them in would make a NAL appear to end with a partial code and
         * desynchronise the byte accounting in the access unit assembler.
         */
        while (out->len > 0 && out->data[out->len - 1] == 0x00) {
            out->len -= 1;
        }

        it->cursor = found ? body : it->end;
        it->unit_start = found ? code : it->end;

        if (out->len > 0) {
            return true;
        }
        /* An empty unit between adjacent start codes carries nothing; skip it. */
    }
}
