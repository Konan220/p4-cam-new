#define _GNU_SOURCE

#include "firmware_version.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_APP_PATH    "/system/bin/camera_app"
#define DEFAULT_NEW_PATH    "/system/bin/camera_app.new"
#define DEFAULT_BACKUP_PATH "/system/bin/camera_app.backup"
#define DEFAULT_CONF_PATH   "/system/bin/app.conf"
#define DEFAULT_STATE_PATH  "/system/bin/camera_ota_state"
#define DEFAULT_WIFI_IFACE  "wlan0"
#define DEFAULT_WPA_PATH    "/system/bin/wpa_supplicant.conf"
#define MAX_DOWNLOAD_RETRIES 3

typedef struct {
    char device_id[64];
    char wifi_interface[64];
    char wpa_config_path[256];
    char wifi_start_cmd[512];
    char ota_state_path[256];
    int ota_reboot_after_success;
} ota_config_t;

typedef struct {
    char url[512];
    char sha256[80];
    long long expected_size;
    int reboot_after_success;
} ota_job_t;

static char *trim(char *text)
{
    char *end;
    while (*text && isspace((unsigned char)*text)) text++;
    end = text + strlen(text);
    while (end > text && isspace((unsigned char)end[-1])) end--;
    *end = '\0';
    return text;
}

static void copy_text(char *dst, size_t dst_len, const char *src)
{
    if (!dst || dst_len == 0) return;
    snprintf(dst, dst_len, "%s", src ? src : "");
}

static void set_defaults(ota_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    copy_text(cfg->device_id, sizeof(cfg->device_id), "T32_CAM_DEVICE");
    copy_text(cfg->wifi_interface, sizeof(cfg->wifi_interface), DEFAULT_WIFI_IFACE);
    copy_text(cfg->wpa_config_path, sizeof(cfg->wpa_config_path), DEFAULT_WPA_PATH);
    copy_text(cfg->ota_state_path, sizeof(cfg->ota_state_path), DEFAULT_STATE_PATH);
    cfg->ota_reboot_after_success = 1;
}

static void set_config_key(ota_config_t *cfg, const char *key, const char *value)
{
    if (strcmp(key, "device_id") == 0) copy_text(cfg->device_id, sizeof(cfg->device_id), value);
    else if (strcmp(key, "wifi_interface") == 0) copy_text(cfg->wifi_interface, sizeof(cfg->wifi_interface), value);
    else if (strcmp(key, "wpa_config_path") == 0) copy_text(cfg->wpa_config_path, sizeof(cfg->wpa_config_path), value);
    else if (strcmp(key, "wifi_start_cmd") == 0) copy_text(cfg->wifi_start_cmd, sizeof(cfg->wifi_start_cmd), value);
    else if (strcmp(key, "ota_state_path") == 0) copy_text(cfg->ota_state_path, sizeof(cfg->ota_state_path), value);
    else if (strcmp(key, "ota_reboot_after_success") == 0) cfg->ota_reboot_after_success = atoi(value);
}

static void load_config(ota_config_t *cfg, const char *path)
{
    FILE *fp;
    char line[1024];
    set_defaults(cfg);
    fp = fopen(path && path[0] ? path : DEFAULT_CONF_PATH, "r");
    if (!fp) return;
    while (fgets(line, sizeof(line), fp)) {
        char *work = trim(line);
        char *eq;
        if (!work[0] || work[0] == '#') continue;
        eq = strchr(work, '=');
        if (!eq) continue;
        *eq = '\0';
        set_config_key(cfg, trim(work), trim(eq + 1));
    }
    fclose(fp);
}

static int make_job_path(const ota_config_t *cfg, char *out, size_t out_len)
{
    int n = snprintf(out, out_len, "%s.job", cfg->ota_state_path);
    return (n > 0 && n < (int)out_len) ? 0 : -1;
}

static int read_job(const ota_config_t *cfg, ota_job_t *job)
{
    FILE *fp;
    char path[320];
    char line[1024];
    memset(job, 0, sizeof(*job));
    job->reboot_after_success = cfg->ota_reboot_after_success;
    if (make_job_path(cfg, path, sizeof(path)) != 0) return -1;
    fp = fopen(path, "r");
    if (!fp) return -1;
    while (fgets(line, sizeof(line), fp)) {
        char *work = trim(line);
        char *eq;
        if (!work[0] || work[0] == '#') continue;
        eq = strchr(work, '=');
        if (!eq) continue;
        *eq = '\0';
        work = trim(work);
        eq = trim(eq + 1);
        if (strcmp(work, "url") == 0) copy_text(job->url, sizeof(job->url), eq);
        else if (strcmp(work, "sha256") == 0) copy_text(job->sha256, sizeof(job->sha256), eq);
        else if (strcmp(work, "expected_size") == 0) job->expected_size = atoll(eq);
        else if (strcmp(work, "reboot_after_success") == 0) job->reboot_after_success = atoi(eq);
    }
    fclose(fp);
    return job->url[0] ? 0 : -1;
}

