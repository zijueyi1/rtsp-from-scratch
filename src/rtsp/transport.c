/**
 * @file transport.c
 * @brief Parsing of the RTSP Transport header.
 */
#include "rtsp/transport.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

/** Compare a bounded token against a lower case literal, case insensitively. */
static bool token_is(const char *tok, size_t len, const char *literal)
{
    size_t i;

    if (strlen(literal) != len) {
        return false;
    }
    for (i = 0; i < len; ++i) {
        if ((char)tolower((unsigned char)tok[i]) != literal[i]) {
            return false;
        }
    }
    return true;
}

/** Match a `key=` prefix; returns the value start or NULL. */
static const char *value_after(const char *tok, size_t len, const char *key)
{
    size_t key_len = strlen(key);

    if (len <= key_len || strncmp(tok, key, key_len) != 0) {
        return NULL;
    }
    return tok + key_len;
}

bool transport_parse(const char *value, transport_spec_t *out)
{
    const char *cursor;
    bool profile_seen = false;

    if (out == NULL) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->client_rtcp_port = 1;
    out->mode = TRANSPORT_UNSUPPORTED;

    if (value == NULL) {
        return false;
    }
    cursor = value;

    while (*cursor != '\0') {
        const char *end = strchr(cursor, ';');
        size_t len = end != NULL ? (size_t)(end - cursor) : strlen(cursor);
        const char *val;

        /* Tolerate spaces around the separators, which clients vary on. */
        while (len > 0 && (*cursor == ' ' || *cursor == '\t')) {
            ++cursor;
            --len;
        }
        while (len > 0 && (cursor[len - 1] == ' ' || cursor[len - 1] == '\t' ||
                           cursor[len - 1] == '\r' || cursor[len - 1] == '\n')) {
            --len;
        }

        if (len == 0) {
            cursor = end != NULL ? end + 1 : cursor + strlen(cursor);
            continue;
        }

        /*
         * Three spellings are in use. RFC 2326 defines "RTP/AVP" and the
         * "RTP/AVP/UDP" form, while ffmpeg and VLC both send "RTP/AVP/UDP" for
         * plain UDP; some clients omit the transport suffix entirely. All three
         * mean the same thing here, so all three are accepted.
         */
        if (!profile_seen && (token_is(cursor, len, "rtp/avp") ||
                              token_is(cursor, len, "rtp/avp/udp"))) {
            out->mode = TRANSPORT_UDP;
            profile_seen = true;
        } else if (!profile_seen && token_is(cursor, len, "rtp/avp/tcp")) {
            /*
             * Interleaved media shares the TCP control connection, framed with
             * a `$` marker. Recognised so the answer can be a precise 461
             * rather than a transport the client did not ask for.
             */
            out->mode = TRANSPORT_TCP_INTERLEAVED;
            profile_seen = true;
        } else if (token_is(cursor, len, "unicast")) {
            out->unicast = true;
        } else if (token_is(cursor, len, "multicast")) {
            out->multicast = true;
        } else if ((val = value_after(cursor, len, "client_port=")) != NULL) {
            size_t vlen = len - strlen("client_port=");
            char numbuf[32];

            if (vlen > 0 && vlen < sizeof(numbuf) &&
                isdigit((unsigned char)val[0])) {
                unsigned rtp_port = 0;
                unsigned rtcp_port = 0;
                char extra = '\0';
                int fields;

                memcpy(numbuf, val, vlen);
                numbuf[vlen] = '\0';
                fields = sscanf(numbuf, "%u-%u%c", &rtp_port, &rtcp_port, &extra);
                if (fields == 2 &&
                    rtp_port >= 1 && rtp_port <= 65535 &&
                    rtcp_port >= 1 && rtcp_port <= 65535) {
                    out->client_rtp_port = (uint16_t)rtp_port;
                    out->client_rtcp_port = (uint16_t)rtcp_port;
                    out->has_client_ports = true;
                } else {
                    fields = sscanf(numbuf, "%u%c", &rtp_port, &extra);
                    if (fields == 1 && rtp_port >= 1 && rtp_port <= 65535) {
                        out->client_rtp_port = (uint16_t)rtp_port;
                        /*
                         * A single port means "and the next one for RTCP", which
                         * is the convention every client follows when it omits
                         * the pair.
                         */
                        out->client_rtcp_port = rtp_port < 65535
                                                    ? (uint16_t)(rtp_port + 1u)
                                                    : 65535u;
                        out->has_client_ports = true;
                    }
                }
            }
        } else if ((val = value_after(cursor, len, "interleaved=")) != NULL) {
            unsigned rtp_ch = 0;
            unsigned rtcp_ch = 0;

            if (sscanf(val, "%u-%u", &rtp_ch, &rtcp_ch) == 2 &&
                rtp_ch <= 255 && rtcp_ch <= 255) {
                out->rtp_channel = (uint8_t)rtp_ch;
                out->rtcp_channel = (uint8_t)rtcp_ch;
                out->has_interleaved = true;
            }
        }

        cursor = end != NULL ? end + 1 : cursor + strlen(cursor);
    }

    return profile_seen;
}
