/**
 * @file server.c
 * @brief Listener, accept loop and per connection handling.
 *
 * State and instance model
 * -----------------------
 * There is no file scope mutable state in this translation unit. Everything a
 * connection needs hangs off `rtsp_server_t`, which is heap allocated by
 * `rtsp_server_new`. Avoiding a fixed global client array makes multiple servers
 * in the same process straightforward and keeps every helper explicit about its
 * state.
 *
 * Concurrency
 * -----------
 * One thread per accepted connection, poll-driven reads. Simple to reason about
 * and sufficient for the handful of clients a demo serves. A client that
 * connects and stays silent does not stall accept (each connection runs on its
 * own thread), bounded by the connection cap and an idle timeout enforced while
 * no RTP pump is active.
 */
#include "server_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "rtsp/log.h"
#include "rtsp/random_id.h"

static const char kModule[] = "rtsp";

/**
 * Format a sockaddr_in as "address:port" into @p dst.
 */
static void format_peer(const struct sockaddr_in *addr, char *dst, size_t dst_size)
{
    char ip[INET_ADDRSTRLEN];

    if (inet_ntop(AF_INET, &addr->sin_addr, ip, sizeof(ip)) == NULL) {
        snprintf(dst, dst_size, "unknown");
        return;
    }
    snprintf(dst, dst_size, "%s:%u", ip, (unsigned)ntohs(addr->sin_port));
}

rtsp_server_t *rtsp_server_new(const rtsp_server_config_t *cfg)
{
    rtsp_server_t *srv = calloc(1, sizeof(*srv));
    int i;

    if (srv == NULL) {
        return NULL;
    }
    srv->listen_fd = -1;
    for (i = 0; i < RTSP_MAX_CONNECTIONS; ++i) {
        srv->client_fds[i] = -1;
    }
    srv->port = cfg != NULL ? cfg->port : 0;
    srv->backlog = (cfg != NULL && cfg->backlog > 0) ? cfg->backlog : 16;
    snprintf(srv->realm, sizeof(srv->realm), "%s",
             (cfg != NULL && cfg->realm != NULL) ? cfg->realm : "rtspd");
    /*
     * The method context is built once here and never mutated again. Handlers
     * receive it by pointer rather than reaching a file scope variable, so two
     * servers in one process cannot describe each other's stream.
     */
    srv->methods.param_sets = (cfg != NULL && cfg->source != NULL)
                                  ? cfg->source->param_sets
                                  : NULL;
    srv->methods.server_name = srv->realm;
    /*
     * The SDP session identifier and version. Drawn once per instance so two
     * servers in one process cannot claim the same session, and the version is the
     * start time so a restart is a different session rather than a cache hit.
     */
    srv->methods.sdp_session_id = (uint64_t)random_u32() << 32 | random_u32();
    srv->methods.sdp_session_version = (uint64_t)time(NULL);
    srv->source = (cfg != NULL) ? cfg->source : NULL;

    if (pthread_mutex_init(&srv->lock, NULL) != 0) {
        free(srv);
        return NULL;
    }
    if (pthread_cond_init(&srv->cond, NULL) != 0) {
        pthread_mutex_destroy(&srv->lock);
        free(srv);
        return NULL;
    }
    return srv;
}

