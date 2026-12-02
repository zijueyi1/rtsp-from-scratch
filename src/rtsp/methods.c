/**
 * @file methods.c
 * @brief The six RTSP method handlers.
 *
 * Handlers are pure with respect to the socket: they fill a result, an optional
 * body and an optional header block, and the caller writes them out. That split
 * is what makes the SDP testable without a client, and it keeps response
 * framing in one place instead of in six.
 */
#include "rtsp/methods.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "rtsp/log.h"
#include "rtsp/random_id.h"
#include "rtsp/sdp.h"

static const char kModule[] = "rtsp";

/** Methods advertised in the OPTIONS response and the Allow header. */
static const char kAllowedMethods[] =
    "OPTIONS, DESCRIBE, SETUP, PLAY, PAUSE, TEARDOWN";

void method_result_init(method_result_t *result)
{
    if (result == NULL) {
        return;
    }
    memset(result, 0, sizeof(*result));
    result->status = 200;
    snprintf(result->reason, sizeof(result->reason), "OK");
}

/** Fill in an error result with a status code and a fixed reason phrase. */
static method_result_t fail(method_result_t *result, int status, const char *reason)
{
    result->status = status;
    snprintf(result->reason, sizeof(result->reason), "%s", reason);
    return *result;
}

/** Append one header line; a short buffer leaves the block untouched. */
static void append_header(char *dst, size_t dst_size, const char *format, ...)
    __attribute__((format(printf, 3, 4)));

static void append_header(char *dst, size_t dst_size, const char *format, ...)
{
    va_list ap;
    int written;
    size_t used = strlen(dst);

    if (used >= dst_size) {
        return;
    }
    va_start(ap, format);
    written = vsnprintf(dst + used, dst_size - used, format, ap);
    va_end(ap);
    if (written < 0 || (size_t)written >= dst_size - used) {
        /* Truncation would emit half a header line; drop the whole addition. */
        dst[used] = '\0';
    }
}

/** OPTIONS: stateless, advertises the implemented set. */
static method_result_t handle_options(const rtsp_request_t *req, method_result_t *result,
                                      char *headers, size_t headers_size)
{
    (void)req;
    append_header(headers, headers_size, "Public: %s\r\n", kAllowedMethods);
    append_header(headers, headers_size, "Allow: %s\r\n", kAllowedMethods);
    return *result;
}

/** DESCRIBE: render the SDP from the captured parameter sets. */
static method_result_t handle_describe(const method_context_t *ctx,
                                       const rtsp_request_t *req, method_result_t *result,
                                       char *body, size_t body_size, size_t *body_len,
                                       char *headers, size_t headers_size)
{
    const char *accept;
    size_t n;

    if (ctx->param_sets == NULL || !ctx->param_sets->complete) {
        LOGW(kModule, "event=describe_no_parameters");
        return fail(result, 500, "No Media Parameters");
    }

    /*
     * When `Accept` is present it has to include application/sdp. A client that
     * asked for something else cannot be satisfied, and handing it an SDP it did
     * not request only hides the mismatch.
     */
    accept = rtsp_request_header(req, "accept");
    if (accept != NULL && strstr(accept, "application/sdp") == NULL) {
        return fail(result, 406, "Not Acceptable");
    }

    n = sdp_build(ctx->param_sets,
                  ctx->server_name != NULL ? ctx->server_name : "rtsp from scratch",
                  ctx->sdp_session_id, ctx->sdp_session_version,
                  body, body_size);
    if (n == 0) {
        LOGE(kModule, "event=sdp_build_failed");
        return fail(result, 500, "SDP Generation Failed");
    }
    *body_len = n;

    append_header(headers, headers_size, "Content-Type: application/sdp\r\n");
    append_header(headers, headers_size, "Content-Base: %s/\r\n", req->uri);

    LOGI(kModule, "event=describe sdp_bytes=%zu size=%ux%u fps=%u",
         n, ctx->param_sets->info.width, ctx->param_sets->info.height,
         ctx->param_sets->info.fps);
    return *result;
}

