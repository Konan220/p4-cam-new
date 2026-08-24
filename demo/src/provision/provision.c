/*
 * provision.c - 扫码配网实现
 *
 * JSON 解析：目标极简 —— 只支持形如 {"ssid":"...","pass":"...","other":"..."}
 * 的平铺 UTF-8 字符串字段（允许顺序任意、字段缺失、常规转义 \" \\）。
 * 不依赖任何第三方 JSON 库。
 */
#define _GNU_SOURCE
#include "provision/provision.h"
#include "media/capture.h"
#include "core/log.h"

#include "quirc.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define TAG "PROV"

/* ====== wpa_supplicant.conf 解析/生成 ====== */

int provision_wifi_configured(void)
{
    FILE *fp = fopen(PROVISION_WPA_CONF_PATH, "r");
    if (!fp) return 0;

    char line[512];
    int  configured = 0;
    while (fgets(line, sizeof(line), fp)) {
        char *p = line;
        while (*p && isspace((unsigned char)*p)) ++p;
        if (*p == '#') continue;
        if (strncmp(p, "ssid", 4) != 0) continue;
        p += 4;
        while (*p && isspace((unsigned char)*p)) ++p;
        if (*p != '=') continue;
        ++p;
        while (*p && isspace((unsigned char)*p)) ++p;
        if (*p != '"') continue;
        ++p;
        if (*p != '"' && *p != '\0' && *p != '\n') configured = 1;
        break;
    }
    fclose(fp);
    return configured;
}

static int write_wpa_conf(const char *ssid, const char *pass)
{
    FILE *fp = fopen(PROVISION_WPA_CONF_PATH, "w");
    if (!fp) {
        LOG_ERROR(TAG, "open %s for write failed: %s",
                  PROVISION_WPA_CONF_PATH, strerror(errno));
        return -1;
    }
    fprintf(fp,
        "ctrl_interface=/var/run/wpa_supplicant\n"
        "update_config=1\n"
        "network={\n"
        "    ssid=\"%s\"\n"
        "    psk=\"%s\"\n"
        "}\n",
        ssid ? ssid : "",
        pass ? pass : "");
    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);
    sync();
    return 0;
}

int provision_apply_wifi(const provision_wifi_t *w)
{
    if (!w) return -1;
    if (write_wpa_conf(w->ssid, w->pass) != 0) return -1;

    if (w->code[0]) {
        FILE *fp = fopen(PROVISION_EXTRA_PATH, "a");
        if (fp) {
            fprintf(fp, "prebind_code=%s\n", w->code);
            fflush(fp);
            fsync(fileno(fp));
            fclose(fp);
            sync();
            LOG_INFO(TAG, "prebind_code 已写入 %s (扫码配网附带预绑定码)",
                     PROVISION_EXTRA_PATH);
        } else {
            LOG_WARN(TAG, "open %s for append failed: %s",
                     PROVISION_EXTRA_PATH, strerror(errno));
        }
    }
    if (w->other[0]) {
        FILE *fp = fopen(PROVISION_EXTRA_PATH, "a");
        if (fp) {
            fprintf(fp, "%s\n", w->other);
            fflush(fp);
            fsync(fileno(fp));
            fclose(fp);
            sync();
        } else {
            LOG_WARN(TAG, "open %s for append failed: %s",
                     PROVISION_EXTRA_PATH, strerror(errno));
        }
    }
    return 0;
}

int provision_reset_wifi(void)
{
    return write_wpa_conf("", "");
}

int provision_factory_reset(void)
{
    int rc = 0;
    if (provision_reset_wifi() != 0) rc = -1;

    if (unlink(PROVISION_APP_CONF_PATH) == 0)
        LOG_INFO(TAG, "removed %s", PROVISION_APP_CONF_PATH);
    else if (errno != ENOENT)
        LOG_WARN(TAG, "unlink %s failed: %s", PROVISION_APP_CONF_PATH, strerror(errno));

    (void)unlink(PROVISION_EXTRA_PATH);
    sync();
    return rc;
}

