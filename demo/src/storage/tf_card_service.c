/*
 * tf_card_service.c - TF卡热插拔监控与自动挂载
 *
 * 使用轮询方式检测 /dev/mmcblk0 块设备是否存在（与 CD_INTERNAL 模式兼容）。
 * 检测周期 2 秒，避免频繁 stat。
 */
#include "storage/tf_card.h"
#include "core/events.h"
#include "core/log.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define TAG "TF"

/* Check block device every 2 seconds */
#define TF_POLL_INTERVAL_SEC 2
/* After card removal, debounce for N polls before reporting removed */
#define TF_REMOVAL_DEBOUNCE 2

static pthread_t g_thread;
static int       g_running = 0;
static int       g_mounted = 0; /* 1 when partition is mounted */

static int is_already_mounted(const char *mp)
{
    FILE *fp;
    char line[512];

    fp = fopen("/proc/mounts", "r");
    if (!fp) return 0;
    while (fgets(line, sizeof(line), fp)) {
        if (strstr(line, mp)) {
            fclose(fp);
            return 1;
        }
    }
    fclose(fp);
    return 0;
}

static int do_mount(app_context_t *ctx)
{
    const char *dev   = ctx->config.tf_card_device;
    const char *mp    = ctx->config.tf_card_mount_point;
    const char *fstype = ctx->config.tf_card_fs_type;

    if (!dev[0] || !mp[0]) {
        LOG_ERROR(TAG, "tf_card_device or mount_point not configured");
        return -1;
    }

    /* if rcS or another service already mounted it, just accept */
    if (is_already_mounted(mp)) {
        LOG_INFO(TAG, "%s already mounted (by rcS?), reusing", mp);
        return 0;
    }

    /* create mount point if needed */
    if (mkdir(mp, 0755) != 0 && errno != EEXIST) {
        LOG_ERROR(TAG, "mkdir %s failed: %s", mp, strerror(errno));
        return -1;
    }

    /* try the configured fs type first, then auto-detect */
    unsigned long mountflags = MS_NOATIME | MS_NODIRATIME;
    if (mount(dev, mp, fstype, mountflags, NULL) == 0) {
        LOG_INFO(TAG, "mounted %s -> %s (%s)", dev, mp, fstype);
        return 0;
    }
    LOG_WARN(TAG, "mount %s as %s failed: %s, trying vfat fallback",
             dev, fstype, strerror(errno));

    /* fallback: try vfat */
    if (strcmp(fstype, "vfat") != 0) {
        if (mount(dev, mp, "vfat", mountflags, NULL) == 0) {
            LOG_INFO(TAG, "mounted %s -> %s (vfat fallback)", dev, mp);
            return 0;
        }
        LOG_WARN(TAG, "vfat fallback failed: %s", strerror(errno));
    }

    /* last resort: auto-detect (mount without -t) */
    /* NB: busybox mount may not support NULL fstype; use a safe default */
    if (mount(dev, mp, "vfat", mountflags, NULL) == 0) {
        LOG_INFO(TAG, "mounted %s -> %s (vfat retry)", dev, mp);
        return 0;
    }

    LOG_ERROR(TAG, "all mount attempts failed for %s: %s", dev, strerror(errno));
    return -1;
}

static int do_unmount(app_context_t *ctx)
{
    const char *mp = ctx->config.tf_card_mount_point;
    if (!mp[0]) return -1;

    /* lazy unmount - safe even if files are held open */
    if (umount2(mp, MNT_DETACH) != 0) {
        if (errno != EINVAL && errno != ENOENT) {
            LOG_WARN(TAG, "umount %s failed: %s", mp, strerror(errno));
            return -1;
        }
        /* already not mounted */
    }

    LOG_INFO(TAG, "unmounted %s", mp);
    return 0;
}

static int device_exists(const char *path)
{
    struct stat st;
    return (stat(path, &st) == 0 && S_ISBLK(st.st_mode)) ? 1 : 0;
}

static void *tf_card_thread(void *arg)
{
    app_context_t *ctx = (app_context_t *)arg;
    int was_present = 0;
    int removal_count = 0;

    LOG_INFO(TAG, "monitor started, device=%s poll=%ds",
             ctx->config.tf_card_device, TF_POLL_INTERVAL_SEC);

    while (g_running) {
        sleep(TF_POLL_INTERVAL_SEC);
        if (!g_running) break;
        if (ctx->stop_requested) break;

        int present = device_exists(ctx->config.tf_card_device);

        if (present && !was_present) {
            /* card just inserted */
            LOG_INFO(TAG, "TF card detected at %s", ctx->config.tf_card_device);
            removal_count = 0;

            app_publish_eventf(ctx,
                "{\"type\":\"tf_card_status\",\"event\":\"inserted\","
                "\"device\":\"%s\"}",
                ctx->config.tf_card_device);

            if (do_mount(ctx) == 0) {
                g_mounted = 1;
                app_publish_eventf(ctx,
                    "{\"type\":\"tf_card_status\",\"event\":\"mounted\","
                    "\"device\":\"%s\",\"mount_point\":\"%s\",\"fs_type\":\"%s\"}",
                    ctx->config.tf_card_device,
                    ctx->config.tf_card_mount_point,
                    ctx->config.tf_card_fs_type);
            } else {
                app_publish_eventf(ctx,
                    "{\"type\":\"tf_card_status\",\"event\":\"mount_failed\","
                    "\"device\":\"%s\",\"error\":\"%s\"}",
                    ctx->config.tf_card_device, strerror(errno));
            }
        } else if (!present && was_present) {
            /* card possibly removed — debounce */
            removal_count++;
            if (removal_count >= TF_REMOVAL_DEBOUNCE) {
                LOG_INFO(TAG, "TF card removed from %s", ctx->config.tf_card_device);

                if (g_mounted) {
                    do_unmount(ctx);
                    g_mounted = 0;
                }

                app_publish_eventf(ctx,
                    "{\"type\":\"tf_card_status\",\"event\":\"removed\","
                    "\"device\":\"%s\"}",
                    ctx->config.tf_card_device);
                removal_count = 0;
            }
        } else if (present && was_present) {
            /* card still present, reset removal counter */
            removal_count = 0;
        }

        was_present = present;
    }

    LOG_INFO(TAG, "monitor stopped");
    return NULL;
}

int tf_card_service_start(app_context_t *ctx)
{
    if (!ctx->config.tf_card_enabled) {
        LOG_INFO(TAG, "disabled by config");
        return 0;
    }

    g_running = 1;
    if (pthread_create(&g_thread, NULL, tf_card_thread, ctx) != 0) {
        LOG_ERROR(TAG, "pthread_create failed");
        g_running = 0;
        return -1;
    }
    LOG_INFO(TAG, "started");
    return 0;
}

void tf_card_service_stop(app_context_t *ctx)
{
    if (!g_running) return;
    g_running = 0;

    /* give the thread a kick to wake up */
    pthread_join(g_thread, NULL);

    if (g_mounted) {
        do_unmount(ctx);
        g_mounted = 0;
    }
    LOG_INFO(TAG, "stopped");
}

int tf_card_is_mounted(app_context_t *ctx)
{
    (void)ctx;
    return g_mounted;
}
