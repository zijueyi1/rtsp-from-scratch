/**
 * @file pump.c
 * @brief Access unit to RTP datagram delivery thread.
 *
 * The pump is the only part of the server that knows about wall clock time. Its
 * job: take one access unit, timestamp every NAL in it identically, fragment each
 * NAL with FU-A, and send the packets at the stream's frame rate.
 */
#include "pump_internal.h"

#define kModule rtp_pump_module

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "media/annexb.h"
#include "rtp/fu_a.h"
#include "rtsp/log.h"

/** Resolve the peer address once at startup. */
static bool resolve_peer(struct sockaddr_in *addr, const char *ip, uint16_t port)
{
    memset(addr, 0, sizeof(*addr));
    addr->sin_family = AF_INET;
    addr->sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &addr->sin_addr) != 1) {
        return false;
    }
    return true;
}

rtp_pump_t *rtp_pump_new(const rtp_pump_config_t *cfg)
{
    rtp_pump_t *pump;
    struct sockaddr_in local;

    if (cfg == NULL || cfg->source == NULL || cfg->peer_ip == NULL) {
        return NULL;
    }
    if (cfg->peer_rtp_port == 0) {
        return NULL;
    }

    pump = calloc(1, sizeof(*pump));
    if (pump == NULL) {
        return NULL;
    }
    pump->source = cfg->source;
    pump->ssrc = cfg->ssrc;
    pump->seq = cfg->start_sequence;
    pump->timestamp = cfg->start_timestamp;
    pump->fps = cfg->fps > 0 ? cfg->fps : (cfg->source->fps > 0 ? cfg->source->fps : 30);
    pump->step = rtp_timestamp_step(pump->fps);

    if (pthread_mutex_init(&pump->lock, NULL) != 0) {
        free(pump);
        return NULL;
    }
    /*
     * The clock the wait is measured against has to match the clock the deadline
     * was built from. A monotonic deadline compared against a realtime condition
     * variable is always already expired: the wait returns at once and the pump
     * races through the stream at whatever rate sendto allows.
     */
#if defined(HAVE_PTHREAD_CONDATTR_SETCLOCK)
    {
        pthread_condattr_t attr;

        if (pthread_condattr_init(&attr) != 0 ||
            pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) != 0 ||
            pthread_cond_init(&pump->cond, &attr) != 0) {
            pthread_condattr_destroy(&attr);
            pthread_mutex_destroy(&pump->lock);
            free(pump);
            return NULL;
        }
        pthread_condattr_destroy(&attr);
    }
#else
    if (pthread_cond_init(&pump->cond, NULL) != 0) {
        pthread_mutex_destroy(&pump->lock);
        free(pump);
        return NULL;
    }
#endif

    if (!resolve_peer(&pump->peer, cfg->peer_ip, cfg->peer_rtp_port)) {
        LOGE(kModule, "event=bad_peer ip=%s", cfg->peer_ip);
        pthread_cond_destroy(&pump->cond);
        pthread_mutex_destroy(&pump->lock);
        free(pump);
        return NULL;
    }

    pump->udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (pump->udp_fd < 0) {
        LOGE(kModule, "event=udp_socket_failed errno=%d", errno);
        pthread_cond_destroy(&pump->cond);
        pthread_mutex_destroy(&pump->lock);
        free(pump);
        return NULL;
    }

    /*
     * A sender's socket buffer does not matter, but the receiver's does, and a
     * client that is slow to drain its queue silently drops datagrams. Raising
     * the send buffer costs nothing and lets a burst - the parameter sets plus
     * the first IDR, which is several dozen fragments - survive a scheduling
     * hiccup on the receiving side.
     */
    {
        int buf_size = 1 << 20;

        if (setsockopt(pump->udp_fd, SOL_SOCKET, SO_SNDBUF, &buf_size,
                       sizeof(buf_size)) != 0) {
            LOGW(kModule, "event=sndbuf_failed errno=%d", errno);
        }
    }

    /*
     * Bind to an ephemeral port on the local address. The kernel picks the
     * number; the SETUP response reports it, so the client knows where to expect
     * the stream even though it only ever sends to the client's port.
     */
    memset(&local, 0, sizeof(local));
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port = 0;
    if (bind(pump->udp_fd, (struct sockaddr *)&local, sizeof(local)) != 0) {
        LOGW(kModule, "event=udp_bind_failed errno=%d", errno);
    }

    LOGI(kModule, "event=pump_new peer=%s:%u fps=%u step=%u",
         cfg->peer_ip, (unsigned)cfg->peer_rtp_port, pump->fps,
         (unsigned)pump->step);
    return pump;
}

