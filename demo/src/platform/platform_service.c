#define _GNU_SOURCE

#include "core/services.h"
#include "core/events.h"
#include "core/log.h"
#include "mqtt/mqtt_adapter.h"
#include "core/util.h"
#include "provision/provision.h"

/* autoir/osd removed — video functionality stripped */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define TAG "PLATFORM"
#define BUTTON_POLL_MS 100

typedef struct {
    int fd;
    int pressed_ms;
    int fired;
    int warned;
} factory_button_state_t;

static int write_str_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY);
    ssize_t written;
    if (fd < 0) return -1;
    written = write(fd, text, strlen(text));
    close(fd);
    return written < 0 ? -1 : 0;
}

static int gpio_exported(int gpio)
{
    char path[64];
    struct stat st;
    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d", gpio);
    return stat(path, &st) == 0;
}

static int gpio_export(int gpio)
{
    char text[16];
    snprintf(text, sizeof(text), "%d", gpio);
    if (gpio_exported(gpio)) return 0;
    if (write_str_file("/sys/class/gpio/export", text) != 0 && !gpio_exported(gpio)) return -1;
    return 0;
}

static int gpio_set_direction_in(int gpio)
{
    char path[64];
    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/direction", gpio);
    return write_str_file(path, "in");
}

static int gpio_open_value(int gpio)
{
    char path[64];
    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/value", gpio);
    return open(path, O_RDONLY | O_NONBLOCK);
}

static int gpio_read_value(int fd)
{
    char value = 0;
    ssize_t n;
    if (fd < 0) return -1;
    if (lseek(fd, 0, SEEK_SET) < 0) return -1;
    n = read(fd, &value, 1);
    if (n <= 0) return -1;
    return value == '1' ? 1 : 0;
}

static speed_t baud_to_speed(int baud)
{
    switch (baud) {
        case 9600: return B9600;
        case 19200: return B19200;
        case 38400: return B38400;
        case 57600: return B57600;
        case 115200: return B115200;
#ifdef B230400
        case 230400: return B230400;
#endif
#ifdef B460800
        case 460800: return B460800;
#endif
        default: return B115200;
    }
}

static int configure_uart(int fd, int baudrate)
{
    struct termios tio;
    speed_t speed = baud_to_speed(baudrate);
    if (tcgetattr(fd, &tio) != 0) return -1;
    cfmakeraw(&tio);
    cfsetispeed(&tio, speed);
    cfsetospeed(&tio, speed);
    tio.c_cflag |= CLOCAL | CREAD;
    tio.c_cflag &= ~CRTSCTS;
    tio.c_cflag &= ~CSTOPB;
    tio.c_cflag &= ~PARENB;
    tio.c_cflag &= ~CSIZE;
    tio.c_cflag |= CS8;
    return tcsetattr(fd, TCSANOW, &tio);
}

static int open_uart_device(app_context_t *ctx, int write_only)
{
    int flags = write_only ? O_WRONLY : O_RDWR;
    int fd = open(ctx->config.uart_device, flags | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) return -1;
    if (configure_uart(fd, ctx->config.uart_baudrate) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int run_time_sync_tool(const char *server)
{
    pid_t pid;
    int status;
    if (!server || !server[0]) return -1;
    pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        execlp("ntpd", "ntpd", "-q", "-p", server, (char *)NULL);
        execlp("busybox", "busybox", "ntpd", "-q", "-p", server, (char *)NULL);
        execlp("rdate", "rdate", "-s", server, (char *)NULL);
        execlp("busybox", "busybox", "rdate", "-s", server, (char *)NULL);
        _exit(127);
    }
    if (waitpid(pid, &status, 0) < 0) return -1;
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

static int run_shell_command(const char *cmd)
{
    pid_t pid;
    int status;
    if (!cmd || !cmd[0]) return 0;
    pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        execlp("sh", "sh", "-c", cmd, (char *)NULL);
        execlp("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    if (waitpid(pid, &status, 0) < 0) return -1;
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

static int arg_is_safe(const char *text)
{
    const unsigned char *cursor = (const unsigned char *)text;
    if (!text || !text[0]) return 0;
    while (*cursor) {
        if ((*cursor >= 'a' && *cursor <= 'z') || (*cursor >= 'A' && *cursor <= 'Z') ||
            (*cursor >= '0' && *cursor <= '9') || *cursor == '/' || *cursor == '.' ||
            *cursor == '_' || *cursor == '-' || *cursor == ':') {
            cursor++;
            continue;
        }
        return 0;
    }
    return 1;
}

static void redirect_stdio_to_null(void)
{
    int null_fd = open("/dev/null", O_RDWR);
    if (null_fd >= 0) {
        dup2(null_fd, STDOUT_FILENO);
        dup2(null_fd, STDERR_FILENO);
        if (null_fd > STDERR_FILENO) close(null_fd);
    }
}

static int wait_status_ok(pid_t pid)
{
    int status;
    if (pid < 0) return -1;
    if (waitpid(pid, &status, 0) < 0) return -1;
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

static int run_ifconfig_query(const char *iface)
{
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        redirect_stdio_to_null();
        execlp("ifconfig", "ifconfig", iface, (char *)NULL);
        execlp("busybox", "busybox", "ifconfig", iface, (char *)NULL);
        _exit(127);
    }
    return wait_status_ok(pid);
}

static int run_ifconfig_up(const char *iface)
{
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        redirect_stdio_to_null();
        execlp("ifconfig", "ifconfig", iface, "up", (char *)NULL);
        execlp("busybox", "busybox", "ifconfig", iface, "up", (char *)NULL);
        _exit(127);
    }
    return wait_status_ok(pid);
}

static int wait_for_interface(const char *iface, int timeout_sec)
{
    int elapsed;
    for (elapsed = 0; elapsed < timeout_sec; elapsed++) {
        if (run_ifconfig_query(iface) == 0) return 0;
        sleep(1);
    }
    return run_ifconfig_query(iface);
}

static int run_wpa_supplicant(const char *iface, const char *wpa_config)
{
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        redirect_stdio_to_null();
        execl("/system/bin/wpa_supplicant", "wpa_supplicant", "-i", iface, "-Dnl80211", "-c", wpa_config, "-B", (char *)NULL);
        execlp("wpa_supplicant", "wpa_supplicant", "-i", iface, "-Dnl80211", "-c", wpa_config, "-B", (char *)NULL);
        execlp("busybox", "busybox", "wpa_supplicant", "-i", iface, "-Dnl80211", "-c", wpa_config, "-B", (char *)NULL);
        _exit(127);
    }
    return wait_status_ok(pid);
}

static int run_udhcpc(const char *iface, int timeout_sec)
{
    char timeout_arg[16];
    pid_t pid;
    snprintf(timeout_arg, sizeof(timeout_arg), "%d", timeout_sec > 0 ? timeout_sec : 20);
    pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        redirect_stdio_to_null();
        execlp("udhcpc", "udhcpc", "-i", iface, "-q", "-t", "5", "-T", timeout_arg, (char *)NULL);
        execlp("busybox", "busybox", "udhcpc", "-i", iface, "-q", "-t", "5", "-T", timeout_arg, (char *)NULL);
        _exit(127);
    }
    return wait_status_ok(pid);
}

static int run_killall_quiet(const char *name)
{
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        redirect_stdio_to_null();
        execlp("killall", "killall", "-q", name, (char *)NULL);
        execlp("busybox", "busybox", "killall", "-q", name, (char *)NULL);
        _exit(127);
    }
    return wait_status_ok(pid);
}