int provision_apply_device_id(const char *device_id)
{
    if (!device_id || !device_id[0]) return 0;

    const char *src = PROVISION_APP_CONF_PATH;
    FILE *fp = fopen(src, "r");
    if (!fp) {
        fp = fopen(src, "w");
        if (!fp) { LOG_ERROR(TAG, "create %s failed: %s", src, strerror(errno)); return -1; }
        fprintf(fp, "device_id=%s\n", device_id);
        fclose(fp);
        sync();
        LOG_INFO(TAG, "wrote new %s with device_id=%s", src, device_id);
        return 0;
    }

    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s.tmp", src);
    FILE *fout = fopen(tmp, "w");
    if (!fout) {
        LOG_ERROR(TAG, "open %s: %s", tmp, strerror(errno));
        fclose(fp);
        return -1;
    }

    char line[1024];
    int replaced = 0;
    while (fgets(line, sizeof(line), fp)) {
        const char *p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (!replaced && *p != '#' && strncmp(p, "device_id", 9) == 0) {
            const char *q = p + 9;
            while (*q == ' ' || *q == '\t') ++q;
            if (*q == '=') {
                fprintf(fout, "device_id=%s\n", device_id);
                replaced = 1;
                continue;
            }
        }
        fputs(line, fout);
    }
    if (!replaced) {
        fseek(fout, 0, SEEK_END);
        if (ftell(fout) > 0) fputc('\n', fout);
        fprintf(fout, "device_id=%s\n", device_id);
    }
    fclose(fp);
    if (fclose(fout) != 0) { LOG_ERROR(TAG, "write %s failed", tmp); unlink(tmp); return -1; }
    if (rename(tmp, src) != 0) {
        LOG_ERROR(TAG, "rename %s -> %s failed: %s", tmp, src, strerror(errno));
        unlink(tmp);
        return -1;
    }
    sync();
    LOG_INFO(TAG, "device_id updated to \"%s\" in %s", device_id, src);
    return 0;
}

/* ====== 简易 JSON 解析（仅字符串字段） ====== */

static int json_extract_string(const char *buf, const char *key,
                               char *out, size_t out_size)
{
    if (!buf || !key || !out || out_size == 0) return -1;

    char pattern[64];
    int  n = snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    if (n <= 0 || (size_t)n >= sizeof(pattern)) return -1;

    const char *p = strstr(buf, pattern);
    if (!p) return -1;
    p += n;
    while (*p && isspace((unsigned char)*p)) ++p;
    if (*p != ':') return -1;
    ++p;
    while (*p && isspace((unsigned char)*p)) ++p;
    if (*p != '"') return -1;
    ++p;

    size_t w = 0;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            char e = p[1], c;
            switch (e) {
                case '"' : c = '"';  break;
                case '\\': c = '\\'; break;
                case '/' : c = '/';  break;
                case 'n' : c = '\n'; break;
                case 't' : c = '\t'; break;
                case 'r' : c = '\r'; break;
                default  : c = e;    break;
            }
            if (w + 1 < out_size) out[w++] = c;
            p += 2;
        } else {
            if (w + 1 < out_size) out[w++] = *p;
            ++p;
        }
    }
    out[w] = '\0';
    return (*p == '"') ? 0 : -1;
}

static int parse_wifi_json(const char *json, provision_wifi_t *out)
{
    char type[16] = {0};
    memset(out, 0, sizeof(*out));
    if (json_extract_string(json, "ssid", out->ssid, sizeof(out->ssid)) != 0) {
        LOG_WARN(TAG, "JSON missing 'ssid'");
        return -1;
    }
    if (json_extract_string(json, "pass", out->pass, sizeof(out->pass)) != 0) {
        LOG_WARN(TAG, "JSON missing 'pass'");
        return -1;
    }
    /* 对接协议: {"ssid","pass","code","t":"cam"} — code=预绑定码, t 必须为 "cam" */
    (void)json_extract_string(json, "code", out->code, sizeof(out->code));
    if (json_extract_string(json, "t", type, sizeof(type)) == 0 && type[0]) {
        if (strcmp(type, "cam") != 0) {
            LOG_WARN(TAG, "QR type '%s' != 'cam', rejected", type);
            return -1;
        }
    }
    /* device_id 不再从二维码读取：固定使用按 wlan0 MAC 自动生成的值 */
    (void)json_extract_string(json, "other", out->other, sizeof(out->other));
    if (out->ssid[0] == '\0') { LOG_WARN(TAG, "empty ssid in JSON"); return -1; }
    return 0;
}