bool rtsp_server_listen(rtsp_server_t *srv)
{
    struct sockaddr_in addr;
    int opt = 1;
    socklen_t addr_len = sizeof(addr);

    if (srv == NULL) {
        return false;
    }

    srv->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (srv->listen_fd < 0) {
        LOGE(kModule, "event=socket_failed errno=%d", errno);
        return false;
    }
    /*
     * SO_REUSEADDR lets a restarted server rebind a port still in TIME_WAIT.
     * Without it every restart during development needs a different port.
     */
    if (setsockopt(srv->listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) != 0) {
        LOGE(kModule, "event=setsockopt_failed opt=reuseaddr errno=%d", errno);
        close(srv->listen_fd);
        srv->listen_fd = -1;
        return false;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(srv->port);

    if (bind(srv->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        LOGE(kModule, "event=bind_failed port=%u errno=%d", (unsigned)srv->port, errno);
        close(srv->listen_fd);
        srv->listen_fd = -1;
        return false;
    }
    if (listen(srv->listen_fd, srv->backlog) != 0) {
        LOGE(kModule, "event=listen_failed errno=%d", errno);
        close(srv->listen_fd);
        srv->listen_fd = -1;
        return false;
    }
    /* Port 0 in the config means "any"; report what the kernel picked. */
    if (getsockname(srv->listen_fd, (struct sockaddr *)&addr, &addr_len) == 0) {
        srv->port = ntohs(addr.sin_port);
    }

    LOGI(kModule, "event=listen port=%u backlog=%d", (unsigned)srv->port, srv->backlog);
    return true;
}

uint16_t rtsp_server_port(const rtsp_server_t *srv)
{
    return srv != NULL ? srv->port : 0;
}

bool rtsp_server_is_stopping(rtsp_server_t *srv)
{
    bool value;

    pthread_mutex_lock(&srv->lock);
    value = srv->stopping;
    pthread_mutex_unlock(&srv->lock);
    return value;
}

void rtsp_server_detach_fd(rtsp_server_t *srv, int slot)
{
    pthread_mutex_lock(&srv->lock);
    if (slot >= 0 && slot < RTSP_MAX_CONNECTIONS) {
        srv->client_fds[slot] = -1;
    }
    pthread_mutex_unlock(&srv->lock);
}

void rtsp_server_note_closed(rtsp_server_t *srv)
{
    pthread_mutex_lock(&srv->lock);
    srv->active_connections -= 1;
    pthread_cond_broadcast(&srv->cond);
    pthread_mutex_unlock(&srv->lock);
}

void rtsp_server_run(rtsp_server_t *srv)
{
    if (srv == NULL || srv->listen_fd < 0) {
        return;
    }
    LOGI(kModule, "event=accept_loop_start port=%u", (unsigned)srv->port);

    while (!rtsp_server_is_stopping(srv)) {
        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        int fd;
        rtsp_conn_t *conn;
        pthread_t tid;
        int active;
        int slot;
        int i;

        /*
         * poll with a timeout instead of a blocking accept: this is what makes
         * rtsp_server_stop able to interrupt the loop without a self pipe.
         */
        {
            struct pollfd pfd;

            pfd.fd = srv->listen_fd;
            pfd.events = POLLIN;
            pfd.revents = 0;
            {
                int rc = poll(&pfd, 1, 200);

                if (rc <= 0) {
                    continue;
                }
            }
        }

        fd = accept(srv->listen_fd, (struct sockaddr *)&peer, &peer_len);
        if (fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (!rtsp_server_is_stopping(srv)) {
                LOGW(kModule, "event=accept_failed errno=%d", errno);
            }
            continue;
        }

        pthread_mutex_lock(&srv->lock);
        if (srv->stopping) {
            pthread_mutex_unlock(&srv->lock);
            close(fd);
            break;
        }
        slot = -1;
        for (i = 0; i < RTSP_MAX_CONNECTIONS; ++i) {
            if (srv->client_fds[i] < 0) {
                slot = i;
                break;
            }
        }
        active = srv->active_connections;
        if (slot < 0 || active >= RTSP_MAX_CONNECTIONS) {
            pthread_mutex_unlock(&srv->lock);
            LOGW(kModule, "event=conn_refused reason=limit active=%d", active);
            close(fd);
            continue;
        }
        srv->client_fds[slot] = fd;
        srv->active_connections += 1;
        pthread_mutex_unlock(&srv->lock);

        conn = calloc(1, sizeof(*conn));
        if (conn == NULL) {
            pthread_mutex_lock(&srv->lock);
            srv->client_fds[slot] = -1;
            srv->active_connections -= 1;
            pthread_cond_broadcast(&srv->cond);
            pthread_mutex_unlock(&srv->lock);
            close(fd);
            continue;
        }
        conn->server = srv;
        conn->fd = fd;
        conn->slot = slot;
        format_peer(&peer, conn->peer, sizeof(conn->peer));
        if (inet_ntop(AF_INET, &peer.sin_addr, conn->peer_ip,
                      sizeof(conn->peer_ip)) == NULL) {
            snprintf(conn->peer_ip, sizeof(conn->peer_ip), "0.0.0.0");
        }

        if (pthread_create(&tid, NULL, rtsp_connection_serve, conn) != 0) {
            LOGE(kModule, "event=thread_create_failed peer=%s", conn->peer);
            pthread_mutex_lock(&srv->lock);
            srv->client_fds[slot] = -1;
            srv->active_connections -= 1;
            pthread_cond_broadcast(&srv->cond);
            pthread_mutex_unlock(&srv->lock);
            close(fd);
            free(conn);
            continue;
        }
        /*
         * Detached: the connection owns its own lifetime and the accept loop
         * must not block on join. Shutdown happens through the stopping flag
         * plus socket shutdown in rtsp_server_stop.
         */
        pthread_detach(tid);
    }

    LOGI(kModule, "event=accept_loop_exit port=%u", (unsigned)srv->port);
}

void rtsp_server_stop(rtsp_server_t *srv)
{
    int listen_fd;
    int i;

    if (srv == NULL) {
        return;
    }
    pthread_mutex_lock(&srv->lock);
    srv->stopping = true;
    listen_fd = srv->listen_fd;
    for (i = 0; i < RTSP_MAX_CONNECTIONS; ++i) {
        if (srv->client_fds[i] >= 0) {
            (void)shutdown(srv->client_fds[i], SHUT_RDWR);
        }
    }
    pthread_cond_broadcast(&srv->cond);
    pthread_mutex_unlock(&srv->lock);

    if (listen_fd >= 0) {
        (void)shutdown(listen_fd, SHUT_RDWR);
    }
    LOGI(kModule, "event=stop_requested");
}

void rtsp_server_free(rtsp_server_t *srv)
{
    struct timespec deadline;
    bool still_active = false;

    if (srv == NULL) {
        return;
    }
    rtsp_server_stop(srv);

    /* Give connection threads a bounded window to notice and exit. */
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 3;

    pthread_mutex_lock(&srv->lock);
    while (srv->active_connections > 0) {
        int rc = pthread_cond_timedwait(&srv->cond, &srv->lock, &deadline);

        if (rc != 0 && srv->active_connections > 0) {
            LOGE(kModule, "event=close_timeout active=%d action=leak_server",
                 srv->active_connections);
            still_active = true;
            break;
        }
    }
    pthread_mutex_unlock(&srv->lock);

    if (still_active) {
        return;
    }

    if (srv->listen_fd >= 0) {
        close(srv->listen_fd);
        srv->listen_fd = -1;
    }
    pthread_cond_destroy(&srv->cond);
    pthread_mutex_destroy(&srv->lock);
    free(srv);
}
