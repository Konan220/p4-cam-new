#include "core/services.h"
#include "core/events.h"
#include "core/log.h"
#include "core/util.h"
#include "voice/voice_assets.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef CAMERA_APP_HAVE_IMP_AUDIO
#include <imp/imp_audio.h>
#endif

#define TAG "VOICE"
#define VOICE_AO_DEV_ID 0
#define VOICE_AO_CHN_ID 0
#define VOICE_AO_VOL 80
#define VOICE_AO_GAIN 28
#define VOICE_AO_NUM_PER_FRM 320
#define VOICE_AO_FRM_NUM 4

#ifndef CAMERA_APP_HAVE_EMBEDDED_VOICE_ASSETS
#if defined(__GNUC__)
__attribute__((weak))
#endif
const app_voice_asset_t *voice_assets_get(size_t *count)
{
    if (count) *count = 0;
    return NULL;
}
#endif

static int path_is_safe(const char *path)
{
    const unsigned char *cursor = (const unsigned char *)path;
    if (!path || !path[0]) return 0;
    while (*cursor) {
        if ((*cursor >= 'a' && *cursor <= 'z') || (*cursor >= 'A' && *cursor <= 'Z') ||
            (*cursor >= '0' && *cursor <= '9') || *cursor == '/' || *cursor == '.' ||
            *cursor == '_' || *cursor == '-') {
            cursor++;
            continue;
        }
        return 0;
    }
    return 1;
}