/* ====== 图像预处理工具 ====== */

/*
 * 全局对比度拉伸：将 [min,max] 线性映射到 [0,255]。
 * range < 32 时跳过（图像近乎单色，拉伸无意义）。
 */
static void normalize_y(uint8_t *buf, int n)
{
    int i, mn = 255, mx = 0;
    for (i = 0; i < n; i++) {
        if (buf[i] < mn) mn = buf[i];
        if (buf[i] > mx) mx = buf[i];
    }
    int range = mx - mn;
    if (range < 32) return;
    for (i = 0; i < n; i++) {
        int v = ((int)(buf[i] - mn) * 255 + range / 2) / range;
        buf[i] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
    }
}

/*
 * 局部自适应归一化：将图像分为 block_size×block_size 的块，
 * 每块独立减去局部均值后重新映射到 [0,255]。
 * 处理光照不均（变形码/侧斜拍摄/手机屏幕反光）时比全局拉伸效果好得多。
 * block_size 建议 32~64（覆盖 QR 定位图形的 1~2 个模块宽度）。
 */
static void local_normalize_y(uint8_t *buf, int w, int h, int block_size)
{
    int bx, by, x, y;
    for (by = 0; by < h; by += block_size) {
        int ey = by + block_size < h ? by + block_size : h;
        for (bx = 0; bx < w; bx += block_size) {
            int ex = bx + block_size < w ? bx + block_size : w;

            /* 局部均值 */
            long sum = 0;
            int  cnt = 0;
            for (y = by; y < ey; y++)
                for (x = bx; x < ex; x++) {
                    sum += buf[y * w + x];
                    cnt++;
                }
            if (cnt == 0) continue;
            int mean = (int)(sum / cnt);

            /* 局部方差用于自适应拉伸幅度 */
            long var = 0;
            for (y = by; y < ey; y++)
                for (x = bx; x < ex; x++) {
                    int d = (int)buf[y * w + x] - mean;
                    var += d * d;
                }
            int std = (int)__builtin_sqrt((double)(var / cnt));
            if (std < 8) std = 8; /* 最小拉伸幅度，避免纯色块产生噪声 */

            /* 以均值为中心，std 为半幅，将块映射到 [0,255] */
            for (y = by; y < ey; y++)
                for (x = bx; x < ex; x++) {
                    int d = (int)buf[y * w + x] - mean;
                    int v = 128 + d * 127 / std;
                    buf[y * w + x] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
                }
        }
    }
}

/*
 * 2×2 均值降采样：将 src(sw×sh) 缩小到 dst(dw×dh)，dw=sw/2, dh=sh/2。
 * 生成更小分辨率的图像供 quirc 以不同尺度重试，有助于解析
 * 离镜头较远、面积较小、或高频噪声较多的二维码。
 */
static void downsample_half(const uint8_t *src, int sw, int sh,
                             uint8_t *dst, int dw, int dh)
{
    int x, y;
    for (y = 0; y < dh; y++) {
        int sy = y * 2;
        for (x = 0; x < dw; x++) {
            int sx = x * 2;
            int v  = (int)src[sy * sw + sx];
            v += (sx + 1 < sw) ? src[sy * sw + sx + 1] : v;
            v += (sy + 1 < sh) ? src[(sy + 1) * sw + sx] : v;
            v += (sy + 1 < sh && sx + 1 < sw) ? src[(sy + 1) * sw + sx + 1] : v;
            dst[y * dw + x] = (uint8_t)(v / 4);
        }
    }
}

/*
 * 在当前 quirc 对象上尝试解码，返回解出的 wifi 配置（成功返回 0）。
 * quirc 已填充好像素缓冲区并调用过 quirc_end()。
 */
