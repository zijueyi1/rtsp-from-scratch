#ifndef RTSP_SESSION_H
#define RTSP_SESSION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "rtsp/transport.h"

/**
 * @file session.h
 * @brief Per client playback state.
 *
 * One session exists per SETUP that named a transport. It holds the negotiated
 * peer address, the sequence number and timestamp the RTP pump will continue
 * from, and the play/pause state. The table lives on the server instance, so it
 * is never shared across instances.
 */

/** Longest session identifier, terminator included. */
#define SESSION_ID_MAX 17

/** Where the session is in its lifecycle. */
typedef enum {
    SESSION_READY = 0,  /**< transport negotiated, not yet playing */
    SESSION_PLAYING,
    SESSION_PAUSED
} session_state_t;

/** One track. This server has exactly one, but the field keeps the shape honest. */
typedef struct {
    bool active;
    char id[SESSION_ID_MAX];
    session_state_t state;
    transport_spec_t transport;
    uint16_t server_rtp_port;
    uint16_t server_rtcp_port;
    uint16_t seq;
    uint32_t rtp_time;
    uint32_t ssrc;
} session_t;

/**
 * Generate a session id.
 *
 * The value is opaque to the client; it only has to be unlikely to collide with
 * another live session on this server.
 *
 * @param dst       destination, at least SESSION_ID_MAX bytes
 * @param dst_size  capacity
 * @return characters written, or 0 on failure
 */
size_t session_generate_id(char *dst, size_t dst_size);

/** Reset a slot to the empty state. */
void session_reset(session_t *session);

#endif /* RTSP_SESSION_H */