static int ends_with(const char *text, const char *suffix)
{
    size_t text_len;
    size_t suffix_len;
    if (!text || !suffix) return 0;
    text_len = strlen(text);
    suffix_len = strlen(suffix);
    if (suffix_len > text_len) return 0;
    return strcmp(text + text_len - suffix_len, suffix) == 0;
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

static int ensure_dir(const char *path)
{
    struct stat st;
    if (!path || !path[0]) return -1;
    if (stat(path, &st) == 0) return S_ISDIR(st.st_mode) ? 0 : -1;
    if (mkdir(path, 0755) != 0 && errno != EEXIST) return -1;
    return 0;
}

static int write_asset_file(const char *path, const unsigned char *data, size_t size)
{
    char tmp[APP_PATH_MAX + 8];
    int fd;
    size_t offset = 0;
    if (!path || !data || size == 0) return -1;
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp)) return -1;
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    while (offset < size) {
        ssize_t written = write(fd, data + offset, size - offset);
        if (written < 0) {
            if (errno == EINTR) continue;
            close(fd);
            unlink(tmp);
            return -1;
        }
        if (written == 0) {
            close(fd);
            unlink(tmp);
            return -1;
        }
        offset += (size_t)written;
    }
    fsync(fd);
    if (close(fd) != 0) {
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static int asset_known(const app_voice_asset_t *assets, size_t count, const char *name)
{
    size_t index;
    for (index = 0; index < count; index++) {
        if (assets[index].name && strcmp(assets[index].name, name) == 0) return 1;
    }
    return 0;
}

static void prune_unknown_pcm(const char *dir, const app_voice_asset_t *assets, size_t count)
{
    DIR *dp;
    struct dirent *entry;
    if (!dir || !assets) return;
    dp = opendir(dir);
    if (!dp) return;
    while ((entry = readdir(dp)) != NULL) {
        char path[APP_PATH_MAX];
        if (entry->d_name[0] == '.') continue;
        if (!ends_with(entry->d_name, ".pcm")) continue;
        if (asset_known(assets, count, entry->d_name)) continue;
        if (snprintf(path, sizeof(path), "%s/%s", dir, entry->d_name) < (int)sizeof(path)) {
            unlink(path);
        }
    }
    closedir(dp);
}

static int ensure_audio_assets(app_context_t *ctx)
{
    const app_voice_asset_t *assets;
    size_t count = 0;
    size_t index;
    int restored = 0;
    int errors = 0;

    assets = voice_assets_get(&count);
    if (!assets || count == 0) {
        LOG_WARN(TAG, "no embedded voice assets");
        return -1;
    }
    if (ensure_dir(ctx->config.voice_audio_dir) != 0) {
        LOG_WARN(TAG, "cannot create audio dir: %s", ctx->config.voice_audio_dir);
        return -1;
    }
    for (index = 0; index < count; index++) {
        char path[APP_PATH_MAX];
        struct stat st;
        int needs_write = 1;
        if (!assets[index].name || !assets[index].data || assets[index].size == 0) continue;
        if (snprintf(path, sizeof(path), "%s/%s", ctx->config.voice_audio_dir, assets[index].name) >= (int)sizeof(path)) {
            errors++;
            continue;
        }
        if (stat(path, &st) == 0 && S_ISREG(st.st_mode) && (size_t)st.st_size == assets[index].size) {
            needs_write = 0;
        }
        if (needs_write) {
            if (write_asset_file(path, assets[index].data, assets[index].size) == 0) restored++;
            else errors++;
        }
    }
    prune_unknown_pcm(ctx->config.voice_audio_dir, assets, count);
    LOG_INFO(TAG, "音频资源已检查 dir=%s count=%lu restored=%d errors=%d",
             ctx->config.voice_audio_dir, (unsigned long)count, restored, errors);
    return errors == 0 ? 0 : -1;
}

static const char *event_to_prompt_file(const char *event)
{
    if (!event || !event[0]) return "prompt.pcm";
    if (strcmp(event, "online") == 0 || strcmp(event, "ready") == 0 ||
        strcmp(event, "device_ready") == 0) return "device_ready.pcm";
    if (strcmp(event, "provision_enter") == 0) return "provision_enter.pcm";
    if (strcmp(event, "provision_success") == 0 || strcmp(event, "wifi_connecting") == 0) {
        return "wifi_connecting.pcm";
    }
    if (strcmp(event, "provision_fail") == 0 || strcmp(event, "wifi_failed") == 0) {
        return "wifi_failed.pcm";
    }
    if (strcmp(event, "wifi_connected") == 0) return "wifi_connected.pcm";
    if (strcmp(event, "factory_resetting") == 0 || strcmp(event, "factory_reset_done") == 0) {
        return "factory_reset_done.pcm";
    }
    return NULL;
}

static void make_prompt_path(app_context_t *ctx, const char *event, const char *file, char *out, size_t out_len)
{
    const char *mapped;
    if (file && file[0]) {
        if (file[0] == '/') snprintf(out, out_len, "%s", file);
        else snprintf(out, out_len, "%s/%s", ctx->config.voice_audio_dir, file);
        return;
    }
    mapped = event_to_prompt_file(event);
    if (mapped) {
        snprintf(out, out_len, "%s/%s", ctx->config.voice_audio_dir, mapped);
        return;
    }
    snprintf(out, out_len, "%s/%s.pcm", ctx->config.voice_audio_dir, event && event[0] ? event : "prompt");
    if (access(out, R_OK) == 0) return;
    snprintf(out, out_len, "%s/%s.wav", ctx->config.voice_audio_dir, event && event[0] ? event : "prompt");
}

static int run_external_player(const char *path)
{
    pid_t child;
    int status;
    if (!path_is_safe(path)) return -1;
    child = fork();
    if (child < 0) return -1;
    if (child == 0) {
        redirect_stdio_to_null();
        if (ends_with(path, ".pcm")) {
            execlp("aplay", "aplay", "-t", "raw", "-f", "S16_LE", "-r", "16000", "-c", "1", path, (char *)NULL);
            execl("/usr/bin/aplay", "aplay", "-t", "raw", "-f", "S16_LE", "-r", "16000", "-c", "1", path, (char *)NULL);
            execlp("busybox", "busybox", "aplay", "-t", "raw", "-f", "S16_LE", "-r", "16000", "-c", "1", path, (char *)NULL);
        }
        execlp("aplay", "aplay", path, (char *)NULL);
        execl("/usr/bin/aplay", "aplay", path, (char *)NULL);
        execlp("busybox", "busybox", "aplay", path, (char *)NULL);
        _exit(127);
    }
    if (waitpid(child, &status, 0) < 0) return -1;
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

#ifdef CAMERA_APP_HAVE_IMP_AUDIO
static pthread_mutex_t g_audio_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_ao_opened = 0;

static int ao_open_once(void)
{
    IMPAudioIOAttr attr;
    int ret;
    if (g_ao_opened) return 0;
    memset(&attr, 0, sizeof(attr));
    attr.samplerate = AUDIO_SAMPLE_RATE_16000;
    attr.bitwidth = AUDIO_BIT_WIDTH_16;
    attr.soundmode = AUDIO_SOUND_MODE_MONO;
    attr.frmNum = VOICE_AO_FRM_NUM;
    attr.numPerFrm = VOICE_AO_NUM_PER_FRM;
    attr.chnCnt = 1;
    ret = IMP_AO_SetPubAttr(VOICE_AO_DEV_ID, &attr);
    if (ret != 0) {
        LOG_ERROR(TAG, "IMP_AO_SetPubAttr failed: %d", ret);
        return -1;
    }
    ret = IMP_AO_Enable(VOICE_AO_DEV_ID);
    if (ret != 0) {
        LOG_ERROR(TAG, "IMP_AO_Enable failed: %d", ret);
        return -1;
    }
    ret = IMP_AO_EnableChn(VOICE_AO_DEV_ID, VOICE_AO_CHN_ID);
    if (ret != 0) {
        LOG_ERROR(TAG, "IMP_AO_EnableChn failed: %d", ret);
        IMP_AO_Disable(VOICE_AO_DEV_ID);
        return -1;
    }
    IMP_AO_SetVol(VOICE_AO_DEV_ID, VOICE_AO_CHN_ID, VOICE_AO_VOL);
    IMP_AO_SetGain(VOICE_AO_DEV_ID, VOICE_AO_CHN_ID, VOICE_AO_GAIN);
    g_ao_opened = 1;
    LOG_INFO(TAG, "IMP AO 已打开 dev=%d chn=%d", VOICE_AO_DEV_ID, VOICE_AO_CHN_ID);
    return 0;
}

static void ao_close(void)
{
    if (!g_ao_opened) return;
    IMP_AO_FlushChnBuf(VOICE_AO_DEV_ID, VOICE_AO_CHN_ID);
    IMP_AO_DisableChn(VOICE_AO_DEV_ID, VOICE_AO_CHN_ID);
    IMP_AO_Disable(VOICE_AO_DEV_ID);
    g_ao_opened = 0;
}

static int play_pcm_with_imp(const char *path)
{
    int fd;
    uint8_t buf[VOICE_AO_NUM_PER_FRM * 2];
    ssize_t bytes_read;
    int rc = 0;
    int frames = 0;

    if (!path_is_safe(path) || !ends_with(path, ".pcm")) return -1;

    pthread_mutex_lock(&g_audio_lock);
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        pthread_mutex_unlock(&g_audio_lock);
        return -1;
    }
    if (ao_open_once() != 0) {
        close(fd);
        pthread_mutex_unlock(&g_audio_lock);
        return -1;
    }
    while ((bytes_read = read(fd, buf, sizeof(buf))) > 0) {
        IMPAudioFrame frame;
        int ret;
        if (bytes_read < (ssize_t)sizeof(buf)) {
            memset(buf + bytes_read, 0, sizeof(buf) - (size_t)bytes_read);
        }
        memset(&frame, 0, sizeof(frame));
        frame.bitwidth = AUDIO_BIT_WIDTH_16;
        frame.soundmode = AUDIO_SOUND_MODE_MONO;
        frame.virAddr = (uint32_t *)buf;
        frame.len = sizeof(buf);
        ret = IMP_AO_SendFrame(VOICE_AO_DEV_ID, VOICE_AO_CHN_ID, &frame, BLOCK);
        if (ret != 0) {
            LOG_WARN(TAG, "IMP_AO_SendFrame failed: %d", ret);
            rc = -1;
            break;
        }
        frames++;
    }
    if (bytes_read < 0) rc = -1;
    close(fd);
    /* FlushChnBuf (在 ao_close 内部) 负责等待最后一帧音频播完，
     * 不需要 PauseChn/ResumeChn——Pause 会中断正在播放的音频，反而截断尾部。 */
    ao_close();
    pthread_mutex_unlock(&g_audio_lock);
    if (rc == 0) LOG_INFO(TAG, "已播放 %s 帧数=%d", path, frames);
    return rc;
}
#endif

static int play_prompt_file(const char *path)
{
#ifdef CAMERA_APP_HAVE_IMP_AUDIO
    if (ends_with(path, ".pcm")) return play_pcm_with_imp(path);
#endif
    return run_external_player(path);
}

static void *voice_thread(void *arg)
{
    app_context_t *ctx = (app_context_t *)arg;
    app_publish_eventf(ctx, "{\"type\":\"voice_ready\",\"enabled\":%s,\"audio_dir\":\"%s\"}",
                       ctx->config.voice_enabled ? "true" : "false", ctx->config.voice_audio_dir);
    while (ctx->voice.active && !ctx->stop_requested) {
        sleep(1);
    }
    return NULL;
}

int voice_service_start(app_context_t *ctx)
{
    ensure_audio_assets(ctx);
    ctx->voice.active = 1;
    if (pthread_create(&ctx->voice.thread, NULL, voice_thread, ctx) != 0) {
        ctx->voice.active = 0;
        return -1;
    }
    return 0;
}

void voice_service_stop(app_context_t *ctx)
{
    if (!ctx->voice.active) return;
    ctx->voice.active = 0;
    pthread_join(ctx->voice.thread, NULL);
#ifdef CAMERA_APP_HAVE_IMP_AUDIO
    pthread_mutex_lock(&g_audio_lock);
    ao_close();
    pthread_mutex_unlock(&g_audio_lock);
#endif
}

int voice_service_request(app_context_t *ctx, const char *event, const char *file)
{
    char prompt_path[APP_PATH_MAX];
    char esc_event[APP_TEXT_SMALL];
    char esc_path[APP_PATH_MAX * 2];
    int played = 0;
    int ok = 0;
    const char *error = NULL;

    if (!ctx->config.voice_enabled) {
        return app_publish_eventf(ctx, "{\"type\":\"voice_result\",\"ok\":false,\"error\":\"voice disabled\"}");
    }

    make_prompt_path(ctx, event, file, prompt_path, sizeof(prompt_path));
    if (access(prompt_path, R_OK) != 0) {
        error = "prompt missing";
    } else if (play_prompt_file(prompt_path) == 0) {
        played = 1;
        ok = 1;
    } else {
        error = "playback failed";
        LOG_WARN(TAG, "prompt playback failed: %s", prompt_path);
    }

    app_json_escape(event && event[0] ? event : "prompt", esc_event, sizeof(esc_event));
    app_json_escape(prompt_path, esc_path, sizeof(esc_path));
    if (ok) {
        return app_publish_eventf(ctx,
            "{\"type\":\"voice_result\",\"ok\":true,\"event\":\"%s\",\"file\":\"%s\",\"played\":true}",
            esc_event, esc_path);
    }
    return app_publish_eventf(ctx,
        "{\"type\":\"voice_result\",\"ok\":false,\"event\":\"%s\",\"file\":\"%s\",\"played\":%s,\"error\":\"%s\"}",
        esc_event, esc_path, played ? "true" : "false", error ? error : "unknown");
}
