#ifndef RTSP_SERVER_H
#define RTSP_SERVER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "media/source.h"

/** Opaque server handle. All state lives behind this pointer. */
typedef struct rtsp_server rtsp_server_t;

/** Per-listener configuration. */
typedef struct {
    uint16_t port;              /**< TCP port for the control channel */
    int backlog;                /**< listen backlog; 0 selects a default of 16 */
    const char *realm;          /**< reported in the Server header, may be NULL */
    media_source_t *source;     /**< media to describe and stream, may be NULL */
} rtsp_server_config_t;

/**
 * Create a server instance.
 *
 * Every field of the instance is heap allocated and referenced only through the
 * returned handle, so two servers can run in one process on different ports
 * without interfering.
 *
 * @return a handle, or NULL on allocation failure
 */
rtsp_server_t *rtsp_server_new(const rtsp_server_config_t *cfg);

/** Bind and listen. Returns false and logs the reason on failure. */
bool rtsp_server_listen(rtsp_server_t *srv);

/** The port actually bound, useful when the config asked for 0. */
uint16_t rtsp_server_port(const rtsp_server_t *srv);

/**
 * Accept and serve until rtsp_server_stop is called.
 *
 * Blocks the calling thread. Each accepted connection gets its own detached
 * thread; the connection count is bounded and a refusal past the bound closes
 * the socket immediately rather than queueing it.
 */
void rtsp_server_run(rtsp_server_t *srv);

/** Ask the accept loop to return and every session to close. */
void rtsp_server_stop(rtsp_server_t *srv);

/** Stop, join what is joinable, free everything. NULL is accepted. */
void rtsp_server_free(rtsp_server_t *srv);

#endif /* RTSP_SERVER_H */