bool rtp_pump_start(rtp_pump_t *pump)
{
    bool has_prev = false;
    pthread_t prev_thread;

    if (pump == NULL) {
        return false;
    }
    memset(&prev_thread, 0, sizeof(prev_thread));

    pthread_mutex_lock(&pump->lock);
    if (pump->running) {
        pthread_mutex_unlock(&pump->lock);
        return true;
    }
    if (pump->thread_valid) {
        prev_thread = pump->thread;
        pump->thread_valid = false;
        has_prev = true;
        pthread_cond_broadcast(&pump->cond);
    }
    pthread_mutex_unlock(&pump->lock);

    /*
     * Always join a previous thread before re-arming running = true; otherwise a
     * stopping thread that wakes while running is already true re-enters the
     * pacing loop and pthread_join blocks forever.
     */
    if (has_prev) {
        pthread_join(prev_thread, NULL);
    }

    pthread_mutex_lock(&pump->lock);
    if (pump->running) {
        pthread_mutex_unlock(&pump->lock);
        return true;
    }
    pump->stop = false;
    pump->running = true;
    if (pthread_create(&pump->thread, NULL, rtp_pump_thread, pump) != 0) {
        pump->running = false;
        pthread_mutex_unlock(&pump->lock);
        LOGE(kModule, "event=pump_thread_failed");
        return false;
    }
    pump->thread_valid = true;
    pthread_mutex_unlock(&pump->lock);
    return true;
}

void rtp_pump_pause(rtp_pump_t *pump)
{
    bool has_prev = false;
    pthread_t prev_thread;

    if (pump == NULL) {
        return;
    }
    memset(&prev_thread, 0, sizeof(prev_thread));

    pthread_mutex_lock(&pump->lock);
    pump->running = false;
    pthread_cond_broadcast(&pump->cond);
    if (pump->thread_valid) {
        prev_thread = pump->thread;
        pump->thread_valid = false;
        has_prev = true;
    }
    pthread_mutex_unlock(&pump->lock);

    if (has_prev) {
        pthread_join(prev_thread, NULL);
    }
}

bool rtp_pump_is_running(rtp_pump_t *pump)
{
    bool running;

    if (pump == NULL) {
        return false;
    }
    pthread_mutex_lock(&pump->lock);
    running = pump->running && !pump->stop;
    pthread_mutex_unlock(&pump->lock);
    return running;
}

uint64_t rtp_pump_packets_sent(rtp_pump_t *pump)
{
    if (pump == NULL) {
        return 0;
    }
    /*
     * Takes a non-const handle because the counter is read atomically while the
     * pump thread writes it; a const accessor would need a cast that hides the
     * concurrency from the reader.
     */
    return atomic_load(&pump->packets_sent);
}

void rtp_pump_position(rtp_pump_t *pump, uint16_t *seq, uint32_t *timestamp)
{
    uint16_t cur_seq = 0;
    uint32_t cur_ts = 0;

    if (pump != NULL) {
        pthread_mutex_lock(&pump->lock);
        cur_seq = pump->seq;
        cur_ts = pump->timestamp;
        pthread_mutex_unlock(&pump->lock);
    }
    if (seq != NULL) {
        *seq = cur_seq;
    }
    if (timestamp != NULL) {
        *timestamp = cur_ts;
    }
}

uint16_t rtp_pump_sequence(rtp_pump_t *pump)
{
    uint16_t seq = 0;

    rtp_pump_position(pump, &seq, NULL);
    return seq;
}

uint32_t rtp_pump_timestamp(rtp_pump_t *pump)
{
    uint32_t ts = 0;

    rtp_pump_position(pump, NULL, &ts);
    return ts;
}

void rtp_pump_free(rtp_pump_t *pump)
{
    bool has_prev = false;
    pthread_t prev_thread;

    if (pump == NULL) {
        return;
    }
    memset(&prev_thread, 0, sizeof(prev_thread));

    pthread_mutex_lock(&pump->lock);
    pump->stop = true;
    pump->running = false;
    pthread_cond_broadcast(&pump->cond);
    if (pump->thread_valid) {
        prev_thread = pump->thread;
        pump->thread_valid = false;
        has_prev = true;
    }
    pthread_mutex_unlock(&pump->lock);

    if (has_prev) {
        pthread_join(prev_thread, NULL);
    }
    if (pump->udp_fd >= 0) {
        close(pump->udp_fd);
        pump->udp_fd = -1;
    }
    pthread_cond_destroy(&pump->cond);
    pthread_mutex_destroy(&pump->lock);
    free(pump);
}
