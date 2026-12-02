/**
 * @file pump_thread.c
 * @brief The pacing loop: one access unit in, a burst of datagrams out.
 *
 * Split from the lifecycle code so the threading can be read on its own. Nothing
 * here allocates: the pump is created by rtp_pump_new and this file only ever
 * touches an existing one.
 */
#include "pump_internal.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

#include "media/annexb.h"
#include "rtp/fu_a.h"
#include "rtsp/log.h"

const char rtp_pump_module[] = "rtp";

#define kModule rtp_pump_module

/** Send one datagram. */
static bool udp_emit(void *opaque, const uint8_t *packet, size_t len)
{
    emit_ctx_t *ctx = (emit_ctx_t *)opaque;
    ssize_t n;

    for (;;) {
        n = sendto(ctx->fd, packet, len, 0,
                   (struct sockaddr *)&ctx->peer, sizeof(ctx->peer));
        if (n >= 0) {
            ctx->packets += 1;
            return true;
        }
        if (errno == EINTR) {
            continue;
        }
        /*
         * A refused or unreachable peer ends the run for this frame; the pump
         * keeps going because a transient ICMP error is not a reason to tear
         * down a session, and the control socket is the authoritative liveness
         * signal.
         */
        return false;
    }
}

/** Return (a - b) in nanoseconds. */
static int64_t timespec_diff_ns(const struct timespec *a, const struct timespec *b)
{
    return (int64_t)(a->tv_sec - b->tv_sec) * 1000000000LL +
           (int64_t)(a->tv_nsec - b->tv_nsec);
}

#if !defined(HAVE_PTHREAD_CONDATTR_SETCLOCK)
/** Add non-negative nanoseconds to a timespec. */
static void timespec_add_ns(const struct timespec *base, int64_t delta_ns,
                            struct timespec *out)
{
    int64_t sec = (int64_t)base->tv_sec + delta_ns / 1000000000LL;
    long nsec = base->tv_nsec + (long)(delta_ns % 1000000000LL);

    if (nsec >= 1000000000L) {
        sec += 1;
        nsec -= 1000000000L;
    }
    out->tv_sec = (time_t)sec;
    out->tv_nsec = nsec;
}
#endif

/** Convert a frame index and step into an absolute monotonic send deadline. */
static void deadline_for(const struct timespec *base, uint64_t frame_index,
                         unsigned fps, struct timespec *out)
{
    uint64_t ns_per_frame;
    uint64_t offset;

    if (fps == 0) {
        *out = *base;
        return;
    }
    ns_per_frame = 1000000000ull / fps;
    offset = ns_per_frame * frame_index;

    out->tv_sec = base->tv_sec + (time_t)(offset / 1000000000ull);
    out->tv_nsec = base->tv_nsec + (long)(offset % 1000000000ull);
    if (out->tv_nsec >= 1000000000L) {
        out->tv_sec += 1;
        out->tv_nsec -= 1000000000L;
    }
}

/** Sleep until @p mono_deadline on CLOCK_MONOTONIC, or until pause/stop. */
static void wait_until_monotonic(rtp_pump_t *pump, const struct timespec *mono_deadline)
{
    pthread_mutex_lock(&pump->lock);
#if defined(HAVE_PTHREAD_CONDATTR_SETCLOCK)
    while (!pump->stop && pump->running) {
        int rc = pthread_cond_timedwait(&pump->cond, &pump->lock, mono_deadline);

        if (rc == ETIMEDOUT) {
            break;
        }
    }
#else
    /*
     * On platforms without pthread_condattr_setclock, condition waits use
     * CLOCK_REALTIME. Wait in bounded <=100 ms relative slices while checking
     * CLOCK_MONOTONIC so a system clock jump cannot freeze or burst the stream.
     */
    while (!pump->stop && pump->running) {
        struct timespec mono_now;
        struct timespec rt_now;
        struct timespec rt_wait;
        int64_t rem_ns;
        int64_t slice_ns;

        clock_gettime(CLOCK_MONOTONIC, &mono_now);
        rem_ns = timespec_diff_ns(mono_deadline, &mono_now);
        if (rem_ns <= 0) {
            break;
        }
        slice_ns = rem_ns > 100000000LL ? 100000000LL : rem_ns;
        clock_gettime(CLOCK_REALTIME, &rt_now);
        timespec_add_ns(&rt_now, slice_ns, &rt_wait);
        (void)pthread_cond_timedwait(&pump->cond, &pump->lock, &rt_wait);
    }
#endif
    pthread_mutex_unlock(&pump->lock);
}

