/**
 * @file log.c
 * @brief Implementation of the one line logger.
 */
#include "rtsp/log.h"

#include <stdarg.h>
#include <stdio.h>
#include <time.h>

static log_level_t g_threshold = LOG_INFO;

void log_set_level(log_level_t level)
{
    g_threshold = level;
}

log_level_t log_get_level(void)
{
    return g_threshold;
}

/** Milliseconds since the epoch, used as the line prefix. */
static long long now_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return 0;
    }
    return (long long)ts.tv_sec * 1000LL + (long long)(ts.tv_nsec / 1000000L);
}

void log_msg(log_level_t level, const char *module, const char *fmt, ...)
{
    static const char tags[] = { 'E', 'W', 'I', 'D' };
    va_list ap;

    if (level > g_threshold) {
        return;
    }
    /*
     * flockfile keeps lines from different threads intact. Without it a
     * threaded server interleaves the prefix of one line with the body of
     * another, which makes the captured console useless for debugging.
     */
    flockfile(stdout);
    fprintf(stdout, "[%lld] %c %s ", now_ms(), tags[level], module);

    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);

    fputc('\n', stdout);
    fflush(stdout);
    funlockfile(stdout);
}
