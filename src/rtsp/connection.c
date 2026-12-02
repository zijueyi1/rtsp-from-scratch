/**
 * @file connection.c
 * @brief Serving one accepted RTSP control connection.
 *
 * Kept apart from the listener so neither file carries the whole stack. This file
 * owns the per connection request loop, the response writer and the RTP pump
 * lifecycle; server.c owns the listening socket and shutdown.
 */
#include "server_internal.h"

#include <errno.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "rtp/pump.h"
#include "rtsp/log.h"
#include "rtsp/methods.h"
#include "rtsp/request.h"
#include "rtsp/session.h"

static const char kModule[] = "rtsp";

/** Monotonic clock in milliseconds for connection idle tracking. */
static int64_t monotonic_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

/** Stop and release the connection's pump and cloned media source. */
static void conn_release_pump(rtsp_conn_t *conn)
{
    if (conn->pump != NULL) {
        LOGI(kModule, "event=pump_stats peer=%s packets=%llu",
             conn->peer, (unsigned long long)rtp_pump_packets_sent(conn->pump));
        rtp_pump_free(conn->pump);
        conn->pump = NULL;
    }
    if (conn->source != NULL) {
        conn->source->close(conn->source);
        conn->source = NULL;
    }
}

/** Send a fixed status response and account for partial writes. */
static void send_simple_response(int fd, const char *cseq, int code, const char *reason,
                                 const char *extra_headers)
{
    char buf[512];
    int n;

    n = snprintf(buf, sizeof(buf),
                 "RTSP/1.0 %d %s\r\nCSeq: %s\r\n%s\r\n",
                 code, reason, cseq, extra_headers != NULL ? extra_headers : "");
    if (n > 0) {
        (void)send(fd, buf, (size_t)n, 0);
    }
}

/** Write all bytes, retrying short writes and giving up on a hard error. */
static bool send_all(int fd, const char *buf, size_t len)
{
    size_t sent = 0;

    while (sent < len) {
        ssize_t n = send(fd, buf + sent, len - sent, 0);

        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        return false;
    }
    return true;
}

/**
 * Dispatch one complete request and write the response.
 *
 * Response assembly lives here and nowhere else: the handler supplies the status,
 * a header block and an optional body, and this function adds the pieces every
 * response has - status line, CSeq, Server, Date, Content-Length. Six handlers
 * each assembling their own response is how a server ends up with five of them
 * omitting Content-Length on the one path that matters.
 *
 * @return false when the connection should be closed
 */