/** True when stop or pause has been requested. */
bool rtp_pump_should_stop(rtp_pump_t *pump)
{
    bool stop;

    pthread_mutex_lock(&pump->lock);
    stop = pump->stop || !pump->running;
    pthread_mutex_unlock(&pump->lock);
    return stop;
}

/** Send one access unit; returns the number of packets emitted. */
static uint64_t send_access_unit(rtp_pump_t *pump, const media_access_unit_t *au,
                                 uint16_t *seq, uint32_t timestamp)
{
    annexb_iter_t it;
    nal_unit_t nal;
    size_t count = 0;
    size_t nal_idx = 0;
    uint8_t packet[RTP_HEADER_SIZE + RTP_PAYLOAD_MAX + FU_A_OVERHEAD];
    emit_ctx_t ctx;
    uint64_t packets = 0;

    /*
     * Two-pass scan over the access unit: count all NALs first so the marker bit
     * is placed strictly on the true final NAL without imposing a fixed cap.
     */
    annexb_iter_init(&it, au->data, au->len);
    while (annexb_iter_next(&it, &nal)) {
        count += 1;
    }
    if (count == 0) {
        return 0;
    }

    ctx.fd = pump->udp_fd;
    ctx.peer = pump->peer;
    ctx.packets = 0;

    annexb_iter_init(&it, au->data, au->len);
    while (annexb_iter_next(&it, &nal)) {
        bool last = (nal_idx + 1 == count);
        size_t n = fu_a_send_nal(&nal, last, seq, timestamp,
                                 pump->ssrc, packet, sizeof(packet),
                                 udp_emit, &ctx);

        packets += n;
        if (n == 0) {
            LOGW(kModule, "event=nal_send_failed index=%zu", nal_idx);
            break;
        }
        nal_idx += 1;
    }

    atomic_fetch_add(&pump->packets_sent, ctx.packets);
    return packets;
}


void *rtp_pump_thread(void *arg)
{
    rtp_pump_t *pump = (rtp_pump_t *)arg;
    struct timespec start;
    uint64_t frame_index = 0;

    LOGI(kModule, "event=pump_start fps=%u step=%u ssrc=%08X",
         pump->fps, (unsigned)pump->step, (unsigned)pump->ssrc);

    clock_gettime(CLOCK_MONOTONIC, &start);

    while (!rtp_pump_should_stop(pump)) {
        media_access_unit_t au;
        struct timespec deadline;
        struct timespec mono_now;
        uint16_t seq;
        uint32_t ts;
        uint32_t next_ts;
        uint64_t sent;

        if (!pump->source->next_access_unit(pump->source, &au)) {
            /*
             * End of file. Rewind so the demo keeps playing instead of stopping
             * after ten seconds, and reset the frame index so pacing restarts
             * from now rather than from a deadline in the past.
             */
            if (!pump->source->rewind(pump->source)) {
                LOGI(kModule, "event=pump_eof");
                break;
            }
            clock_gettime(CLOCK_MONOTONIC, &start);
            frame_index = 0;
            continue;
        }

        pthread_mutex_lock(&pump->lock);
        seq = pump->seq;
        ts = pump->timestamp;
        pthread_mutex_unlock(&pump->lock);

        sent = send_access_unit(pump, &au, &seq, ts);
        atomic_fetch_add(&pump->frames_sent, 1);

        /*
         * Advance by the computed step, not by a literal. The clock is 90 kHz and
         * the frame rate is whatever the source reports, so a 30 fps stream steps
         * 3000 ticks and a 25 fps stream steps 3600.
         */
        next_ts = ts + pump->step;
        pthread_mutex_lock(&pump->lock);
        pump->seq = seq;
        pump->timestamp = next_ts;
        pthread_mutex_unlock(&pump->lock);

        frame_index += 1;

        if (sent == 0) {
            LOGW(kModule, "event=frame_not_sent timestamp=%u", (unsigned)next_ts);
        }

        deadline_for(&start, frame_index, pump->fps, &deadline);
        clock_gettime(CLOCK_MONOTONIC, &mono_now);
        if (timespec_diff_ns(&mono_now, &deadline) > 500000000LL) {
            /* Re-anchor after a large scheduling stall to avoid a multi-second burst. */
            start = mono_now;
            frame_index = 0;
        } else {
            wait_until_monotonic(pump, &deadline);
        }
    }

    pthread_mutex_lock(&pump->lock);
    pump->running = false;
    pthread_mutex_unlock(&pump->lock);

    LOGI(kModule, "event=pump_exit frames=%llu packets=%llu",
         (unsigned long long)atomic_load(&pump->frames_sent),
         (unsigned long long)atomic_load(&pump->packets_sent));
    return NULL;
}