static int run_quiet_shell_condition(const char *cmd)
{
    pid_t pid;
    if (!cmd || !cmd[0]) return -1;
    pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        redirect_stdio_to_null();
        execlp("sh", "sh", "-c", cmd, (char *)NULL);
        execlp("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    return wait_status_ok(pid);
}

static int process_is_running(const char *name)
{
    pid_t pid;
    if (!name || !name[0]) return 0;
    pid = fork();
    if (pid < 0) return 0;
    if (pid == 0) {
        redirect_stdio_to_null();
        execlp("pidof", "pidof", name, (char *)NULL);
        execlp("busybox", "busybox", "pidof", name, (char *)NULL);
        _exit(127);
    }
    return wait_status_ok(pid) == 0;
}

static int interface_has_ipv4(const char *iface)
{
    char cmd[160];
    if (!arg_is_safe(iface)) return 0;
    snprintf(cmd, sizeof(cmd), "ifconfig %s 2>/dev/null | grep -q 'inet '", iface);
    return run_quiet_shell_condition(cmd) == 0;
}

static int interface_is_running(const char *iface)
{
    char cmd[160];
    if (!arg_is_safe(iface)) return 0;
    snprintf(cmd, sizeof(cmd), "ifconfig %s 2>/dev/null | grep -q RUNNING", iface);
    return run_quiet_shell_condition(cmd) == 0;
}

static int wait_for_interface_running(const char *iface, int timeout_sec)
{
    int elapsed;
    for (elapsed = 0; elapsed < timeout_sec; elapsed++) {
        if (interface_is_running(iface)) return 0;
        sleep(1);
    }
    return interface_is_running(iface) ? 0 : -1;
}

static int reset_wpa_file(const char *path)
{
    FILE *fp;
    if (!path || !path[0]) return -1;
    fp = fopen(path, "w");
    if (!fp) return -1;
    fprintf(fp, "ctrl_interface=/var/run/wpa_supplicant\nupdate_config=1\n\nnetwork={\n");
    fprintf(fp, "    ssid=\"\"\n    psk=\"\"\n}\n");
    fclose(fp);
    sync();
    return 0;
}

static int request_reboot(void)
{
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        execlp("reboot", "reboot", (char *)NULL);
        execlp("busybox", "busybox", "reboot", (char *)NULL);
        execlp("/sbin/reboot", "reboot", (char *)NULL);
        _exit(127);
    }
    return wait_status_ok(pid);
}

