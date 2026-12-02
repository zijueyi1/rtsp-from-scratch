#ifndef RTSP_SDP_H
#define RTSP_SDP_H

#include <stddef.h>
#include <stdint.h>

#include "media/param_sets.h"

/**
 * @file sdp.h
 * @brief Session description for the single H.264 video track.
 */

/** Recommendation for the buffer size needed by sdp_build. */
#define SDP_RECOMMENDED_SIZE 2048

/**
 * Render the session description.
 *
 * @param ps        parameter sets captured from the stream; must be complete
 * @param session_name  value for the `s=` field, must not be NULL
 * @param sess_id   value for the `o=` session identifier field
 * @param sess_version  value for the `o=` version field, normally the start time
 * @param dst       destination buffer
 * @param dst_size  capacity of @p dst
 * @return characters written excluding the terminator, or 0 on failure
 */
size_t sdp_build(const param_sets_t *ps, const char *session_name,
                 uint64_t sess_id, uint64_t sess_version,
                 char *dst, size_t dst_size);

#endif /* RTSP_SDP_H */
