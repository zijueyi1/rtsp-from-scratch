/**
 * @file main.c
 * @brief Entry point, argument handling and shutdown sequencing.
 */
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "media/source.h"
#include "rtsp/log.h"
#include "rtsp/server.h"
#include "rtsp/version.h"

static const char kModule[] = "main";

/** Set from a signal handler, so it must be volatile and only ever assigned. */
static volatile sig_atomic_t g_stop_requested = 0;

static void on_signal(int signum)
{
    (void)signum;
    g_stop_requested = 1;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [options]\n"
            "  --port <n>       control port (default %d; 554 needs root)\n"
            "  --source <file>  H.264 Annex-B elementary stream to serve\n"
            "  --fps <n>        override the frame rate (default: from the SPS)\n"
            "  --verbose        log at debug level\n"
            "  --version        print version and exit\n"
            "  --help           this text\n",
            argv0, RTSPD_DEMO_PORT);
}

/** Argument of the accept thread. */
typedef struct {
    rtsp_server_t *server;
} runner_arg_t;

static void *accept_thread(void *arg)
{
    runner_arg_t *runner = (runner_arg_t *)arg;

    rtsp_server_run(runner->server);
    return NULL;
}

/** Sleep for @p ms milliseconds, tolerating interruption. */
static void sleep_ms(long ms)
{
    struct timespec ts;

    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

int main(int argc, char **argv)
{
    rtsp_server_config_t cfg;
    rtsp_server_t *server;
    runner_arg_t runner;
    pthread_t tid;
    uint16_t port = RTSPD_DEMO_PORT;
    const char *source_path = NULL;
    unsigned fps_override = 0;
    media_source_t *source = NULL;
    struct sigaction sa;
    int i;

    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            long value = strtol(argv[++i], NULL, 10);

            if (value <= 0 || value > 65535) {
                fprintf(stderr, "invalid port: %s\n", argv[i]);
                return 2;
            }
            port = (uint16_t)value;
        } else if (strcmp(argv[i], "--source") == 0 && i + 1 < argc) {
            source_path = argv[++i];
        } else if (strcmp(argv[i], "--fps") == 0 && i + 1 < argc) {
            long value = strtol(argv[++i], NULL, 10);

            if (value < 1 || value > 240) {
                fprintf(stderr, "invalid frame rate: %s (1 to 240)\n", argv[i]);
                return 2;
            }
            fps_override = (unsigned)value;
        } else if (strcmp(argv[i], "--verbose") == 0) {
            log_set_level(LOG_DEBUG);
        } else if (strcmp(argv[i], "--version") == 0) {
            printf("rtspd %s (protocol build %s)\n",
                   RTSPD_VERSION_STRING, RTSPD_PROTOCOL_STAGE);
            return 0;
        } else if (strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "unknown argument: %s\n", argv[i]);
            usage(argv[0]);
            return 2;
        }
    }

    /*
     * SIGPIPE must be ignored rather than caught: a client that hangs up mid
     * write would otherwise terminate the whole process.
     */
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, NULL);

    /*
     * The handler only raises a flag. Anything else - taking a mutex, calling
     * the stop function - is not async signal safe and would deadlock if the
     * signal landed while the main thread already held that lock.
     */
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    /*
     * A stream is optional so the control plane can be exercised on its own: a
     * server with no source answers OPTIONS and SETUP and refuses DESCRIBE with
     * a clear status, which is more useful for debugging than refusing to start.
     */
    if (source_path != NULL) {
        source = media_source_open_file(source_path);
        if (source == NULL) {
            LOGE(kModule, "event=source_failed path=%s", source_path);
            return 1;
        }
        media_source_set_fps(source, fps_override);
        LOGI(kModule, "event=source_ready size=%ux%u fps=%u",
             source->param_sets->info.width, source->param_sets->info.height,
             source->fps);
    } else {
        LOGW(kModule, "event=no_source hint=pass --source to serve video");
    }

    memset(&cfg, 0, sizeof(cfg));
    cfg.port = port;
    cfg.backlog = 16;
    cfg.realm = "rtspd";
    cfg.source = source;

    server = rtsp_server_new(&cfg);
    if (server == NULL) {
        LOGE(kModule, "event=init_failed reason=alloc");
        return 1;
    }
    if (!rtsp_server_listen(server)) {
        rtsp_server_free(server);
        return 1;
    }

    LOGI(kModule, "event=start version=%s stage=%s port=%u",
         RTSPD_VERSION_STRING, RTSPD_PROTOCOL_STAGE, (unsigned)rtsp_server_port(server));
    LOGI(kModule, "hint play=ffplay -rtsp_transport udp rtsp://127.0.0.1:%u/live",
         (unsigned)rtsp_server_port(server));

    /*
     * The accept loop runs on its own thread so the main thread stays free to
     * watch the stop flag. Reverse of the usual shape, but the alternative is
     * either a self pipe or a blocking accept that a signal cannot interrupt
     * cleanly on every platform.
     */
    runner.server = server;
    if (pthread_create(&tid, NULL, accept_thread, &runner) != 0) {
        LOGE(kModule, "event=accept_thread_failed");
        rtsp_server_free(server);
        return 1;
    }

    while (!g_stop_requested) {
        sleep_ms(100);
    }

    LOGI(kModule, "event=signal_received");
    rtsp_server_stop(server);
    pthread_join(tid, NULL);

    rtsp_server_free(server);
    if (source != NULL) {
        source->close(source);
    }
    LOGI(kModule, "event=stopped");
    return 0;
}