static int decode_quirc_codes(struct quirc *q, provision_wifi_t *out, int *ecc_total)
{
    int n = quirc_count(q);
    int i;
    for (i = 0; i < n; i++) {
        struct quirc_code code;
        struct quirc_data data;
        quirc_extract(q, i, &code);
        quirc_decode_error_t derr = quirc_decode(&code, &data);
        if (derr != QUIRC_SUCCESS) {
            if (ecc_total) (*ecc_total)++;
            continue;
        }
        provision_wifi_t w;
        if (parse_wifi_json((const char *)data.payload, &w) == 0) {
            *out = w;
            return 0;
        }
        LOG_WARN(TAG, "qr decoded but JSON parse failed: \"%.*s\"",
                 (int)data.payload_len, (const char *)data.payload);
    }
    return -1;
}

/*
 * 多通道解码：按速度排序，常见光照下 Pass 1（半分辨率）一趟即过。
 *   Pass 1: 半分辨率 + 全局拉伸  (最快, 1/4 像素量)
 *   Pass 2: 全分辨率 + 全局拉伸
 *   Pass 3: 全分辨率 + 局部自适应归一化（应对光照不均）
 *   Pass 4: 全分辨率 + 反色（应对深色背景/过曝）
 *
 * 使用单一 scratch 缓冲区避免多次 memcpy frame。
 * 成功返回 0，失败返回 -1。
 */
static int multi_pass_decode(struct quirc *q, const uint8_t *frame, int fw, int fh,
                              provision_wifi_t *out, int *ecc_total)
{
    size_t fsz = (size_t)fw * fh;
    uint8_t *scratch = (uint8_t *)malloc(fsz);
    uint8_t *qbuf;
    int j;

    if (!scratch) return -1;

    /* Pass 1: 半分辨率 (最快，正常光照下一趟过) */
    {
        int hw = fw / 2, hh = fh / 2;
        size_t hsz = (size_t)hw * hh;
        uint8_t *half = (uint8_t *)malloc(hsz);
        if (half) {
            downsample_half(frame, fw, fh, half, hw, hh);
            normalize_y(half, hsz);
            if (quirc_resize(q, hw, hh) == 0) {
                qbuf = quirc_begin(q, NULL, NULL);
                memcpy(qbuf, half, hsz);
                quirc_end(q);
                int found = decode_quirc_codes(q, out, ecc_total);
                quirc_resize(q, fw, fh);
                free(half);
                if (found == 0) { free(scratch); return 0; }
            } else {
                free(half);
            }
        }
    }

    /* 后续 Pass 共享 scratch：memcpy frame 一次，后续原地改写 */
    memcpy(scratch, frame, fsz);

    /* Pass 2: 全局拉伸 */
    normalize_y(scratch, fsz);
    qbuf = quirc_begin(q, NULL, NULL);
    memcpy(qbuf, scratch, fsz);
    quirc_end(q);
    if (decode_quirc_codes(q, out, ecc_total) == 0) { free(scratch); return 0; }

    /* Pass 3: 局部自适应归一化 */
    memcpy(scratch, frame, fsz);
    local_normalize_y(scratch, fw, fh, 48);
    qbuf = quirc_begin(q, NULL, NULL);
    memcpy(qbuf, scratch, fsz);
    quirc_end(q);
    if (decode_quirc_codes(q, out, ecc_total) == 0) { free(scratch); return 0; }

    /* Pass 4: 反色 + 全局拉伸 */
    for (j = 0; j < (int)fsz; j++) scratch[j] = frame[j] ^ 0xFF;
    normalize_y(scratch, fsz);
    qbuf = quirc_begin(q, NULL, NULL);
    memcpy(qbuf, scratch, fsz);
    quirc_end(q);
    if (decode_quirc_codes(q, out, ecc_total) == 0) { free(scratch); return 0; }

    free(scratch);
    return -1;
}

/* ====== 扫码主循环 ====== */