static int perform_factory_reset(app_context_t *ctx, const char *source, int reboot_after_reset)
{
    app_config_t fresh;
    char old_wpa_path[APP_PATH_MAX];
    char old_ota_state[APP_PATH_MAX];
    char old_new_app[APP_PATH_MAX];
    char old_bak_app[APP_PATH_MAX];
    int rc = 0;

    if (!ctx) return -1;
    snprintf(old_wpa_path,   sizeof(old_wpa_path),   "%s", ctx->config.wpa_config_path);
    snprintf(old_ota_state,  sizeof(old_ota_state),  "%s", ctx->config.ota_state_path);
    if (ctx->exec_path[0] == '/') {
        snprintf(old_new_app, sizeof(old_new_app), "%s.new", ctx->exec_path);
        snprintf(old_bak_app, sizeof(old_bak_app), "%s.bak", ctx->exec_path);
    } else {
        snprintf(old_new_app, sizeof(old_new_app), "/system/bin/camera_app.new");
        snprintf(old_bak_app, sizeof(old_bak_app), "/system/bin/camera_app.bak");
    }
    LOG_WARN(TAG, "factory reset requested source=%s", source ? source : "command");

    run_killall_quiet("udhcpc");
    run_killall_quiet("wpa_supplicant");
    if (reset_wpa_file(old_wpa_path) != 0) rc = -1;

    app_config_set_defaults(&fresh);
    pthread_mutex_lock(&ctx->lock);
    ctx->config = fresh;
    ctx->network_ready = 0;
    unlink(ctx->config_path);  /* 删后重建，避免残留旧键 */
    if (app_config_save(&ctx->config, ctx->config_path) != 0) rc = -1;
    pthread_mutex_unlock(&ctx->lock);

    if (strcmp(old_wpa_path, fresh.wpa_config_path) != 0) {
        reset_wpa_file(fresh.wpa_config_path);
    }
    /* 清除 OTA 状态文件、未完成下载的固件以及旧版备份 */
    unlink(old_ota_state);
    unlink(old_new_app);
    unlink(old_bak_app);
    sync();
    char esc_did[APP_TEXT_SMALL * 2];
    char esc_source[APP_TEXT_MEDIUM * 2];
    app_json_escape(ctx->config.device_id, esc_did, sizeof(esc_did));
    app_json_escape(source ? source : "command", esc_source, sizeof(esc_source));
    app_publish_eventf(ctx,
        "{\"type\":\"factory_reset_result\",\"ok\":%s,\"source\":\"%s\",\"device_id\":\"%s\",\"reboot\":%s}",
        rc == 0 ? "true" : "false", esc_source,
        esc_did, reboot_after_reset ? "true" : "false");
    voice_service_request(ctx, "factory_reset_done", NULL);

    if (reboot_after_reset) {
        int reboot_rc;
        sync();
        LOG_WARN(TAG, "rebooting after factory reset");
        reboot_rc = request_reboot();
        if (reboot_rc != 0) {
            LOG_WARN(TAG, "reboot command failed, stopping app");
        }
        app_context_request_stop(ctx);
    }
    return rc == 0 ? 0 : -1;
}

/* 供命令行 -reset 调用：无需运行中的 app_context，直接重置配置文件和 wpa 文件 */
int platform_service_cli_factory_reset(const char *config_path)
{
    app_config_t old_cfg, fresh;
    int rc = 0;

    app_config_set_defaults(&old_cfg);
    if (config_path && config_path[0])
        (void)app_config_load(&old_cfg, config_path);  /* 失败（文件不存在）则保留默认值 */

    fprintf(stdout, "[factory_reset] 清除 WiFi 配置: %s\n", old_cfg.wpa_config_path);
    if (reset_wpa_file(old_cfg.wpa_config_path) != 0) {
        fprintf(stderr, "[factory_reset] 警告: 无法重置 wpa 文件\n");
        rc = -1;
    }

    app_config_set_defaults(&fresh);
    if (config_path && config_path[0]) {
        fprintf(stdout, "[factory_reset] 重置应用配置: %s\n", config_path);
        unlink(config_path);  /* 删后重建，避免残留旧键 */
        if (app_config_save(&fresh, config_path) != 0) {
            fprintf(stderr, "[factory_reset] 警告: 无法保存默认配置\n");
            rc = -1;
        }
    }

    /* 清除 OTA 状态文件、下载等中文件以及旧版备份 */
    fprintf(stdout, "[factory_reset] 清除 OTA 文件\n");
    unlink(old_cfg.ota_state_path);
    unlink("/system/bin/camera_app.new");
    unlink("/system/bin/camera_app.bak");
    sync();
    fprintf(stdout, "[factory_reset] 完成，请重启设备。\n");
    return rc;
}

static void factory_button_init(app_context_t *ctx, factory_button_state_t *button)
{
    int gpio;
    if (!button) return;
    button->fd = -1;
    button->pressed_ms = 0;
    button->fired = 0;
    button->warned = 0;
    if (!ctx || !ctx->config.button_enabled) return;
    gpio = ctx->config.factory_reset_gpio;
    if (gpio < 0) return;
    if (gpio_export(gpio) != 0) {
        LOG_WARN(TAG, "gpio_export(%d) failed: %s", gpio, strerror(errno));
    }
    if (gpio_set_direction_in(gpio) != 0) {
        LOG_WARN(TAG, "gpio%d direction in failed: %s", gpio, strerror(errno));
    }
    button->fd = gpio_open_value(gpio);
    if (button->fd < 0) {
        LOG_ERROR(TAG, "open gpio%d/value failed: %s", gpio, strerror(errno));
        return;
    }
    LOG_INFO(TAG, "恢复出厂按键已启用 gpio=%d active_low=1 hold=%dms", gpio,
             ctx->config.factory_reset_hold_ms > 0 ? ctx->config.factory_reset_hold_ms : 5000);
}

static void factory_button_close(factory_button_state_t *button)
{
    if (!button) return;
    if (button->fd >= 0) close(button->fd);
    button->fd = -1;
}

