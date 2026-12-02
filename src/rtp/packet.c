/**
 * @file packet.c
 * @brief RTP header serialisation.
 */
#include "rtp/packet.h"

#include <string.h>

_Static_assert(RTP_HEADER_SIZE == 12,
               "RFC 3550 fixed RTP header must be 12 bytes");
_Static_assert(RTP_VERSION == 2,
               "RFC 3550 RTP version must be 2");

size_t rtp_header_write(uint8_t *dst, const rtp_header_fields_t *fields)
{
    if (dst == NULL || fields == NULL) {
        return 0;
    }

    /*
     * Byte 0: version (2 bits), padding (1), extension (1), CSRC count (4).
     * This server sends neither padding nor an extension and has no CSRC list,
     * so the low nibble is zero.
     */
    dst[0] = (uint8_t)((RTP_VERSION << 6) & 0xC0u);
    /* Byte 1: marker (1 bit), payload type (7 bits). */
    dst[1] = (uint8_t)((fields->marker ? 0x80u : 0x00u) |
                       (uint32_t)(fields->payload_type & 0x7Fu));
    /* Bytes 2-3: sequence number, network order. */
    dst[2] = (uint8_t)(fields->sequence >> 8);
    dst[3] = (uint8_t)(fields->sequence & 0xFFu);
    /* Bytes 4-7: timestamp, network order. */
    dst[4] = (uint8_t)(fields->timestamp >> 24);
    dst[5] = (uint8_t)((fields->timestamp >> 16) & 0xFFu);
    dst[6] = (uint8_t)((fields->timestamp >> 8) & 0xFFu);
    dst[7] = (uint8_t)(fields->timestamp & 0xFFu);
    /* Bytes 8-11: synchronisation source, network order. */
    dst[8] = (uint8_t)(fields->ssrc >> 24);
    dst[9] = (uint8_t)((fields->ssrc >> 16) & 0xFFu);
    dst[10] = (uint8_t)((fields->ssrc >> 8) & 0xFFu);
    dst[11] = (uint8_t)(fields->ssrc & 0xFFu);

    return RTP_HEADER_SIZE;
}
