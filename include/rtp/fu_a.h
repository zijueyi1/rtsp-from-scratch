#ifndef RTP_FU_A_H
#define RTP_FU_A_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "media/annexb.h"

/**
 * @file fu_a.h
 * @brief H.264 FU-A fragmentation, RFC 6184 §5.8.
 *
 * A NAL unit larger than the payload budget is split into fragments. Each
 * fragment is a two byte header and a chunk of payload:
 *
 *     FU indicator: | F | NRI | Type=28 |
 *     FU header:    | S | E | R | Type  |
 *
 * The indicator keeps the F and NRI bits of the original NAL header and replaces
 * the type with the reserved value 28. The header carries the original type in
 * its low five bits plus the two flags that delimit the fragment run: S on the
 * first fragment, E on the last.
 *
 * Two properties this module gets right that a naive splitter does not:
 *
 * 1. The NRI bits come from the real NAL header. Carrying zero means "this
 *    fragment has no reference significance", which makes a decoder free to drop
 *    an entire keyframe's fragments.
 * 2. The marker bit is a property of the access unit, not of the NAL. It goes on
 *    the last packet of the last NAL of a frame, and the caller has to say which
 *    NAL that is; guessing from NAL type alone gets keyframes wrong, because a
 *    keyframe is normally several NAL units.
 */

/** Two bytes of FU-A overhead on every fragment. */
#define FU_A_OVERHEAD 2

/** Value of the FU indicator type field. */
#define FU_A_TYPE 28

/**
 * Emit one NAL unit as one or more RTP payloads.
 *
 * @param nal         the NAL unit, header byte included
 * @param last_of_au  true when this NAL is the last of its access unit
 * @param seq         sequence number, advanced once per packet emitted
 * @param timestamp   RTP timestamp shared by every packet of the access unit
 * @param ssrc        synchronisation source
 * @param packet      output buffer, needs RTP_PAYLOAD_MAX + 14 bytes
 * @param packet_size capacity of @p packet
 * @param out_len     set to the packet size for each emitted packet
 * @param emit        called once per packet; return false to stop the run
 * @param emit_ctx    opaque pointer handed back to @p emit
 * @return the number of packets emitted, or 0 on failure
 */
typedef bool (*fu_a_emit_fn)(void *emit_ctx, const uint8_t *packet, size_t len);

size_t fu_a_send_nal(const nal_unit_t *nal, bool last_of_au,
                     uint16_t *seq, uint32_t timestamp, uint32_t ssrc,
                     uint8_t *packet, size_t packet_size,
                     fu_a_emit_fn emit, void *emit_ctx);

/**
 * Decide the marker bit for one packet.
 *
 * Exposed so the rule can be tested directly: the marker belongs to the last
 * packet of the last NAL of an access unit, and to nothing else.
 */
static inline bool fu_a_marker_for(bool is_last_fragment, bool last_of_au)
{
    return is_last_fragment && last_of_au;
}

/**
 * RTP timestamp step for a frame rate.
 *
 * The clock is fixed at 90 kHz, so one frame period is 90000 divided by the
 * frame rate. Computed rather than written as a constant, and rounded to nearest
 * so a rate that does not divide evenly does not accumulate drift.
 */
static inline uint32_t rtp_timestamp_step(unsigned fps)
{
    if (fps == 0) {
        return 0;
    }
    return (uint32_t)((90000u + fps / 2u) / fps);
}

#endif /* RTP_FU_A_H */