static bool dispatch(rtsp_server_t *srv, rtsp_conn_t *conn, const rtsp_request_t *req)
{
    char body[8192];
    size_t body_len = 0;
    char headers[2048];
    method_result_t result;
    char head[4096];
    char date[64];
    time_t now;
    struct tm tm_utc;
    int head_len;
    session_state_t prev_state = conn->session.state;

    LOGD(kModule, "event=request method=%s uri=%s cseq=%s",
         req->method, req->uri, req->cseq);

    /*
     * Before a PLAY is answered, bring the session's counters up to date from the
     * pump. The pump advances sequence and timestamp on its own thread, so the
     * values copied in at SETUP describe the first packet ever sent, not the next
     * one. Reporting them on a resumed PLAY tells the client to expect a packet
     * number that has already gone, and it responds by discarding everything until
     * the numbers happen to catch up.
     */
    if (conn->pump != NULL && strcmp(req->method, "PLAY") == 0) {
        rtp_pump_position(conn->pump, &conn->session.seq, &conn->session.rtp_time);
    }

    result = method_dispatch(&srv->methods, req, &conn->session,
                             body, sizeof(body), &body_len,
                             headers, sizeof(headers));

    /*
     * A re-SETUP replaces the negotiated transport. Tear down any existing pump
     * so the following PLAY constructs a fresh pump bound to the new client port.
     */
    if (strcmp(req->method, "SETUP") == 0 && result.status == 200 && conn->pump != NULL) {
        rtp_pump_pause(conn->pump);
        rtp_pump_position(conn->pump, &conn->session.seq, &conn->session.rtp_time);
        conn_release_pump(conn);
    }

    /*
     * Prepare and start the pump before sending the PLAY reply so creation or
     * thread startup failures are reported as 500 rather than a false 200 OK.
     */
    if (result.start_pump && srv->source != NULL) {
        bool ok = true;

        if (conn->pump == NULL) {
            media_source_t *pump_source = srv->source;
            rtp_pump_config_t cfg;

            if (srv->source->clone != NULL) {
                conn->source = srv->source->clone(srv->source);
                if (conn->source == NULL) {
                    LOGE(kModule, "event=source_clone_failed peer=%s", conn->peer);
                    ok = false;
                } else {
                    pump_source = conn->source;
                }
            }
            if (ok && !pump_source->rewind(pump_source)) {
                LOGE(kModule, "event=source_rewind_failed peer=%s", conn->peer);
                ok = false;
            }
            if (ok) {
                memset(&cfg, 0, sizeof(cfg));
                cfg.source = pump_source;
                cfg.peer_ip = conn->peer_ip;
                cfg.peer_rtp_port = conn->session.transport.client_rtp_port;
                cfg.ssrc = conn->session.ssrc;
                cfg.start_sequence = conn->session.seq;
                cfg.start_timestamp = conn->session.rtp_time;
                cfg.fps = pump_source->fps;

                conn->pump = rtp_pump_new(&cfg);
                if (conn->pump == NULL) {
                    LOGE(kModule, "event=pump_create_failed peer=%s", conn->peer);
                    ok = false;
                }
            }
            if (!ok) {
                conn_release_pump(conn);
            }
        }
        if (ok && !rtp_pump_start(conn->pump)) {
            LOGE(kModule, "event=pump_start_failed peer=%s", conn->peer);
            ok = false;
        }
        if (!ok) {
            conn->session.state = prev_state;
            result.status = 500;
            snprintf(result.reason, sizeof(result.reason), "Internal Server Error");
            headers[0] = '\0';
            body_len = 0;
            result.start_pump = false;
        }
    } else if (result.stop_pump && conn->pump != NULL) {
        rtp_pump_pause(conn->pump);
    }

    now = time(NULL);
    gmtime_r(&now, &tm_utc);
    strftime(date, sizeof(date), "%a, %d %b %Y %H:%M:%S GMT", &tm_utc);

    /*
     * Content-Length is emitted whenever there is a body. A DESCRIBE response
     * without it is legal, but clients commonly truncate the SDP, which is a
     * failure that looks like a bad description rather than a bad response.
     */
    if (body_len > 0) {
        head_len = snprintf(head, sizeof(head),
                            "RTSP/1.0 %d %s\r\n"
                            "CSeq: %s\r\n"
                            "Server: %s\r\n"
                            "Date: %s\r\n"
                            "%s"
                            "Content-Length: %zu\r\n"
                            "\r\n",
                            result.status, result.reason, req->cseq, srv->realm,
                            date, headers, body_len);
    } else {
        head_len = snprintf(head, sizeof(head),
                            "RTSP/1.0 %d %s\r\n"
                            "CSeq: %s\r\n"
                            "Server: %s\r\n"
                            "Date: %s\r\n"
                            "%s"
                            "\r\n",
                            result.status, result.reason, req->cseq, srv->realm,
                            date, headers);
    }
    if (head_len < 0 || (size_t)head_len >= sizeof(head)) {
        LOGE(kModule, "event=response_too_large method=%s", req->method);
        return false;
    }

    if (!send_all(conn->fd, head, (size_t)head_len)) {
        LOGW(kModule, "event=send_failed peer=%s", conn->peer);
        return false;
    }
    if (body_len > 0 && !send_all(conn->fd, body, body_len)) {
        LOGW(kModule, "event=send_body_failed peer=%s", conn->peer);
        return false;
    }

    LOGI(kModule, "event=response method=%s cseq=%s status=%d body=%zu",
         req->method, req->cseq, result.status, body_len);

    return !result.close_connection;
}

