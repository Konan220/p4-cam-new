#include "core/services.h"
#include "core/log.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/watchdog.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define TAG "WATCHDOG"
#define WDT_DEVICE "/dev/watchdog"

static int g_wdt_fd = -1;

static void feed_watchdog(void)
{
    int dummy = 0;

    if (g_wdt_fd < 0) return;
    /* 写0触发喂狗（Linux WDT 惯例）；也可用 WDIOC_KEEPALIVE ioctl */
    if (write(g_wdt_fd, &dummy, 1) < 0) {
        if (errno == EINTR) return;
        LOG_WARN(TAG, "feed watchdog write failed: %s", strerror(errno));
    }
}

static void *watchdog_thread(void *arg)
{
    app_context_t *ctx = (app_context_t *)arg;
    int interval = ctx->config.watchdog_feed_interval_sec > 0 ?
                   ctx->config.watchdog_feed_interval_sec : 5;

    LOG_INFO(TAG, "看门狗上线: timeout=%ds interval=%ds fd=%d",
             ctx->config.watchdog_timeout_sec, interval, g_wdt_fd);

    /* 设置硬件超时（如果驱动支持 WDIOC_SETTIMEOUT） */
    if (g_wdt_fd >= 0 && ctx->config.watchdog_timeout_sec > 0) {
        int timeout = ctx->config.watchdog_timeout_sec;
        if (ioctl(g_wdt_fd, WDIOC_SETTIMEOUT, &timeout) == 0) {
            LOG_INFO(TAG, "硬件看门狗超时已设为 %ds", timeout);
        }
    }

    while (!ctx->stop_requested && ctx->watchdog.active) {
        sleep((unsigned int)interval);
        if (ctx->stop_requested || !ctx->watchdog.active) break;
        feed_watchdog();
    }

    LOG_INFO(TAG, "看门狗下线");
    return NULL;
}

int watchdog_service_start(app_context_t *ctx)
{
    if (!ctx->config.watchdog_enabled) {
        LOG_WARN(TAG, "disabled by config");
        return 0;
    }

    /* 打开硬件看门狗；如果失败则降级为软件空跑（不阻塞启动） */
    g_wdt_fd = open(WDT_DEVICE, O_WRONLY | O_CLOEXEC);
    if (g_wdt_fd < 0) {
        LOG_WARN(TAG, "open %s failed: %s (软件看门狗降级)",
                 WDT_DEVICE, strerror(errno));
    }

    ctx->watchdog.active = 1;
    if (pthread_create(&ctx->watchdog.thread, NULL, watchdog_thread, ctx) != 0) {
        ctx->watchdog.active = 0;
        if (g_wdt_fd >= 0) { close(g_wdt_fd); g_wdt_fd = -1; }
        return -1;
    }
    return 0;
}

void watchdog_service_stop(app_context_t *ctx)
{
    if (!ctx->watchdog.active) return;
    ctx->watchdog.active = 0;
    pthread_join(ctx->watchdog.thread, NULL);
    if (g_wdt_fd >= 0) {
        /* 关闭前发送 magic close，避免关 fd 后硬件立即复位 */
        int magic = WDIOS_DISABLECARD;
        (void)ioctl(g_wdt_fd, WDIOC_SETOPTIONS, &magic);
        close(g_wdt_fd);
        g_wdt_fd = -1;
    }
}
