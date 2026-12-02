#ifndef RTP_PUMP_H
#define RTP_PUMP_H

#include <stdbool.h>
#include <stdint.h>

#include "media/source.h"
#include "rtp/packet.h"

/**
 * @file pump.h
 * @brief The thread that turns access units into RTP datagrams.
 *
 * One pump per playing session. It owns the UDP socket aimed at the client, the
 * sequence number and the RTP clock, and it stops when the session pauses or
 * closes.
 *
 * Pacing uses a condition variable plus a computed deadline rather than a fixed
 * sleep: with a sleep loop the frame interval is only correct if the sleep length
 * happens to equal the frame period, and any work done between sleeps is added to
 * it, so the stream slowly falls behind real time. Absolute deadlines do not
 * accumulate that error.
 */

/** Opaque pump handle. */
typedef struct rtp_pump rtp_pump_t;

/** Configuration for one pump. */
typedef struct {
    media_source_t *source;
    const char *peer_ip;      /**< dotted quad of the client */
    uint16_t peer_rtp_port;   /**< client RTP port from the SETUP */
    uint32_t ssrc;
    uint16_t start_sequence;
    uint32_t start_timestamp;
    unsigned fps;             /**< 0 means take it from the source */
} rtp_pump_config_t;

/**
 * Create a pump and its UDP socket.
 *
 * @return a handle, or NULL with the reason logged
 */
rtp_pump_t *rtp_pump_new(const rtp_pump_config_t *cfg);

/**
 * Start delivering on a background thread.
 *
 * Idempotent while already running.
 */
bool rtp_pump_start(rtp_pump_t *pump);

/** Pause delivery, keeping the socket and counters for a later start. */
void rtp_pump_pause(rtp_pump_t *pump);

/**
 * True while the pump thread is actively delivering frames.
 *
 * Safe to call concurrently from the RTSP connection thread.
 */
bool rtp_pump_is_running(rtp_pump_t *pump);

/**
 * Total packets sent since creation.
 *
 * Reads an atomic counter, so it is safe to call while the pump runs.
 */
uint64_t rtp_pump_packets_sent(rtp_pump_t *pump);

/**
 * Snapshot the current sequence number and RTP timestamp under the pump lock.
 */
void rtp_pump_position(rtp_pump_t *pump, uint16_t *seq, uint32_t *timestamp);

/** Current sequence number, for the RTP-Info of a resumed PLAY. */
uint16_t rtp_pump_sequence(rtp_pump_t *pump);

/** Current RTP timestamp. */
uint32_t rtp_pump_timestamp(rtp_pump_t *pump);

/** Stop, join the thread and close the socket. NULL is accepted. */
void rtp_pump_free(rtp_pump_t *pump);

#endif /* RTP_PUMP_H */