/** SETUP: negotiate a transport and mint a session id. */
static method_result_t handle_setup(const rtsp_request_t *req, session_t *session,
                                    method_result_t *result,
                                    char *headers, size_t headers_size)
{
    transport_spec_t spec;
    const char *value;

    if (session == NULL) {
        return fail(result, 500, "No Session Slot");
    }
    value = rtsp_request_header(req, "transport");
    if (value == NULL) {
        return fail(result, 400, "Missing Transport");
    }
    if (!transport_parse(value, &spec)) {
        LOGW(kModule, "event=setup_bad_transport value=%s", value);
        return fail(result, 461, "Unsupported Transport");
    }
    if (spec.mode == TRANSPORT_TCP_INTERLEAVED) {
        /*
         * Interleaved media is recognised so the refusal can be precise. This
         * server only sends RTP over UDP, and answering with a UDP transport
         * when TCP was asked for would leave the client waiting on the control
         * socket for `$` framed data that never comes.
         */
        LOGW(kModule, "event=setup_interleaved_refused");
        return fail(result, 461, "Unsupported Transport");
    }
    if (spec.mode == TRANSPORT_UNSUPPORTED || !spec.has_client_ports) {
        return fail(result, 461, "Unsupported Transport");
    }

    /*
     * A repeated SETUP replaces the transport instead of accumulating tracks:
     * there is exactly one video track here, and a stale client port would send
     * every packet to a socket nobody reads.
     */
    session->transport = spec;
    session->state = SESSION_READY;

    if (session->id[0] == '\0') {
        if (session_generate_id(session->id, sizeof(session->id)) == 0) {
            return fail(result, 500, "Session Id Failure");
        }
        /*
         * Sequence number and SSRC belong to the session, not the connection:
         * they must survive a PAUSE and PLAY pair, or the client sees a
         * discontinuity it cannot tell apart from packet loss.
         */
        session->ssrc = random_u32();
        session->seq = (uint16_t)(random_u32() & 0xFFFFu);
        session->rtp_time = 0;
    }
    session->active = true;

    /*
     * No server_port. The parameter exists so a client can address the server's
     * own RTP and RTCP sockets, which it needs only to send RTCP receiver reports
     * back. This server sends no RTCP and opens its sending socket when delivery
     * starts, so there is no stable port pair to name at SETUP time. Emitting
     * "server_port=0-0" would be worse than omitting it: a client reads that as a
     * real port pair and tries to send to port 0. The field is optional in the
     * header grammar and every client tested here accepts its absence.
     */
    append_header(headers, headers_size,
                  "Transport: RTP/AVP;unicast;client_port=%u-%u;ssrc=%08X\r\n",
                  (unsigned)spec.client_rtp_port,
                  (unsigned)spec.client_rtcp_port,
                  (unsigned)session->ssrc);
    append_header(headers, headers_size, "Session: %s\r\n", session->id);

    LOGI(kModule, "event=setup session=%s client_rtp=%u client_rtcp=%u ssrc=%08X",
         session->id, (unsigned)spec.client_rtp_port,
         (unsigned)spec.client_rtcp_port, (unsigned)session->ssrc);
    return *result;
}

/**
 * Check the Session header against the connection's session.
 *
 * RFC 2326 §12.37 makes the header mandatory on PLAY, PAUSE, TEARDOWN and
 * GET_PARAMETER. It is easy to skip because the session is already known from the
 * connection, but skipping it means a client that reuses a stale identifier after
 * a reconnect is silently served someone else's stream rather than told the
 * session is gone. A client may append a timeout parameter, so only the part
 * before the semicolon is compared.
 *
 * @return true when the header is absent or matches
 */
static bool session_header_ok(const rtsp_request_t *req, const session_t *session)
{
    const char *value;
    size_t len;

    value = rtsp_request_header(req, "session");
    if (value == NULL) {
        /*
         * Absent is tolerated rather than rejected: several clients omit it on
         * PAUSE, and refusing them would break a working session over a header
         * the server does not need to identify the right slot.
         */
        return true;
    }
    len = strcspn(value, ";");
    while (len > 0 && (value[len - 1] == ' ' || value[len - 1] == '\t')) {
        len -= 1;
    }
    if (len != strlen(session->id)) {
        return false;
    }
    return memcmp(value, session->id, len) == 0;
}