static void write_state(const ota_config_t *cfg, const char *stage, int progress, const char *message)
{
    char tmp[320];
    FILE *fp;
    snprintf(tmp, sizeof(tmp), "%s.tmp", cfg->ota_state_path);
    fp = fopen(tmp, "w");
    if (!fp) return;
    fprintf(fp, "stage=%s\nprogress=%d\nmessage=%s\nversion=%s\n",
            stage, progress, message ? message : "", CARMEN_FIRMWARE_VERSION);
    fclose(fp);
    rename(tmp, cfg->ota_state_path);
    sync();
}

static int run_wait(char *const argv[])
{
    pid_t pid = fork();
    int status;
    if (pid < 0) return -1;
    if (pid == 0) {
        int null_fd = open("/dev/null", O_RDWR);
        if (null_fd >= 0) {
            dup2(null_fd, STDOUT_FILENO);
            dup2(null_fd, STDERR_FILENO);
            if (null_fd > STDERR_FILENO) close(null_fd);
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    if (waitpid(pid, &status, 0) < 0) return -1;
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

static int run_shell(const char *cmd)
{
    int rc;
    if (!cmd || !cmd[0]) return 0;
    rc = system(cmd);
    return (rc != -1 && WIFEXITED(rc) && WEXITSTATUS(rc) == 0) ? 0 : -1;
}

static int network_ready(const char *iface)
{
    char cmd[192];
    snprintf(cmd, sizeof(cmd), "ifconfig %s 2>/dev/null | grep -q 'inet '", iface);
    return system(cmd) == 0;
}

static int bringup_wifi(const ota_config_t *cfg)
{
    char *ifconfig_up[] = { "ifconfig", (char *)cfg->wifi_interface, "up", NULL };
    char *wpa[] = { "/system/bin/wpa_supplicant", "-i", (char *)cfg->wifi_interface, "-Dnl80211", "-c", (char *)cfg->wpa_config_path, "-B", NULL };
    char *udhcpc[] = { "udhcpc", "-i", (char *)cfg->wifi_interface, "-q", "-t", "5", "-T", "20", NULL };
    int elapsed;
    if (network_ready(cfg->wifi_interface) && system("pidof wpa_supplicant >/dev/null 2>&1") == 0) return 0;
    if (cfg->wifi_start_cmd[0]) return run_shell(cfg->wifi_start_cmd);
    for (elapsed = 0; elapsed < 30; elapsed++) {
        char *probe[] = { "ifconfig", (char *)cfg->wifi_interface, NULL };
        if (run_wait(probe) == 0) break;
        sleep(1);
    }
    run_wait(ifconfig_up);
    run_wait(wpa);
    return run_wait(udhcpc);
}

static int download_firmware(const char *url)
{
    char *wget_args[] = { "wget", "-q", "-O", DEFAULT_NEW_PATH, "--timeout=30", (char *)url, NULL };
    char *busybox_wget_args[] = { "busybox", "wget", "-q", "-O", DEFAULT_NEW_PATH, "--timeout=30", (char *)url, NULL };
    unlink(DEFAULT_NEW_PATH);
    if (run_wait(wget_args) == 0) return 0;
    return run_wait(busybox_wget_args);
}

/* 内置重试：最多 MAX_DOWNLOAD_RETRIES 次，每次间隔 5 秒 */
static int download_firmware_with_retry(const char *url)
{
    int attempt;
    for (attempt = 0; attempt < MAX_DOWNLOAD_RETRIES; attempt++) {
        if (attempt > 0) sleep(5);
        if (download_firmware(url) == 0) return 0;
    }
    return -1;
}

/* 将 src 安全写入 dst（临时文件再 rename，防止写入中断） */
static int copy_file(const char *src, const char *dst)
{
    char tmp[320];
    FILE *in, *out;
    char buf[4096];
    size_t n;
    struct stat st;
    int rc = -1;

    in = fopen(src, "rb");
    if (!in) return -1;
    snprintf(tmp, sizeof(tmp), "%s.tmp", dst);
    out = fopen(tmp, "wb");
    if (!out) { fclose(in); return -1; }
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) goto fail;
    }
    if (ferror(in)) goto fail;
    if (fflush(out) != 0 || fclose(out) != 0) { out = NULL; goto fail; }
    out = NULL;
    fclose(in); in = NULL;
    if (stat(src, &st) == 0) chmod(tmp, st.st_mode & 0777);
    else chmod(tmp, 0755);
    if (rename(tmp, dst) != 0) { unlink(tmp); return -1; }
    return 0;
fail:
    if (out) fclose(out);
    if (in)  fclose(in);
    unlink(tmp);
    return rc;
}

static int read_state_stage_from_path(const char *path, char *stage, size_t len)
{
    FILE *fp;
    char line[256];
    if (!stage || len == 0) return -1;
    stage[0] = '\0';
    fp = fopen(path, "r");
    if (!fp) return -1;
    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "stage=", 6) == 0) {
            snprintf(stage, len, "%s", line + 6);
            stage[strcspn(stage, "\r\n")] = '\0';
            fclose(fp);
            return 0;
        }
    }
    fclose(fp);
    return -1;
}

