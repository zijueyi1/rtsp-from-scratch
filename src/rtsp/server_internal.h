#ifndef RTSP_SERVER_INTERNAL_H
#define RTSP_SERVER_INTERNAL_H

/**
 * @file server_internal.h
 * @brief Structures shared between the listener and the connection layer.
 *
 * Private to src/rtsp: the public header exposes an opaque handle on purpose, so
 * a caller cannot depend on the layout and a second server instance stays a
 * matter of allocating a second struct.
 */

#include <netinet/in.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "rtp/pump.h"
#include "rtsp/methods.h"
#include "rtsp/server.h"
#include "rtsp/session.h"

/** Maximum simultaneous control connections. */
#define RTSP_MAX_CONNECTIONS 16
/** Largest request head accepted on one connection, in bytes. */
#define RTSP_RECV_BUFFER 16384
/** Seconds a connection may sit idle before the server closes it. */
#define RTSP_IDLE_TIMEOUT_S 60

/** Per connection state, owned by whichever thread serves it. */
typedef struct {
    rtsp_server_t *server;
    int fd;
    int slot;                      /* slot in server->client_fds */
    char peer[64];                 /* "a.b.c.d:port", preformatted for the logs */
    char peer_ip[INET_ADDRSTRLEN]; /* bare address, for the RTP pump */
    char buffer[RTSP_RECV_BUFFER];
    size_t used;                   /* valid bytes in buffer */
    session_t session;             /* one track per connection */
    media_source_t *source;        /* per-connection cloned source, owned by conn */
    rtp_pump_t *pump;              /* created on first PLAY, freed with the socket */
} rtsp_conn_t;

struct rtsp_server {
    int listen_fd;
    uint16_t port;
    int backlog;
    char realm[64];
    method_context_t methods; /* immutable after listen */
    media_source_t *source;   /* borrowed from the config, may be NULL */

    pthread_mutex_t lock;
    pthread_cond_t cond;
    bool stopping;
    int active_connections;
    int client_fds[RTSP_MAX_CONNECTIONS]; /* tracked for immediate stop shutdown */
};

/** True once shutdown has been requested. */
bool rtsp_server_is_stopping(rtsp_server_t *srv);

/** Detach a connection's socket from the tracked shutdown table before close. */
void rtsp_server_detach_fd(rtsp_server_t *srv, int slot);

/** Account for one finished connection and wake the closer. */
void rtsp_server_note_closed(rtsp_server_t *srv);

/**
 * Serve one accepted socket until it closes or the server stops.
 *
 * Takes ownership of @p conn and its socket, and frees both before returning.
 * Written as a thread body; the caller detaches the thread.
 */
void *rtsp_connection_serve(void *conn);

#endif /* RTSP_SERVER_INTERNAL_H */