/** PLAY: start delivery and report the initial sequence and timestamp. */
static method_result_t handle_play(const rtsp_request_t *req, session_t *session,
                                   method_result_t *result,
                                   char *headers, size_t headers_size)
{
    if (session == NULL || !session->active || !session_header_ok(req, session)) {
        LOGW(kModule, "event=play_bad_session uri=%s", req->uri);
        return fail(result, 454, "Session Not Found");
    }

    /*
     * RTP-Info tells the client where the stream begins. Without it a client
     * guesses the starting sequence number, which shows up as a burst of
     * discarded packets or as a stream that never quite locks on.
     */
    append_header(headers, headers_size,
                  "RTP-Info: url=%s/trackID=0;seq=%u;rtptime=%u\r\n",
                  req->uri, (unsigned)session->seq, (unsigned)session->rtp_time);
    append_header(headers, headers_size, "Range: npt=0.000-\r\n");
    append_header(headers, headers_size, "Session: %s\r\n", session->id);

    session->state = SESSION_PLAYING;
    result->start_pump = true;

    LOGI(kModule, "event=play session=%s seq=%u rtptime=%u",
         session->id, (unsigned)session->seq, (unsigned)session->rtp_time);
    return *result;
}

/** PAUSE: stop delivery, keep the session and its counters. */
static method_result_t handle_pause(const rtsp_request_t *req, session_t *session,
                                    method_result_t *result,
                                    char *headers, size_t headers_size)
{
    if (session == NULL || !session->active || !session_header_ok(req, session)) {
        return fail(result, 454, "Session Not Found");
    }
    session->state = SESSION_PAUSED;
    result->stop_pump = true;

    append_header(headers, headers_size, "Session: %s\r\n", session->id);
    LOGI(kModule, "event=pause session=%s", session->id);
    return *result;
}

/** TEARDOWN: free the session and close the connection. */
static method_result_t handle_teardown(const rtsp_request_t *req, session_t *session,
                                       method_result_t *result,
                                       char *headers, size_t headers_size)
{
    if (session != NULL && session->active && !session_header_ok(req, session)) {
        return fail(result, 454, "Session Not Found");
    }
    if (session != NULL && session->active) {
        LOGI(kModule, "event=teardown session=%s", session->id);
        session_reset(session);
    }
    result->stop_pump = true;
    result->close_connection = true;
    append_header(headers, headers_size, "Connection: close\r\n");
    return *result;
}

method_result_t method_dispatch(const method_context_t *ctx,
                                const rtsp_request_t *req, session_t *session,
                                char *body, size_t body_size, size_t *body_len,
                                char *headers, size_t headers_size)
{
    method_result_t result;

    method_result_init(&result);
    if (ctx == NULL || req == NULL || headers == NULL || body_len == NULL) {
        return fail(&result, 500, "Internal Error");
    }
    headers[0] = '\0';
    *body_len = 0;

    if (strcmp(req->method, "OPTIONS") == 0) {
        return handle_options(req, &result, headers, headers_size);
    }
    if (strcmp(req->method, "DESCRIBE") == 0) {
        return handle_describe(ctx, req, &result, body, body_size, body_len,
                               headers, headers_size);
    }
    if (strcmp(req->method, "SETUP") == 0) {
        return handle_setup(req, session, &result, headers, headers_size);
    }
    if (strcmp(req->method, "PLAY") == 0) {
        return handle_play(req, session, &result, headers, headers_size);
    }
    if (strcmp(req->method, "PAUSE") == 0) {
        return handle_pause(req, session, &result, headers, headers_size);
    }
    if (strcmp(req->method, "TEARDOWN") == 0) {
        return handle_teardown(req, session, &result, headers, headers_size);
    }

    LOGW(kModule, "event=unknown_method method=%s", req->method);
    return fail(&result, 405, "Method Not Allowed");
}