static long long file_size(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return -1;
    return (long long)st.st_size;
}

static int sha256_matches(const char *path, const char *expected)
{
    char cmd[512];
    char line[256];
    FILE *fp;
    if (!expected || !expected[0]) return 1;
    snprintf(cmd, sizeof(cmd), "sha256sum %s 2>/dev/null", path);
    fp = popen(cmd, "r");
    if (!fp) return 0;
    if (!fgets(line, sizeof(line), fp)) {
        pclose(fp);
        return 0;
    }
    pclose(fp);
    return strncasecmp(line, expected, 64) == 0;
}

static void wait_owner_exit(pid_t owner)
{
    int i;
    if (owner <= 1) return;
    for (i = 0; i < 60; i++) {
        if (kill(owner, 0) != 0 && errno == ESRCH) return;
        sleep(1);
    }
}

int main(int argc, char **argv)
{
    ota_config_t cfg;
    ota_job_t job;
    char job_path[320];
    char stage[64];
    pid_t owner = 0;

    if (argc > 1 && strcmp(argv[1], "--version") == 0) {
        puts(CARMEN_FIRMWARE_VERSION);
        return 0;
    }
    if (argc > 1) owner = (pid_t)atoi(argv[1]);

    load_config(&cfg, argc > 2 ? argv[2] : DEFAULT_CONF_PATH);
    if (make_job_path(&cfg, job_path, sizeof(job_path)) != 0) {
        write_state(&cfg, "failed", 1, "bad_state_path");
        return 1;
    }

    /* ── 断电抢救：上次 OTA 在 installing 阶段中断 → 恢复备份 ── */
    if (read_state_stage_from_path(cfg.ota_state_path, stage, sizeof(stage)) == 0 &&
        strcmp(stage, "installing") == 0) {
        write_state(&cfg, "rescuing", 0, "interrupted_install_detected");
        if (access(DEFAULT_BACKUP_PATH, F_OK) == 0 &&
            copy_file(DEFAULT_BACKUP_PATH, DEFAULT_APP_PATH) == 0) {
            write_state(&cfg, "rescued", 0, "restored_from_backup");
        } else {
            write_state(&cfg, "rescue_failed", 0, "no_backup_or_copy_failed");
        }
        unlink(job_path);
        sync();
        return 7;
    }

    if (read_job(&cfg, &job) != 0) {
        write_state(&cfg, "failed", 1, "missing_job");
        return 1;
    }

    write_state(&cfg, "starting", 1, "camera_ota_started");
    wait_owner_exit(owner);

    write_state(&cfg, "network", 8, "bringing_up_wifi");
    if (bringup_wifi(&cfg) != 0) {
        write_state(&cfg, "failed", 10, "network_failed");
        return 2;
    }

    /* ── 带重试的下载（最多 MAX_DOWNLOAD_RETRIES 次，间隔 5 秒）── */
    write_state(&cfg, "downloading", 20, "downloading_firmware");
    if (download_firmware_with_retry(job.url) != 0) {
        write_state(&cfg, "failed", 30, "download_failed");
        return 3;
    }
    if (job.expected_size > 0 && file_size(DEFAULT_NEW_PATH) != job.expected_size) {
        unlink(DEFAULT_NEW_PATH);
        write_state(&cfg, "failed", 50, "size_mismatch");
        return 4;
    }
    write_state(&cfg, "verifying", 70, "verifying_firmware");
    if (!sha256_matches(DEFAULT_NEW_PATH, job.sha256)) {
        unlink(DEFAULT_NEW_PATH);
        write_state(&cfg, "failed", 75, "sha256_mismatch");
        return 5;
    }

    /* ── 安装前备份当前可执行文件（用于断电抢救）── */
    (void)copy_file(DEFAULT_APP_PATH, DEFAULT_BACKUP_PATH);

    write_state(&cfg, "installing", 90, "installing_firmware");
    chmod(DEFAULT_NEW_PATH, 0755);
    if (rename(DEFAULT_NEW_PATH, DEFAULT_APP_PATH) != 0) {
        /* rename 失败 → 立即尝试从备份恢复 */
        write_state(&cfg, "failed", 95, "install_failed");
        if (access(DEFAULT_BACKUP_PATH, F_OK) == 0)
            (void)copy_file(DEFAULT_BACKUP_PATH, DEFAULT_APP_PATH);
        sync();
        return 6;
    }
    unlink(job_path);
    write_state(&cfg, "completed", 100, "ok");
    sync();
    if (job.reboot_after_success) {
        system("reboot");
    }
    return 0;
}