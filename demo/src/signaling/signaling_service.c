#include "core/services.h"
#include "core/commands.h"
#include "core/events.h"
#include "core/log.h"
#include "mqtt/mqtt_adapter.h"
#include "webrtc/webrtc_adapter.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/prctl.h>
#include <unistd.h>

#define TAG "SIGNAL"
#define COMMAND_FIFO "/tmp/camera_app_command"

static int mqtt_event_sink(void *userdata, const char *json)
{
    (void)userdata;
    return mqtt_adapter_publish_event(json);
}

static void *signaling_thread(void *arg)
{
    app_context_t *ctx = (app_context_t *)arg;
    char buf[1024];
    char line_buf[4096];
    size_t line_len = 0;
    prctl(PR_SET_NAME, "signaling");

    if (mkfifo(COMMAND_FIFO, 0666) != 0 && errno != EEXIST) {
        LOG_WARN(TAG, "mkfifo %s failed: %s", COMMAND_FIFO, strerror(errno));
    }

    LOG_INFO(TAG, "信令上线: mqtt=%s:%d p2p=%d turn=%s:%d fifo=%s",
             ctx->config.mqtt_host, ctx->config.mqtt_port,
             ctx->config.p2p_enabled,
             ctx->config.turn_host, ctx->config.turn_port,
             COMMAND_FIFO);
    webrtc_adapter_init(ctx);
    if (mqtt_adapter_start(ctx) == 0) {
        app_set_event_sink(ctx, mqtt_event_sink, ctx);
    } else {
        LOG_WARN(TAG, "mqtt adapter start failed; fifo remains available");
    }
    app_publish_eventf(ctx,
        "{\"type\":\"signaling_ready\",\"command_fifo\":\"%s\",\"mqtt_adapter\":true,\"webrtc_backend\":\"%s\"}",
        COMMAND_FIFO, webrtc_adapter_backend());

    while (!ctx->stop_requested && ctx->signaling.active) {
        int fd = open(COMMAND_FIFO, O_RDONLY | O_NONBLOCK);
        if (fd < 0) {
            sleep(1);
            continue;
        }
        line_len = 0;  /* 每次重新打开 FIFO 时重置行缓冲区 */
        while (!ctx->stop_requested && ctx->signaling.active) {
            ssize_t n = read(fd, buf, sizeof(buf) - 1);
            if (n > 0) {
                ssize_t index;
                for (index = 0; index < n; index++) {
                    char ch = buf[index];
                    if (ch == '\r') continue;
                    if (ch == '\n') {
                        line_buf[line_len] = '\0';
                        if (line_len > 0) app_command_handle_json(ctx, line_buf);
                        line_len = 0;
                    } else if (line_len + 1 < sizeof(line_buf)) {
                        line_buf[line_len++] = ch;
                    } else {
                        LOG_WARN(TAG, "command line too long, dropping partial command");
                        line_len = 0;
                    }
                }
            } else if (n == 0) {
                if (line_len > 0) {
                    line_buf[line_len] = '\0';
                    app_command_handle_json(ctx, line_buf);
                    line_len = 0;
                }
                break;
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                usleep(200000);
            } else {
                break;
            }
        }
        close(fd);
    }

    LOG_INFO(TAG, "信令下线");
    app_set_event_sink(ctx, NULL, NULL);
    mqtt_adapter_stop();
    webrtc_adapter_deinit();
    return NULL;
}

int signaling_service_start(app_context_t *ctx)
{
    if (!ctx->config.p2p_enabled) {
        LOG_WARN(TAG, "disabled by config");
        return 0;
    }
    ctx->signaling.active = 1;
    if (pthread_create(&ctx->signaling.thread, NULL, signaling_thread, ctx) != 0) {
        ctx->signaling.active = 0;
        return -1;
    }
    return 0;
}

void signaling_service_stop(app_context_t *ctx)
{
    if (!ctx->signaling.active) return;
    ctx->signaling.active = 0;
    pthread_join(ctx->signaling.thread, NULL);
}
