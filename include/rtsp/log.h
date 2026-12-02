#ifndef RTSP_LOG_H
#define RTSP_LOG_H

/**
 * @file log.h
 * @brief One line, machine greppable logging.
 *
 * Every line has the shape
 *
 *     [<epoch-ms>] <L> <module> <free form k=v pairs>
 *
 * with L in {E,W,I,D} and module in {rtsp,rtp,media,net,main}. The fixed
 * prefix exists so a captured console can be filtered with awk on field 2 and
 * 3 instead of a regex over prose.
 */

/** Severity, ordered from most to least urgent. */
typedef enum {
    LOG_ERROR = 0,
    LOG_WARN = 1,
    LOG_INFO = 2,
    LOG_DEBUG = 3
} log_level_t;

/** Drop everything more verbose than @p level. */
void log_set_level(log_level_t level);

/** Current threshold, for callers that want to skip expensive formatting. */
log_level_t log_get_level(void);

/** Emit one line. Prefer the LOGx macros, which keep the module tag short. */
void log_msg(log_level_t level, const char *module, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

#define LOGE(mod, ...) log_msg(LOG_ERROR, mod, __VA_ARGS__)
#define LOGW(mod, ...) log_msg(LOG_WARN, mod, __VA_ARGS__)
#define LOGI(mod, ...) log_msg(LOG_INFO, mod, __VA_ARGS__)
#define LOGD(mod, ...) log_msg(LOG_DEBUG, mod, __VA_ARGS__)

#endif /* RTSP_LOG_H */