static void factory_button_poll(app_context_t *ctx, factory_button_state_t *button)
{
    int value;
    int pressed;
    int hold_ms;
    if (!ctx || !button || button->fd < 0 || !ctx->config.button_enabled) return;
    value = gpio_read_value(button->fd);
    if (value < 0) {
        if (!button->warned) {
            button->warned = 1;
            LOG_WARN(TAG, "factory reset gpio read failed");
        }
        return;
    }
    pressed = value == 0;
    hold_ms = ctx->config.factory_reset_hold_ms > 0 ? ctx->config.factory_reset_hold_ms : 5000;
    if (pressed) {
        button->pressed_ms += BUTTON_POLL_MS;
        if (!button->fired && button->pressed_ms >= hold_ms) {
            button->fired = 1;
            LOG_WARN(TAG, "factory reset long press detected gpio=%d hold=%dms",
                     ctx->config.factory_reset_gpio, button->pressed_ms);
            perform_factory_reset(ctx, "button", 1);
        }
    } else {
        button->pressed_ms = 0;
        button->fired = 0;
    }
}

int platform_service_request_wifi_bringup(app_context_t *ctx, const char *source)
{
    const char *error = NULL;
    int rc = 0;
    int builtin = 1;
    char iface[APP_TEXT_SMALL];
    char wpa_config[APP_PATH_MAX];
    char esc_iface[APP_TEXT_SMALL * 2];
    char esc_wpa[APP_PATH_MAX * 2];

    if (!ctx) return -1;
    snprintf(iface, sizeof(iface), "%s", ctx->config.wifi_interface);
    snprintf(wpa_config, sizeof(wpa_config), "%s", ctx->config.wpa_config_path);
    app_json_escape(iface, esc_iface, sizeof(esc_iface));
    app_json_escape(wpa_config, esc_wpa, sizeof(esc_wpa));

    if (!ctx->config.wifi_bringup_enabled) {
        app_publish_eventf(ctx,
            "{\"type\":\"wifi_status\",\"ok\":false,\"action\":\"start\",\"source\":\"%s\",\"enabled\":false,\"interface\":\"%s\"}",
            source ? source : "command", esc_iface);
        return -1;
    }
    if (!arg_is_safe(iface) || !arg_is_safe(wpa_config)) {
        app_publish_eventf(ctx,
            "{\"type\":\"wifi_status\",\"ok\":false,\"action\":\"start\",\"source\":\"%s\",\"error\":\"invalid wifi argument\"}",
            source ? source : "command");
        return -1;
    }

    if (process_is_running("wpa_supplicant") && interface_has_ipv4(iface)) {
        ctx->network_ready = 1;
        app_publish_eventf(ctx,
            "{\"type\":\"wifi_status\",\"ok\":true,\"action\":\"already_connected\",\"source\":\"%s\",\"enabled\":true,\"builtin\":true,\"interface\":\"%s\",\"wpa_config_path\":\"%s\"}",
            source ? source : "command", esc_iface, esc_wpa);
        return 0;
    }

    voice_service_request(ctx, "wifi_connecting", NULL);
    if (ctx->config.wifi_start_cmd[0]) {
        builtin = 0;
        rc = run_shell_command(ctx->config.wifi_start_cmd);
        if (rc != 0) error = "wifi_start_cmd failed";
    } else if (access(wpa_config, R_OK) != 0) {
        rc = -1;
        error = "wpa config missing";
    } else if (wait_for_interface(iface, 30) != 0) {
        rc = -1;
        error = "interface not found";
    } else if (run_ifconfig_up(iface) != 0) {
        rc = -1;
        error = "ifconfig up failed";
    } else {
        if (process_is_running("wpa_supplicant")) {
            LOG_INFO(TAG, "wpa_supplicant 已在运行");
        } else if (run_wpa_supplicant(iface, wpa_config) != 0) {
            rc = -1;
            error = "wpa_supplicant failed";
        }
        if (!error && wait_for_interface_running(iface, 30) != 0 && !interface_has_ipv4(iface)) {
            rc = -1;
            error = "wifi associate timeout";
        }
        if (!error && !interface_has_ipv4(iface) && run_udhcpc(iface, 20) != 0 && !interface_has_ipv4(iface)) {
            rc = -1;
            error = "udhcpc failed";
        }
    }

    if (error && process_is_running("wpa_supplicant") && interface_has_ipv4(iface)) {
        rc = 0;
        error = NULL;
    }

    voice_service_request(ctx, rc == 0 ? "wifi_connected" : "wifi_failed", NULL);
    if (error) {
        app_publish_eventf(ctx,
            "{\"type\":\"wifi_status\",\"ok\":false,\"action\":\"start\",\"source\":\"%s\",\"enabled\":true,\"builtin\":%s,\"interface\":\"%s\",\"wpa_config_path\":\"%s\",\"error\":\"%s\"}",
            source ? source : "command", builtin ? "true" : "false", esc_iface, esc_wpa, error);
        return -1;
    }
    app_publish_eventf(ctx,
        "{\"type\":\"wifi_status\",\"ok\":true,\"action\":\"start\",\"source\":\"%s\",\"enabled\":true,\"builtin\":%s,\"interface\":\"%s\",\"wpa_config_path\":\"%s\"}",
        source ? source : "command", builtin ? "true" : "false", esc_iface, esc_wpa);
    return 0;
}

static int run_registration_post(app_context_t *ctx, const char *url)
{
    char post_data[256];
    char resp[512];
    int rc;

    snprintf(post_data, sizeof(post_data), "device_id=%s&firmware_version=%s&model=%s",
             ctx->config.device_id, ctx->config.firmware_version, ctx->config.device_model);
    LOG_INFO(TAG, "registration: POST %s", url);
    /* 应用内 mbedTLS HTTPS POST（busybox wget 不支持 TLS） */
    rc = ota_http_post(url, post_data, "application/x-www-form-urlencoded",
                       resp, sizeof(resp));
    LOG_INFO(TAG, "registration: POST rc=%d%s%s", rc,
             resp[0] ? " resp=" : "", resp);
    return rc;
}

