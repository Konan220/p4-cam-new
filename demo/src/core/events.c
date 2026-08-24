#include "core/events.h"
#include "core/log.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define TAG "EVENT"
#define EVENT_LOG_PATH "/tmp/camera_app_events.log"

/* 事件日志常驻句柄 + 锁：
 * 原实现每次事件 fopen/fprintf/fclose（3 个 syscall + tmpfs 写放大），
 * 且多线程（webrtc-ev/cmd/mqtt-yield）并发写同一文件会交叉串行。 */
static FILE *g_event_log;
static pthread_mutex_t g_event_log_lock = PTHREAD_MUTEX_INITIALIZER;

static void event_log_write(const char *json)
{
    pthread_mutex_lock(&g_event_log_lock);
    if (!g_event_log)
        g_event_log = fopen(EVENT_LOG_PATH, "a");
    if (g_event_log) {
        fputs(json, g_event_log);
        fputc('\n', g_event_log);
        fflush(g_event_log);   /* 保持 tail 实时可读（tmpfs，无需 fclose） */
    }
    pthread_mutex_unlock(&g_event_log_lock);
}

void app_set_event_sink(app_context_t *ctx, app_event_sink_fn sink, void *userdata)
{
    pthread_mutex_lock(&ctx->event_lock);
    ctx->event_sink = sink;
    ctx->event_sink_userdata = userdata;
    pthread_mutex_unlock(&ctx->event_lock);
}

int app_publish_event(app_context_t *ctx, const char *json)
{
    int rc = 0;
    app_event_sink_fn sink;
    void *sink_userdata;

    if (!ctx || !json || !json[0]) return -1;

    /* 只在锁内读取 sink 指针，立即释放锁，避免持锁期间做阻塞 I/O
     * （metaRTC ICE 回调线程若在锁内 send() 阻塞，会导致整机无响应） */
    pthread_mutex_lock(&ctx->event_lock);
    sink = ctx->event_sink;
    sink_userdata = ctx->event_sink_userdata;
    pthread_mutex_unlock(&ctx->event_lock);

    event_log_write(json);
    if (sink) {
        rc = sink(sink_userdata, json);
    }

    LOG_DEBUG(TAG, "事件上报: %s", json);
    return rc;
}

int app_publish_eventf(app_context_t *ctx, const char *fmt, ...)
{
    char stackbuf[2048];
    char *payload = stackbuf;
    int cap = (int)sizeof(stackbuf);
    va_list ap;
    int n;
    int rc;

    va_start(ap, fmt);
    n = vsnprintf(stackbuf, sizeof(stackbuf), fmt, ap);
    va_end(ap);

    if (n <= 0) return -1;
    /* 超过栈缓冲（2048）的事件不再截断成非法 JSON，改用堆缓冲 */
    if (n >= (int)sizeof(stackbuf)) {
        cap = n + 1;
        payload = (char *)malloc((size_t)cap);
        if (!payload) return -1;
        va_start(ap, fmt);
        vsnprintf(payload, (size_t)cap, fmt, ap);
        va_end(ap);
    }
    rc = app_publish_event(ctx, payload);
    if (payload != stackbuf) free(payload);
    return rc;
}
