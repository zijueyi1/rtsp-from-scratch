#ifndef RTSP_TRANSPORT_H
#define RTSP_TRANSPORT_H

#include <stdbool.h>
#include <stdint.h>

/**
 * @file transport.h
 * @brief Parsing the RTSP `Transport` header.
 *
 * The header is a semicolon separated list of the form
 *
 *     RTP/AVP;unicast;client_port=54320-54321
 *
 * The only field this server acts on is `client_port`, but the transport profile
 * token has to be inspected first: `RTP/AVP/TCP` asks for media interleaved on
 * the control connection, which is a different code path entirely and is refused
 * rather than silently answered with a UDP transport.
 */

/** Which transport the client asked for. */
typedef enum {
    TRANSPORT_UDP = 0,
    TRANSPORT_TCP_INTERLEAVED,
    TRANSPORT_UNSUPPORTED
} transport_mode_t;

/** Fields recovered from the header. */
typedef struct {
    transport_mode_t mode;
    bool unicast;
    bool multicast;
    uint16_t client_rtp_port;
    uint16_t client_rtcp_port;
    uint8_t rtp_channel;
    uint8_t rtcp_channel;
    bool has_client_ports;
    bool has_interleaved;
} transport_spec_t;

/**
 * Parse a `Transport` header value.
 *
 * @param value   the header value, exactly as received
 * @param out     destination, always fully initialised
 * @return true when the value was understood well enough to answer; a value that
 *         names no known profile leaves @c mode at TRANSPORT_UNSUPPORTED
 */
bool transport_parse(const char *value, transport_spec_t *out);

#endif /* RTSP_TRANSPORT_H */
