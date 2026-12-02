#ifndef RTP_PUMP_INTERNAL_H
#define RTP_PUMP_INTERNAL_H

/**
 * @file pump_internal.h
 * @brief State shared between the pump lifecycle and its threading.
 *
 * Private to src/rtp. The public header keeps the handle opaque so callers
 * depend on the start/pause/free contract rather than on the socket and the
 * counters behind it.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "media/source.h"
#include "rtp/pump.h"

/**
 * Pacing deadlines are always computed on CLOCK_MONOTONIC so wall-clock jumps
 * cannot stall the stream or cause a burst. Where the platform supports
 * pthread_condattr_setclock (Linux/POSIX), the condition variable waits against
 * CLOCK_MONOTONIC directly; where it does not (macOS), the thread waits in
 * bounded relative slices against CLOCK_REALTIME while re-checking
 * CLOCK_MONOTONIC.
 */

/** Module tag for the log lines both files emit. */
extern const char rtp_pump_module[];

/** Context handed to the FU-A emitter callback. */
typedef struct {
    int fd;
    struct sockaddr_in peer;
    uint64_t packets;
} emit_ctx_t;

struct rtp_pump {
    media_source_t *source; /* borrowed from the connection or caller */
    int udp_fd;
    struct sockaddr_in peer;

    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    bool running;
    bool stop;
    bool thread_valid;

    uint16_t seq;
    uint32_t timestamp;
    uint32_t ssrc;
    uint32_t step; /* RTP ticks per frame */
    unsigned fps;

    atomic_uint_fast64_t packets_sent;
    atomic_uint_fast64_t frames_sent;
};

/** True when stop or pause has been requested. */
bool rtp_pump_should_stop(rtp_pump_t *pump);

/** The thread body: read, fragment, pace, repeat. */
void *rtp_pump_thread(void *arg);

#endif /* RTP_PUMP_INTERNAL_H */