/* ===== 扫码绑定（prebind） ===== */

/* 从 provision_extra.txt 读取 prebind_code=xxx */
static int read_prebind_code(char *out, size_t out_len)
{
    FILE *fp = fopen(PROVISION_EXTRA_PATH, "r");
    char line[512];
    if (!fp) return -1;
    while (fgets(line, sizeof(line), fp)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (strncmp(p, "prebind_code=", 13) == 0) {
            char *v = p + 13;
            size_t n = strcspn(v, "\r\n");
            if (n >= out_len) n = out_len - 1;
            memcpy(out, v, n);
            out[n] = '\0';
            fclose(fp);
            LOG_INFO(TAG, "prebind: 读到待绑定码 code=\"%s\"", out);
            return 0;
        }
    }
    fclose(fp);
    LOG_INFO(TAG, "prebind: %s 无 prebind_code（未扫码或已绑定）",
             PROVISION_EXTRA_PATH);
    return -1;
}

/* 绑定成功后清除 prebind_code 记录（避免重复绑定） */
static void clear_prebind_code(void)
{
    FILE *fp = fopen(PROVISION_EXTRA_PATH, "r");
    char tmp[APP_TEXT_MEDIUM];
    FILE *fout;
    char line[512];
    if (!fp) return;
    snprintf(tmp, sizeof(tmp), "%s.tmp", PROVISION_EXTRA_PATH);
    fout = fopen(tmp, "w");
    if (!fout) { fclose(fp); return; }
    while (fgets(line, sizeof(line), fp)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (strncmp(p, "prebind_code=", 13) == 0) continue;
        fputs(line, fout);
    }
    fclose(fp);
    if (fclose(fout) != 0) {
        unlink(tmp);
        LOG_WARN(TAG, "prebind: 清除 prebind_code 时写 %s 失败", tmp);
        return;
    }
    rename(tmp, PROVISION_EXTRA_PATH);
    sync();
    LOG_INFO(TAG, "prebind: 绑定成功，已清除 %s 中的 prebind_code",
             PROVISION_EXTRA_PATH);
}

/* POST JSON 到绑定接口: {"device_no","prebind_code","model_code","version"}
 * HTTP 通道（对接文档 1.3，备选）——应用内 mbedTLS HTTPS（busybox wget 无 SSL）。 */
static int run_bind_post(app_context_t *ctx, const char *prebind_code)
{
    char post_data[512];
    char esc_no[256], esc_code[256], esc_model[128], esc_ver[128];
    char resp[1024];
    int rc;

    app_json_escape(ctx->config.device_id[0] ? ctx->config.device_id : "camera_app",
                    esc_no, sizeof(esc_no));
    app_json_escape(prebind_code, esc_code, sizeof(esc_code));
    app_json_escape(ctx->config.model_code[0] ? ctx->config.model_code : "camera_one",
                    esc_model, sizeof(esc_model));
    app_json_escape(ctx->config.firmware_version, esc_ver, sizeof(esc_ver));
    snprintf(post_data, sizeof(post_data),
             "{\"device_no\":\"%s\",\"prebind_code\":\"%s\",\"model_code\":\"%s\",\"version\":\"%s\"}",
             esc_no, esc_code, esc_model, esc_ver);
    LOG_INFO(TAG, "prebind: HTTP 通道 POST %s", ctx->config.bind_api_url);
    LOG_INFO(TAG, "prebind: body=%s", post_data);

    rc = ota_http_post(ctx->config.bind_api_url, post_data,
                       "application/json", resp, sizeof(resp));
    LOG_INFO(TAG, "prebind: HTTPS POST rc=%d", rc);
    if (resp[0])
        LOG_INFO(TAG, "prebind: 服务器响应: %.512s", resp);
    else
        LOG_WARN(TAG, "prebind: 无响应输出 (rc=%d)", rc);
    return rc;
}

/* MQTT 通道绑定（对接文档 4.6，推荐）：
 * 发布 {"type":"camera_bind",device_no,prebind_code,model_code,version}
 * 到 device/{device_no}/event，QoS=1；复用已建立的 MQTT 连接，无需 HTTPS。 */
static int publish_camera_bind(app_context_t *ctx, const char *prebind_code)
{
    char esc_no[256], esc_code[256], esc_model[128], esc_ver[128];
    char json[640];
    int rc;

    app_json_escape(ctx->config.device_id[0] ? ctx->config.device_id : "camera_app",
                    esc_no, sizeof(esc_no));
    app_json_escape(prebind_code, esc_code, sizeof(esc_code));
    app_json_escape(ctx->config.model_code[0] ? ctx->config.model_code : "camera_one",
                    esc_model, sizeof(esc_model));
    app_json_escape(ctx->config.firmware_version, esc_ver, sizeof(esc_ver));
    snprintf(json, sizeof(json),
             "{\"type\":\"camera_bind\",\"device_no\":\"%s\",\"prebind_code\":\"%s\",\"model_code\":\"%s\",\"version\":\"%s\"}",
             esc_no, esc_code, esc_model, esc_ver);
    LOG_INFO(TAG, "prebind: MQTT 通道 camera_bind -> %s", json);
    rc = mqtt_adapter_publish_event_qos(json, 1);   /* QoS=1 */
    LOG_INFO(TAG, "prebind: camera_bind 发布 rc=%d", rc);
    return rc;
}

