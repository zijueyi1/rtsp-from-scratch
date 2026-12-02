#ifndef RTSP_METHODS_H
#define RTSP_METHODS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "media/param_sets.h"
#include "rtsp/request.h"
#include "rtsp/session.h"

/**
 * @file methods.h
 * @brief Handlers for the six RTSP methods this server implements.
 *
 * A handler turns a parsed request plus the current session into a response and
 * tells the caller whether the session changed. It never touches a socket, so
 * the SDP path can be driven from a test with no network and no client.
 */

/** What the caller must do after a handler returns. */
typedef struct {
    int status;            /**< RTSP status code, 200 on success */
    char reason[32];
    bool close_connection; /**< set by TEARDOWN and by unparseable requests */
    bool start_pump;       /**< set by PLAY */
    bool stop_pump;        /**< set by PAUSE */
} method_result_t;

/**
 * Everything a handler needs that is not the request or the session.
 *
 * Passed explicitly instead of held in a file scope variable so two servers in
 * one process cannot describe each other's stream.
 */
typedef struct {
    const param_sets_t *param_sets; /**< captured at startup, must be complete */
    const char *server_name;        /**< for the `s=` field and the Server header */
    uint64_t sdp_session_id;        /**< `o=` session identifier, one per instance */
    uint64_t sdp_session_version;   /**< `o=` version, the process start time */
} method_context_t;

/** Reset a result to the success default. */
void method_result_init(method_result_t *result);

/**
 * Dispatch one parsed request.
 *
 * @param ctx       immutable server wide context
 * @param req       the request
 * @param session   this connection's session slot, may be inactive before SETUP
 * @param body      buffer for a response body; receives the SDP for DESCRIBE
 * @param body_size capacity of @p body
 * @param body_len  set to the number of bytes written into @p body
 * @param headers   receives extra response headers, each "Name: value\r\n"
 * @param headers_size capacity of @p headers
 * @return a result describing the status and the session side effects
 */
method_result_t method_dispatch(const method_context_t *ctx,
                                const rtsp_request_t *req, session_t *session,
                                char *body, size_t body_size, size_t *body_len,
                                char *headers, size_t headers_size);

#endif /* RTSP_METHODS_H */
