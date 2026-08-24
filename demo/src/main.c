#define _GNU_SOURCE

#include "core/config.h"
#include "core/log.h"
#include "core/runtime.h"
#include "core/services.h"

#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define TAG "MAIN"

static app_context_t *g_ctx;

static void handle_signal(int signo)
{
    (void)signo;
    if (g_ctx) {
        app_context_request_stop(g_ctx);
    }
}

static void default_config_path(char *out, size_t out_len)
{
    if (!out || out_len == 0) return;
    if (getcwd(out, out_len) == NULL) {
        snprintf(out, out_len, "app.conf");
    } else {
        size_t cwd_len = strlen(out);
        snprintf(out + cwd_len, out_len - cwd_len, "/app.conf");
    }
}

static void copy_exec_path(app_context_t *ctx, const char *argv0)
{
    if (!argv0 || !argv0[0]) {
        snprintf(ctx->exec_path, sizeof(ctx->exec_path), "camera_app");
        return;
    }
    snprintf(ctx->exec_path, sizeof(ctx->exec_path), "%s", argv0);
}

int main(int argc, char **argv)
{
    app_context_t ctx;
    int rc = 0;
    int i;
    int do_reset = 0;
    const char *config_arg = NULL;

    app_log_init();

    /* 预扫描参数：-reset / --reset */
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-reset") == 0 || strcmp(argv[i], "--reset") == 0) {
            do_reset = 1;
        } else if (argv[i][0] != '-') {
            config_arg = argv[i];
        }
    }

    if (do_reset) {
        char cfg_path[PATH_MAX];
        if (config_arg) {
            snprintf(cfg_path, sizeof(cfg_path), "%s", config_arg);
        } else {
            if (getcwd(cfg_path, sizeof(cfg_path)) == NULL)
                snprintf(cfg_path, sizeof(cfg_path), "app.conf");
            else
                strncat(cfg_path, "/app.conf", sizeof(cfg_path) - strlen(cfg_path) - 1);
        }
        return platform_service_cli_factory_reset(cfg_path);
    }

    app_context_init(&ctx);
    g_ctx = &ctx;

    copy_exec_path(&ctx, argc > 0 ? argv[0] : NULL);
    if (config_arg) {
        snprintf(ctx.config_path, sizeof(ctx.config_path), "%s", config_arg);
    } else {
        default_config_path(ctx.config_path, sizeof(ctx.config_path));
    }

    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);

    if (app_config_load_or_create(&ctx.config, ctx.config_path) != 0) {
        LOG_ERROR(TAG, "config unavailable: %s", ctx.config_path);
        return 1;
    }

    LOG_INFO(TAG, "camera_app 启动 version=%s config=%s device=%s",
             ctx.config.firmware_version, ctx.config_path, ctx.config.device_id);

    if (app_runtime_start(&ctx) != 0) {
        LOG_ERROR(TAG, "runtime start failed");
        return 1;
    }

    app_runtime_loop(&ctx);
    app_runtime_stop(&ctx);

    LOG_INFO(TAG, "camera_app 已停止");
    g_ctx = NULL;
    return rc;
}