int provision_scan_qr_wifi(const capture_config_t *cfg,
                            int scan_w, int scan_h,
                            int timeout_sec,
                            provision_wifi_t *out)
{
    if (!cfg || scan_w <= 0 || scan_h <= 0 || !out) return -1;

    int already_init = capture_is_initialized();
    if (!already_init) {
        if (capture_init_raw_nv12(cfg, scan_w, scan_h) < 0) {
            LOG_ERROR(TAG, "capture_init_raw_nv12 failed");
            return -3;
        }
    } else {
        /* Camera already running (streaming mode started at boot).
         * Use its native resolution — we cannot change it on the fly.
         * Do NOT deinit at the end so streaming continues normally. */
        int actual_w = 0, actual_h = 0;
        if (capture_get_size(&actual_w, &actual_h) == 0 && actual_w > 0) {
            scan_w = actual_w;
            scan_h = actual_h;
        }
        LOG_INFO(TAG, "camera already init'd, QR scan at %dx%d (reuse, no reinit)",
                 scan_w, scan_h);
    }

    struct quirc *q = quirc_new();
    if (!q) {
        LOG_ERROR(TAG, "quirc_new failed");
        capture_deinit();
        return -3;
    }
    if (quirc_resize(q, scan_w, scan_h) < 0) {
        LOG_ERROR(TAG, "quirc_resize(%d,%d) failed", scan_w, scan_h);
        quirc_destroy(q);
        capture_deinit();
        return -3;
    }

    time_t start     = time(NULL);
    int    frames    = 0;
    int    result    = -1;
    int    ecc_total = 0;

    /* ISP 冷启动后 AE/AWB 需要 2~3 秒才能收敛。跳过开头若干帧，
     * 避免在过曝/欠曝的不稳定期就喂给 quirc，干扰后续解码。
     * 若摄像头已由业务层启动（already_init），AE 已收敛，无需等待。 */
    const int AE_SETTLE_FRAMES = already_init ? 0 : 45; /* @ 15fps ≈ 3s, @ 30fps ≈ 1.5s */
    int ae_settled = (AE_SETTLE_FRAMES == 0);

    LOG_INFO(TAG, "scan loop started, capture=%dx%d timeout=%ds (ae_settle=%d frames)",
             scan_w, scan_h, timeout_sec, AE_SETTLE_FRAMES);

    while (1) {
        if (timeout_sec > 0 && (time(NULL) - start) >= timeout_sec) {
            LOG_WARN(TAG, "scan timeout after %ds, frames=%d ecc_err=%d",
                     timeout_sec, frames, ecc_total);
            result = -1;
            break;
        }

        void *frame = NULL;
        int   fw = 0, fh = 0;
        if (capture_snap_y(&frame, &fw, &fh) < 0 || !frame) {
            usleep(30 * 1000);
            continue;
        }
        if (fw != scan_w || fh != scan_h) {
            LOG_WARN(TAG, "frame size mismatch %dx%d expect %dx%d", fw, fh, scan_w, scan_h);
            capture_snap_release();
            continue;
        }

        /* AE 收敛等待：静默丢弃前 AE_SETTLE_FRAMES 帧 */
        if (!ae_settled) {
            capture_snap_release();
            ++frames;
            if (frames >= AE_SETTLE_FRAMES) {
                ae_settled = 1;
                frames = 0; /* 重置计数，从收敛后开始计有效帧 */
                LOG_INFO(TAG, "AE settle done (%d frames skipped), starting QR scan",
                         AE_SETTLE_FRAMES);
            }
            continue;
        }

        /* 跳帧：每 3 帧扫一次，降低 CPU 占用 */
        if (frames % 3 != 0) {
            capture_snap_release();
            ++frames;
            continue;
        }

        /* 每 30 帧打印一次进度 */
        if (frames % 90 == 1)
            LOG_INFO(TAG, "scan frame#%d ecc_err=%d", frames, ecc_total);

        provision_wifi_t found_w;
        if (multi_pass_decode(q, frame, scan_w, scan_h, &found_w, &ecc_total) == 0) {
            capture_snap_release();
            *out = found_w;
            LOG_INFO(TAG, "provision success: ssid='%s'", found_w.ssid);
            result = 0;
            goto done;
        }
        capture_snap_release();

        if (ecc_total > 0 && ecc_total % 10 == 1)
            LOG_WARN(TAG, "qr ECC total=%d, check lighting/distance/code quality",
                     ecc_total);
    }

done:
    quirc_destroy(q);
    if (!already_init)
        capture_deinit(); /* only deinit if we were the ones who init'd */
    return result;
}
