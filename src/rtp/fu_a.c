/**
 * @file fu_a.c
 * @brief H.264 FU-A fragmentation.
 */
#include "rtp/fu_a.h"

#include <string.h>

#include "rtp/packet.h"

/** Write the header for one packet and emit payload after it. */
static bool emit_packet(uint16_t seq, uint32_t timestamp, uint32_t ssrc,
                        bool marker, const uint8_t *payload, size_t payload_len,
                        uint8_t *packet, size_t packet_size,
                        fu_a_emit_fn emit, void *ctx)
{
    rtp_header_fields_t fields;
    size_t total;

    total = RTP_HEADER_SIZE + payload_len;
    if (total > packet_size) {
        return false;
    }

    fields.payload_type = RTP_PAYLOAD_TYPE_H264;
    fields.marker = marker;
    fields.sequence = seq;
    fields.timestamp = timestamp;
    fields.ssrc = ssrc;
    (void)rtp_header_write(packet, &fields);

    memcpy(packet + RTP_HEADER_SIZE, payload, payload_len);
    return emit(ctx, packet, total);
}

size_t fu_a_send_nal(const nal_unit_t *nal, bool last_of_au,
                     uint16_t *seq, uint32_t timestamp, uint32_t ssrc,
                     uint8_t *packet, size_t packet_size,
                     fu_a_emit_fn emit, void *emit_ctx)
{
    uint8_t payload[RTP_PAYLOAD_MAX + FU_A_OVERHEAD];
    size_t emitted = 0;
    unsigned nal_type;
    unsigned nri;
    unsigned forbidden;

    if (nal == NULL || nal->data == NULL || nal->len < 1 || seq == NULL ||
        packet == NULL || emit == NULL) {
        return 0;
    }

    nal_type = nal_type_of(nal->data[0]);
    nri = nal_ref_idc_of(nal->data[0]);
    forbidden = (unsigned)((nal->data[0] >> 7) & 0x01u);

    /*
     * A NAL that fits in one packet goes out whole, payload starting with its own
     * header byte. No FU header is added: a single NAL unit packet is a distinct
     * shape in RFC 6184 and a receiver that sees a type 28 byte here would treat
     * it as the start of a fragment run that never continues.
     */
    if (nal->len <= RTP_PAYLOAD_MAX) {
        bool marker = fu_a_marker_for(true, last_of_au);

        if (!emit_packet(*seq, timestamp, ssrc, marker,
                         nal->data, nal->len, packet, packet_size,
                         emit, emit_ctx)) {
            return 0;
        }
        *seq = (uint16_t)(*seq + 1);
        return 1;
    }

    /*
     * Fragmented. The first fragment carries the original header's first byte
     * worth of information in the indicator, then S=1 and the real type in the
     * FU header; each subsequent fragment repeats the indicator and clears S.
     */
    {
        size_t offset = 1; /* byte 0 of the NAL is folded into the two FU bytes */
        bool first = true;

        while (offset < nal->len) {
            size_t remaining = nal->len - offset;
            size_t chunk = remaining < RTP_PAYLOAD_MAX ? remaining : RTP_PAYLOAD_MAX;
            bool last = (offset + chunk) >= nal->len;
            uint8_t fu_header;

            payload[0] = (uint8_t)((forbidden << 7) | (nri << 5) | FU_A_TYPE);

            fu_header = (uint8_t)(nal_type & 0x1Fu);
            if (first) {
                fu_header |= 0x80u; /* S */
            }
            if (last) {
                fu_header |= 0x40u; /* E */
            }
            payload[1] = fu_header;

            memcpy(payload + FU_A_OVERHEAD, nal->data + offset, chunk);

            /*
             * The marker goes on the last fragment of the last NAL of the access
             * unit. Putting it on the last fragment of every NAL would make a
             * conforming client hand each slice to the decoder as its own frame;
             * omitting it entirely makes some clients wait for a frame that never
             * completes.
             */
            if (!emit_packet(*seq, timestamp, ssrc,
                             fu_a_marker_for(last, last_of_au),
                             payload, FU_A_OVERHEAD + chunk,
                             packet, packet_size, emit, emit_ctx)) {
                return emitted;
            }
            *seq = (uint16_t)(*seq + 1);
            emitted += 1;
            offset += chunk;
            first = false;
        }
    }

    return emitted;
}