int platform_service_request_bind(app_context_t *ctx, const char *source)
{
    char code[64];
    int mqtt_rc = -1, http_rc = -1;
    int ok;

    LOG_INFO(TAG, "prebind: 请求绑定 (source=%s)", source ? source : "command");

    if (read_prebind_code(code, sizeof(code)) != 0) {
        /* 无待绑定码：未扫码或已绑定。每次 MQTT 连接（含重连）都会走到这里，
         * 属正常情况，用 DEBUG 级别避免每次重连刷屏 */
        LOG_DEBUG(TAG, "prebind: 无待绑定码（未扫码或已绑定），跳过绑定请求");
        return 0;
    }

    /* 通道1（推荐）：MQTT 通道 camera_bind —— 复用已建立的 MQTT 连接，无需 HTTPS */
    if (mqtt_adapter_is_connected())
        mqtt_rc = publish_camera_bind(ctx, code);
    else
        LOG_WARN(TAG, "prebind: MQTT 未连接，跳过 MQTT 绑定通道");

    /* 通道2（备选）：HTTP 通道 POST bind（需 bind_api_url；mbedTLS 支持 https） */
    if (ctx->config.bind_api_url[0])
        http_rc = run_bind_post(ctx, code);
    else
        LOG_INFO(TAG, "prebind: bind_api_url 未配置，跳过 HTTP 绑定通道");

    ok = (mqtt_rc == 0 || http_rc == 0);
    LOG_INFO(TAG, "prebind: 绑定结果 %s (mqtt通道=%d http通道=%d)",
             ok ? "成功" : "失败", mqtt_rc, http_rc);
    if (ok) clear_prebind_code();
    return app_publish_eventf(ctx,
        "{\"type\":\"bind_status\",\"ok\":%s,\"source\":\"%s\"}",
        ok ? "true" : "false", source ? source : "command");
}

static int request_time_sync(app_context_t *ctx, const char *source)
{
    int rc;
    char server[APP_TEXT_MEDIUM];
    char esc_server[APP_TEXT_MEDIUM * 2];

    pthread_mutex_lock(&ctx->lock);
    snprintf(server, sizeof(server), "%s", ctx->config.ntp_server);
    pthread_mutex_unlock(&ctx->lock);

    app_json_escape(server, esc_server, sizeof(esc_server));
    if (!ctx->config.time_sync_enabled) {
        return app_publish_eventf(ctx,
            "{\"type\":\"time_sync_status\",\"ok\":false,\"source\":\"%s\",\"enabled\":false}",
            source ? source : "command");
    }
    rc = run_time_sync_tool(server);
    return app_publish_eventf(ctx,
        "{\"type\":\"time_sync_status\",\"ok\":%s,\"source\":\"%s\",\"server\":\"%s\"}",
        rc == 0 ? "true" : "false", source ? source : "command", esc_server);
}

int platform_service_request_time_sync(app_context_t *ctx, const char *source)
{
    return request_time_sync(ctx, source);
}

int platform_service_request_registration(app_context_t *ctx, const char *source)
{
    char url[APP_TEXT_LARGE];
    char resolved[APP_TEXT_LARGE];
    char esc_url[APP_TEXT_LARGE * 2];
    int rc;

    if (!ctx->config.device_registration_enabled || !ctx->config.device_registration_url[0]) {
        return app_publish_eventf(ctx,
            "{\"type\":\"device_registration_status\",\"ok\":true,\"enabled\":false,\"source\":\"%s\"}",
            source ? source : "command");
    }
    snprintf(url, sizeof(url), "%s", ctx->config.device_registration_url);
    if (app_expand_device_id(url, ctx->config.device_id, resolved, sizeof(resolved)) != 0 ||
        !app_is_http_url(resolved)) {
        return app_publish_eventf(ctx,
            "{\"type\":\"device_registration_status\",\"ok\":false,\"source\":\"%s\",\"error\":\"invalid registration url\"}",
            source ? source : "command");
    }
    app_json_escape(resolved, esc_url, sizeof(esc_url));
    rc = run_registration_post(ctx, resolved);
    return app_publish_eventf(ctx,
        "{\"type\":\"device_registration_status\",\"ok\":%s,\"source\":\"%s\",\"url\":\"%s\"}",
        rc == 0 ? "true" : "false", source ? source : "command", esc_url);
}

int platform_service_handle_uart_down(app_context_t *ctx, const unsigned char *data, size_t len)
{
    int fd;
    ssize_t written;
    if (!ctx || !data) return -1;
    if (!ctx->config.uart_enabled) {
        return app_publish_eventf(ctx,
            "{\"type\":\"uart_status\",\"ok\":false,\"direction\":\"down\",\"enabled\":false,\"bytes\":%lu}",
            (unsigned long)len);
    }
    fd = open_uart_device(ctx, 1);
    if (fd < 0) {
        char esc_dev[APP_PATH_MAX * 2];
        app_json_escape(ctx->config.uart_device, esc_dev, sizeof(esc_dev));
        return app_publish_eventf(ctx,
            "{\"type\":\"uart_status\",\"ok\":false,\"direction\":\"down\",\"device\":\"%s\",\"error\":\"open uart failed\"}",
            esc_dev);
    }
    written = write(fd, data, len);
    close(fd);
    return app_publish_eventf(ctx,
        "{\"type\":\"uart_status\",\"ok\":%s,\"direction\":\"down\",\"bytes\":%lu,\"written\":%ld}",
        written == (ssize_t)len ? "true" : "false", (unsigned long)len, (long)written);
}