/** Serve one accepted socket until it closes or the server stops. */
void *rtsp_connection_serve(void *arg)
{
    rtsp_conn_t *conn = (rtsp_conn_t *)arg;
    rtsp_server_t *srv = conn->server;
    int64_t idle_since_ms = monotonic_ms();

    {
        int one = 1;

        (void)setsockopt(conn->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
        (void)setsockopt(conn->fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    }

    LOGI(kModule, "event=conn_open peer=%s", conn->peer);

    while (!rtsp_server_is_stopping(srv)) {
        struct pollfd pfd;
        int prc;
        ssize_t n;
        size_t consumed = 0;
        rtsp_parse_status_t status;

        if (conn->used == sizeof(conn->buffer)) {
            LOGW(kModule, "event=request_too_large peer=%s", conn->peer);
            send_simple_response(conn->fd, "", 413, "Request Entity Too Large", "");
            break;
        }

        pfd.fd = conn->fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        prc = poll(&pfd, 1, 200);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            LOGW(kModule, "event=poll_failed peer=%s errno=%d", conn->peer, errno);
            break;
        }
        if (rtsp_server_is_stopping(srv)) {
            break;
        }
        if (prc == 0) {
            if (conn->pump != NULL && rtp_pump_is_running(conn->pump)) {
                idle_since_ms = monotonic_ms();
            } else if (monotonic_ms() - idle_since_ms >=
                       (int64_t)RTSP_IDLE_TIMEOUT_S * 1000LL) {
                LOGI(kModule, "event=conn_idle_timeout peer=%s seconds=%d",
                     conn->peer, RTSP_IDLE_TIMEOUT_S);
                break;
            }
            continue;
        }

        n = recv(conn->fd, conn->buffer + conn->used,
                 sizeof(conn->buffer) - conn->used, 0);
        if (n == 0) {
            LOGI(kModule, "event=conn_closed_by_peer peer=%s", conn->peer);
            break;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (!rtsp_server_is_stopping(srv)) {
                LOGW(kModule, "event=recv_failed peer=%s errno=%d", conn->peer, errno);
            }
            break;
        }
        idle_since_ms = monotonic_ms();
        conn->used += (size_t)n;

        /*
         * A single read can carry more than one request. Loop until the parser
         * cannot make progress, then compact whatever is left to the front.
         */
        for (;;) {
            rtsp_request_t req;

            status = rtsp_request_parse(conn->buffer, conn->used, &req, &consumed);
            if (status == RTSP_PARSE_INCOMPLETE) {
                break;
            }
            if (status != RTSP_PARSE_OK) {
                LOGW(kModule, "event=parse_failed peer=%s status=%d", conn->peer, (int)status);
                send_simple_response(conn->fd, req.cseq, 400, "Bad Request", "");
                conn->used = 0;
                goto done;
            }
            if (!dispatch(srv, conn, &req)) {
                conn->used = 0;
                goto done;
            }
            memmove(conn->buffer, conn->buffer + consumed, conn->used - consumed);
            conn->used -= consumed;
            if (conn->used == 0) {
                break;
            }
        }
        if (conn->pump != NULL && rtp_pump_is_running(conn->pump)) {
            idle_since_ms = monotonic_ms();
        }
        if (status != RTSP_PARSE_OK && status != RTSP_PARSE_INCOMPLETE) {
            break;
        }
    }

done:
    conn_release_pump(conn);
    rtsp_server_detach_fd(srv, conn->slot);
    (void)shutdown(conn->fd, SHUT_RDWR);
    close(conn->fd);

    LOGI(kModule, "event=conn_close peer=%s", conn->peer);
    free(conn);
    rtsp_server_note_closed(srv);
    return NULL;
}
