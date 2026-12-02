/**
 * @file session.c
 * @brief Session identifiers and slot lifecycle.
 */
#include "rtsp/session.h"

#include <stdio.h>
#include <string.h>

#include "rtsp/random_id.h"

void session_reset(session_t *session)
{
    if (session == NULL) {
        return;
    }
    memset(session, 0, sizeof(*session));
    session->state = SESSION_READY;
}

size_t session_generate_id(char *dst, size_t dst_size)
{
    /*
     * Eight bytes render as sixteen hex characters plus a terminator, which is
     * exactly SESSION_ID_MAX. The buffer is sized from the same constant so the
     * two cannot drift apart.
     */
    char raw[SESSION_ID_MAX];
    int written;

    if (dst == NULL || dst_size < SESSION_ID_MAX) {
        return 0;
    }
    if (!random_id_hex(raw, sizeof(raw), (SESSION_ID_MAX - 1) / 2)) {
        return 0;
    }
    written = snprintf(dst, dst_size, "%s", raw);
    if (written < 0) {
        return 0;
    }
    return (size_t)written;
}