static int handle_factory_reset(app_context_t *ctx, const char *json)
{
    int confirm = 0;
    int reboot_after_reset = 1;
    if (app_json_get_bool(json, "confirm", &confirm) <= 0 || !confirm) {
        return app_publish_eventf(ctx,
            "{\"type\":\"factory_reset_result\",\"ok\":false,\"error\":\"confirm=true required\"}");
    }
    app_json_get_bool(json, "reboot", &reboot_after_reset);
    return perform_factory_reset(ctx, "command", reboot_after_reset);
}

static int handle_wifi_command(app_context_t *ctx, const char *json)
{
    char action[APP_TEXT_SMALL];
    int rc = 0;
    if (app_json_get_string(json, "action", action, sizeof(action)) <= 0) {
        snprintf(action, sizeof(action), "%s", "status");
    }
    if (strcmp(action, "start") == 0) {
        return platform_service_request_wifi_bringup(ctx, "command");
    }
    if (strcmp(action, "stop") == 0) {
        run_killall_quiet("udhcpc");
        run_killall_quiet("wpa_supplicant");
    }
    return app_publish_eventf(ctx,
        "{\"type\":\"wifi_status\",\"ok\":%s,\"action\":\"%s\",\"enabled\":%s,\"interface\":\"%s\"}",
        rc == 0 ? "true" : "false", action,
        ctx->config.wifi_bringup_enabled ? "true" : "false", ctx->config.wifi_interface);
}

/* ====== LED 控制 ====== */

static int led_current_gpio = -1;

static int led_init(int gpio)
{
    char path[64];
    int fd, retry;

    if (gpio < 0) return -1;
    if (led_current_gpio == gpio) return 0;  /* 已初始化同一个 GPIO */

    if (gpio_export(gpio) != 0) {
        LOG_ERROR(TAG, "led gpio_export(%d) failed", gpio);
        return -1;
    }

    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/direction", gpio);
    for (fd = -1, retry = 0; fd < 0 && retry < 5; retry++) {
        fd = open(path, O_WRONLY);
        if (fd < 0) usleep(10000);
    }
    if (fd < 0) {
        LOG_ERROR(TAG, "led open direction failed: %s", strerror(errno));
        return -1;
    }
    write_str_file(path, "out");
    close(fd);

    /* ensure active_low = 0 */
    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/active_low", gpio);
    write_str_file(path, "0");

    led_current_gpio = gpio;
    return 0;
}

static int led_set_state(int gpio, int on)
{
    char path[64];
    if (led_init(gpio) != 0) return -1;
    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/value", gpio);
    return write_str_file(path, on ? "1" : "0");
}

static int led_toggle(int gpio)
{
    char path[64];
    char value = 0;
    int fd;
    if (led_init(gpio) != 0) return -1;
    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/value", gpio);
    fd = open(path, O_RDWR);
    if (fd < 0) return -1;
    if (read(fd, &value, 1) != 1) { close(fd); return -1; }
    if (lseek(fd, 0, SEEK_SET) < 0) { close(fd); return -1; }
    int r = write(fd, value == '1' ? "0" : "1", 1);
    close(fd);
    return r == 1 ? 0 : -1;
}

static int handle_led_command(app_context_t *ctx, const char *json)
{
    char state[APP_TEXT_SMALL];
    int gpio = ctx->config.led_gpio;

    if (gpio < 0) {
        return app_publish_eventf(ctx,
            "{\"type\":\"led_status\",\"ok\":false,\"error\":\"led_gpio not configured\"}");
    }

    if (app_json_get_string(json, "state", state, sizeof(state)) <= 0) {
        return app_publish_eventf(ctx,
            "{\"type\":\"led_status\",\"ok\":false,\"error\":\"missing state (on/off/toggle)\"}");
    }

    if (strcmp(state, "on") == 0) {
        if (led_set_state(gpio, 1) != 0) {
            return app_publish_eventf(ctx,
                "{\"type\":\"led_status\",\"ok\":false,\"error\":\"gpio write failed\"}");
        }
    } else if (strcmp(state, "off") == 0) {
        if (led_set_state(gpio, 0) != 0) {
            return app_publish_eventf(ctx,
                "{\"type\":\"led_status\",\"ok\":false,\"error\":\"gpio write failed\"}");
        }
    } else if (strcmp(state, "toggle") == 0) {
        if (led_toggle(gpio) != 0) {
            return app_publish_eventf(ctx,
                "{\"type\":\"led_status\",\"ok\":false,\"error\":\"gpio toggle failed\"}");
        }
    } else {
        char esc_state[APP_TEXT_SMALL * 2];
        app_json_escape(state, esc_state, sizeof(esc_state));
        return app_publish_eventf(ctx,
            "{\"type\":\"led_status\",\"ok\":false,\"error\":\"state must be on/off/toggle\",\"got\":\"%s\"}",
            esc_state);
    }

    return app_publish_eventf(ctx,
        "{\"type\":\"led_status\",\"ok\":true,\"gpio\":%d,\"state\":\"%s\"}",
        gpio, state);
}

