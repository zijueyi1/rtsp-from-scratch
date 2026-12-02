#ifndef RTP_PACKET_H
#define RTP_PACKET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * @file packet.h
 * @brief The RTP fixed header and H.264 payload descriptors.
 *
 * The header is defined by RFC 3550 as twelve bytes, big endian. It is written
 * out byte by byte rather than through a packed struct, because a packed struct
 * makes the layout depend on the compiler's alignment decisions and on the host's
 * endianness, and this packet goes on the wire.
 */

/** RTP version, always 2. */
#define RTP_VERSION 2
/** Header size in bytes, with no contributing source list and no extension. */
#define RTP_HEADER_SIZE 12
/** Clock rate for video, in ticks per second. */
#define RTP_CLOCK_RATE 90000
/** Payload type for H.264, matching the SDP rtpmap. */
#define RTP_PAYLOAD_TYPE_H264 96

/**
 * Payload capacity of one packet.
 *
 * Derivation, from a 1500 byte path MTU:
 *   1500 - 20 (IPv4 header) - 8 (UDP header) - 12 (RTP header) = 1460
 * Then subtract the FU-A overhead of two bytes and leave a margin for the
 * encapsulations that shrink the usable MTU without the endpoints knowing:
 * PPPoE costs 8 bytes, a VLAN tag 4, and a tunnel can cost 20 or more. 1400
 * leaves 58 bytes of margin, which covers all three at once and matches what
 * deployed senders use, keeping captures comparable.
 */
#define RTP_PAYLOAD_MAX 1400

/** The parts of the header that vary per packet. */
typedef struct {
    uint8_t payload_type;
    bool marker;
    uint16_t sequence;
    uint32_t timestamp;
    uint32_t ssrc;
} rtp_header_fields_t;

/**
 * Write the twelve byte header into @p dst.
 *
 * @param dst     destination, at least RTP_HEADER_SIZE bytes
 * @param fields  values to encode
 * @return bytes written, always RTP_HEADER_SIZE
 */
size_t rtp_header_write(uint8_t *dst, const rtp_header_fields_t *fields);

#endif /* RTP_PACKET_H */