int platform_service_handle_command(app_context_t *ctx, const char *type, const char *json)
{
    char text[APP_TEXT_LARGE];
    if (!ctx || !type || !json) return -1;

    if (strcmp(type, "time_sync") == 0) {
        return request_time_sync(ctx, "command");
    }
    if (strcmp(type, "register_device") == 0 || strcmp(type, "device_register") == 0) {
        if (app_json_get_string(json, "url", text, sizeof(text)) > 0) {
            if (!app_is_http_url(text)) {
                return app_publish_eventf(ctx,
                    "{\"type\":\"device_registration_status\",\"ok\":false,\"error\":\"url must be http or https\"}");
            }
            snprintf(ctx->config.device_registration_url, sizeof(ctx->config.device_registration_url), "%s", text);
            ctx->config.device_registration_enabled = 1;
            app_config_save(&ctx->config, ctx->config_path);
        }
        return platform_service_request_registration(ctx, "command");
    }
    if (strcmp(type, "uart") == 0) {
        if (app_json_get_string(json, "data", text, sizeof(text)) <= 0) {
            return app_publish_eventf(ctx,
                "{\"type\":\"uart_status\",\"ok\":false,\"error\":\"missing data\"}");
        }
        return platform_service_handle_uart_down(ctx, (const unsigned char *)text, strlen(text));
    }
    if (strcmp(type, "factory_reset") == 0) {
        return handle_factory_reset(ctx, json);
    }
    if (strcmp(type, "wifi") == 0 || strcmp(type, "wifi_bringup") == 0) {
        return handle_wifi_command(ctx, json);
    }
    if (strcmp(type, "led") == 0) {
        return handle_led_command(ctx, json);
    }
    {
        char esc_type[APP_TEXT_MEDIUM * 2];
        app_json_escape(type, esc_type, sizeof(esc_type));
        return app_publish_eventf(ctx,
            "{\"type\":\"platform_status\",\"ok\":false,\"error\":\"unknown platform command\",\"command\":\"%s\"}",
            esc_type);
    }
}

static void *platform_thread(void *arg)
{
    app_context_t *ctx = (app_context_t *)arg;
    factory_button_state_t button;
    int uart_fd = -1;
    int reported_uart_error = 0;

    if (ctx->config.timezone[0]) {
        setenv("TZ", ctx->config.timezone, 1);
        tzset();
    }

    app_publish_eventf(ctx,
        "{\"type\":\"platform_status\",\"ok\":true,\"stage\":\"ready\",\"wifi\":%s,\"time_sync\":%s,\"registration\":%s,\"uart\":%s,\"button\":%s}",
        ctx->config.wifi_bringup_enabled ? "true" : "false",
        ctx->config.time_sync_enabled ? "true" : "false",
        ctx->config.device_registration_enabled ? "true" : "false",
        ctx->config.uart_enabled ? "true" : "false",
        ctx->config.button_enabled ? "true" : "false");

    factory_button_init(ctx, &button);

    while (!ctx->stop_requested && ctx->platform.active) {
        factory_button_poll(ctx, &button);
        if (!ctx->network_ready || !ctx->config.uart_enabled) {
            usleep(BUTTON_POLL_MS * 1000);
            continue;
        }
        if (uart_fd < 0) {
            uart_fd = open_uart_device(ctx, 0);
            if (uart_fd < 0) {
                if (!reported_uart_error) {
                    reported_uart_error = 1;
                    app_publish_eventf(ctx,
                        "{\"type\":\"uart_status\",\"ok\":false,\"stage\":\"open\",\"device\":\"%s\",\"error\":\"open uart failed\"}",
                        ctx->config.uart_device);
                }
                sleep(3);
                continue;
            }
            reported_uart_error = 0;
            app_publish_eventf(ctx,
                "{\"type\":\"uart_status\",\"ok\":true,\"stage\":\"open\",\"device\":\"%s\",\"baudrate\":%d}",
                ctx->config.uart_device, ctx->config.uart_baudrate);
        }
        {
            fd_set rfds;
            struct timeval tv;
            int rc;
            unsigned char buf[512];
            FD_ZERO(&rfds);
            FD_SET(uart_fd, &rfds);
            tv.tv_sec = 0;
            tv.tv_usec = BUTTON_POLL_MS * 1000;
            rc = select(uart_fd + 1, &rfds, NULL, NULL, &tv);
            if (rc > 0 && FD_ISSET(uart_fd, &rfds)) {
                ssize_t n = read(uart_fd, buf, sizeof(buf));
                if (n > 0) {
                    mqtt_adapter_publish_uart(buf, (size_t)n);
                    app_publish_eventf(ctx,
                        "{\"type\":\"uart_status\",\"ok\":true,\"direction\":\"up\",\"bytes\":%ld}",
                        (long)n);
                } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    close(uart_fd);
                    uart_fd = -1;
                }
            } else if (rc < 0 && errno != EINTR) {
                close(uart_fd);
                uart_fd = -1;
            }
        }
    }
    if (uart_fd >= 0) close(uart_fd);
    factory_button_close(&button);
    return NULL;
}

int platform_service_start(app_context_t *ctx)
{
    ctx->platform.active = 1;
    if (pthread_create(&ctx->platform.thread, NULL, platform_thread, ctx) != 0) {
        ctx->platform.active = 0;
        return -1;
    }
    return 0;
}

void platform_service_stop(app_context_t *ctx)
{
    if (!ctx->platform.active) return;
    ctx->platform.active = 0;
    pthread_join(ctx->platform.thread, NULL);
}
