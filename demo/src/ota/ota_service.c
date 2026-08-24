/* ─────────────────────────────────────────────────────────────────────────────
 * ota_service.c  –  In-process OTA: streaming HTTP/HTTPS download thread,
 *                   state KV file, MQTT progress every 2 s, startup rescue.
 *
 * 路径约定
 *   camera_app        ctx->exec_path          e.g. /system/bin/camera_app
 *   camera_app.new    exec_path + ".new"       下载临时文件（安装后删除）
 *   camera_ota_state  config.ota_state_path    KV 状态文件
 *
 * 状态文件 stage 值
 *   downloading  → 下载中（中途断电 → 启动时清理 .new + 删状态文件）
 *   downloaded   → 下载完整（下一次启动执行安装）
 *   installing   → 正在删旧文件/rename（断电 → 启动时从 .new rescue）
 *   completed    → 已安装成功（启动时删状态文件）
 *   failed       → 失败（启动时清理并删状态文件）
 * ───────────────────────────────────────────────────────────────────────────*/
#define _GNU_SOURCE

#include "core/services.h"
#include "core/events.h"
#include "core/log.h"
#include "core/util.h"
#include "firmware_version.h"

/* mbedTLS – TLS layer + SHA-256 (net_sockets.c 被排除，使用 POSIX socket 直连) */
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/error.h"
#include "mbedtls/sha256.h"
#include "mbedtls/ssl.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define TAG "OTA"

/* ── 可调参数 ── */
#define OTA_DOWNLOAD_MAX_RETRIES  3          /* 最多重试次数 */
#define OTA_DOWNLOAD_RETRY_DELAY  5          /* 重试间隔（秒） */
#define OTA_PROGRESS_INTERVAL_SEC 2          /* MQTT 上报间隔（秒） */
#define OTA_MAX_REDIRECTS         5          /* HTTP 重定向最大次数 */
#define OTA_HTTP_RX_BUF           8192       /* 下载读缓冲区大小 */
#define OTA_MAX_HEADER_BUF        8192       /* HTTP 响应头最大长度 */

/* ── stage 名称 ── */
#define STG_DOWNLOADING "downloading"
#define STG_INSTALLING  "installing"  /* 正在执行 rename 序列 */
#define STG_INSTALLED   "installed"   /* rename 完成，尚未删 bak */
#define STG_COMPLETED   "completed"   /* 已删 bak，兼容旧配置 */
#define STG_FAILED      "failed"

/* ════════════════════════════════════════════════════════════════════════════
 * §1  路径辅助
 * ══════════════════════════════════════════════════════════════════════════*/
static void get_new_app_path(const app_context_t *ctx, char *out, size_t len)
{
    if (ctx->exec_path[0] == '/')
        snprintf(out, len, "%s.new", ctx->exec_path);
    else
        snprintf(out, len, "/system/bin/camera_app.new");
}

static void get_bak_app_path(const app_context_t *ctx, char *out, size_t len)
{
    if (ctx->exec_path[0] == '/')
        snprintf(out, len, "%s.bak", ctx->exec_path);
    else
        snprintf(out, len, "/system/bin/camera_app.bak");
}

/* ════════════════════════════════════════════════════════════════════════════
 * §2  状态 KV 文件读写
 * ══════════════════════════════════════════════════════════════════════════*/
static int state_write(const char *state_path,
                       const char *stage, int progress,
                       const char *url, long long expected,
                       long long downloaded, const char *sha256,
                       const char *message)
{
    char tmp[APP_PATH_MAX + 8];
    FILE *fp;
    snprintf(tmp, sizeof(tmp), "%s.tmp", state_path);
    fp = fopen(tmp, "w");
    if (!fp) return -1;
    fprintf(fp, "stage=%s\nprogress=%d\n", stage, progress);
    if (url    && url[0])    fprintf(fp, "url=%s\n",           url);
    if (expected > 0)        fprintf(fp, "expected_size=%lld\n", expected);
    if (downloaded >= 0)     fprintf(fp, "downloaded=%lld\n",    downloaded);
    if (sha256 && sha256[0]) fprintf(fp, "sha256=%s\n",         sha256);
    if (message && message[0]) fprintf(fp, "message=%s\n",      message);
    fprintf(fp, "version=%s\n", CARMEN_FIRMWARE_VERSION);
    if (fflush(fp) != 0 || fsync(fileno(fp)) != 0) { fclose(fp); unlink(tmp); return -1; }
    fclose(fp);
    if (rename(tmp, state_path) != 0) { unlink(tmp); return -1; }
    sync();
    return 0;
}

static int state_read_stage(const char *state_path, char *stage, size_t stage_len)
{
    FILE *fp;
    char line[256];
    if (!stage || stage_len == 0) return -1;
    stage[0] = '\0';
    fp = fopen(state_path, "r");
    if (!fp) return -1;
    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "stage=", 6) == 0) {
            snprintf(stage, stage_len, "%s", line + 6);
            stage[strcspn(stage, "\r\n")] = '\0';
            fclose(fp);
            return 0;
        }
    }
    fclose(fp);
    return -1;
}

/* ════════════════════════════════════════════════════════════════════════════
 * §3  URL 解析
 * ══════════════════════════════════════════════════════════════════════════*/
typedef struct {
    char scheme[8];
    char host[256];
    char port[8];
    char path[APP_TEXT_LARGE];
    int  use_tls;
} parsed_url_t;

static int parse_url(const char *url, parsed_url_t *out)
{
    const char *p = url;
    const char *host_start, *path_start, *colon;
    size_t host_len;
    memset(out, 0, sizeof(*out));
    if (strncasecmp(p, "https://", 8) == 0) {
        snprintf(out->scheme, sizeof(out->scheme), "https");
        snprintf(out->port,   sizeof(out->port),   "443");
        out->use_tls = 1;  p += 8;
    } else if (strncasecmp(p, "http://", 7) == 0) {
        snprintf(out->scheme, sizeof(out->scheme), "http");
        snprintf(out->port,   sizeof(out->port),   "80");
        out->use_tls = 0;  p += 7;
    } else {
        return -1;
    }
    host_start = p;
    path_start = strchr(p, '/');
    colon      = strchr(p, ':');
    if (colon && (!path_start || colon < path_start)) {
        host_len = (size_t)(colon - host_start);
        const char *port_end = path_start ? path_start : (colon + strlen(colon));
        size_t port_len = (size_t)(port_end - colon - 1);
        if (port_len >= sizeof(out->port)) return -1;
        memcpy(out->port, colon + 1, port_len);
        out->port[port_len] = '\0';
    } else {
        host_len = path_start ? (size_t)(path_start - host_start) : strlen(host_start);
    }
    if (host_len == 0 || host_len >= sizeof(out->host)) return -1;
    memcpy(out->host, host_start, host_len);
    out->host[host_len] = '\0';
    snprintf(out->path, sizeof(out->path), "%s", path_start ? path_start : "/");
    if (!out->path[0]) snprintf(out->path, sizeof(out->path), "/");
    return 0;
}

/* ════════════════════════════════════════════════════════════════════════════
 * §4  IO 层（POSIX TCP socket + mbedTLS SSL 自定义 bio）
 * ══════════════════════════════════════════════════════════════════════════*/
typedef struct {
    int  fd;                           /* raw TCP socket (-1 = 未连接) */
    int  use_tls;
    mbedtls_ssl_context      ssl;
    mbedtls_ssl_config       conf;
    mbedtls_entropy_context  entropy;
    mbedtls_ctr_drbg_context ctr_drbg;
} ota_io_t;

/* mbedTLS bio 回调 */
static int bio_send(void *ctx, const unsigned char *buf, size_t len)
{
    int fd = *(int *)ctx;
    int rc = (int)send(fd, buf, len, 0);
    if (rc < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return MBEDTLS_ERR_SSL_WANT_WRITE;
        return -1;
    }
    return rc;
}

static int bio_recv(void *ctx, unsigned char *buf, size_t len)
{
    int fd = *(int *)ctx;
    int rc = (int)recv(fd, buf, len, 0);
    if (rc < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return MBEDTLS_ERR_SSL_WANT_READ;
        return -1;
    }
    return rc;
}

static void io_init(ota_io_t *io)
{
    memset(io, 0, sizeof(*io));
    io->fd = -1;
    mbedtls_ssl_init(&io->ssl);
    mbedtls_ssl_config_init(&io->conf);
    mbedtls_entropy_init(&io->entropy);
    mbedtls_ctr_drbg_init(&io->ctr_drbg);
}

static void io_close(ota_io_t *io)
{
    if (io->use_tls) mbedtls_ssl_close_notify(&io->ssl);
    mbedtls_ssl_free(&io->ssl);
    mbedtls_ssl_config_free(&io->conf);
    mbedtls_entropy_free(&io->entropy);
    mbedtls_ctr_drbg_free(&io->ctr_drbg);
    if (io->fd >= 0) { close(io->fd); io->fd = -1; }
    io->use_tls = 0;
}

static int io_connect(ota_io_t *io, const parsed_url_t *u)
{
    struct addrinfo hints, *res, *rp;
    int rc;

    /* TCP 连接 */
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(u->host, u->port, &hints, &res) != 0) return -1;
    for (rp = res; rp; rp = rp->ai_next) {
        io->fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (io->fd < 0) continue;
        if (connect(io->fd, rp->ai_addr, rp->ai_addrlen) == 0) break;
        close(io->fd); io->fd = -1;
    }
    freeaddrinfo(res);
    if (io->fd < 0) return -1;

    /* 设置 30 秒接收超时（防止服务器僵死时 OTA 线程永久阻塞） */
    {
        struct timeval tv = { .tv_sec = 30, .tv_usec = 0 };
        setsockopt(io->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }

    if (!u->use_tls) { io->use_tls = 0; return 0; }

    /* TLS 握手 */
    io->use_tls = 1;
    if (mbedtls_ctr_drbg_seed(&io->ctr_drbg, mbedtls_entropy_func,
                               &io->entropy,
                               (unsigned char *)"ota_dl", 6) != 0) return -1;
    if (mbedtls_ssl_config_defaults(&io->conf, MBEDTLS_SSL_IS_CLIENT,
                                    MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT) != 0) return -1;
    /* 嵌入式设备跳过证书验证（OTA 地址由 app.conf 管控） */
    mbedtls_ssl_conf_authmode(&io->conf, MBEDTLS_SSL_VERIFY_NONE);
    mbedtls_ssl_conf_rng(&io->conf, mbedtls_ctr_drbg_random, &io->ctr_drbg);
    if (mbedtls_ssl_setup(&io->ssl, &io->conf) != 0) return -1;
    mbedtls_ssl_set_hostname(&io->ssl, u->host);
    mbedtls_ssl_set_bio(&io->ssl, &io->fd, bio_send, bio_recv, NULL);
    while ((rc = mbedtls_ssl_handshake(&io->ssl)) != 0)
        if (rc != MBEDTLS_ERR_SSL_WANT_READ &&
            rc != MBEDTLS_ERR_SSL_WANT_WRITE) return -1;
    return 0;
}

static int io_send(ota_io_t *io, const void *buf, size_t len)
{
    const unsigned char *p = (const unsigned char *)buf;
    size_t sent = 0;
    while (sent < len) {
        int rc = io->use_tls
            ? mbedtls_ssl_write(&io->ssl, p + sent, len - sent)
            : (int)send(io->fd, p + sent, len - sent, 0);
        if (rc == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        if (rc <= 0) return -1;
        sent += (size_t)rc;
    }
    return (int)sent;
}

static int io_recv(ota_io_t *io, void *buf, size_t len)
{
    for (;;) {
        int rc = io->use_tls
            ? mbedtls_ssl_read(&io->ssl, (unsigned char *)buf, len)
            : (int)recv(io->fd, buf, len, 0);
        if (rc == MBEDTLS_ERR_SSL_WANT_READ) continue;
        return rc;  /* 0 = EOF, <0 = error */
    }
}

/* ════════════════════════════════════════════════════════════════════════════
 * §5  HTTP 头部解析
 * ══════════════════════════════════════════════════════════════════════════*/

/* 逐字节读到 \r\n\r\n；返回头部长度，-1=失败 */
static int read_headers(ota_io_t *io, char *hbuf, int hbuf_len)
{
    int pos = 0;
    while (pos < hbuf_len - 1) {
        int rc = io_recv(io, hbuf + pos, 1);
        if (rc <= 0) return -1;
        pos++;
        hbuf[pos] = '\0';
        if (pos >= 4 &&
            hbuf[pos-4]=='\r' && hbuf[pos-3]=='\n' &&
            hbuf[pos-2]=='\r' && hbuf[pos-1]=='\n')
            return pos;
    }
    return -1;
}

static int parse_status_code(const char *hbuf)
{
    const char *p = strstr(hbuf, "HTTP/");
    if (!p) return -1;
    p = strchr(p, ' ');
    if (!p) return -1;
    while (*p == ' ') p++;
    return atoi(p);
}

static long long parse_content_length(const char *hbuf)
{
    char lbuf[OTA_MAX_HEADER_BUF + 1];
    size_t i, hlen = strlen(hbuf);
    const char *p;
    if (hlen > OTA_MAX_HEADER_BUF) hlen = OTA_MAX_HEADER_BUF;
    for (i = 0; i < hlen; i++) lbuf[i] = (char)tolower((unsigned char)hbuf[i]);
    lbuf[hlen] = '\0';
    p = strstr(lbuf, "\r\ncontent-length:");
    if (!p) {
        if (strncmp(lbuf, "content-length:", 15) == 0) p = lbuf - 2;
        else return -1;
    }
    p = strchr(p + 2, ':') + 1;
    while (*p == ' ') p++;
    return atoll(p);
}

static int parse_is_chunked(const char *hbuf)
{
    char lbuf[OTA_MAX_HEADER_BUF + 1];
    size_t i, hlen = strlen(hbuf);
    if (hlen > OTA_MAX_HEADER_BUF) hlen = OTA_MAX_HEADER_BUF;
    for (i = 0; i < hlen; i++) lbuf[i] = (char)tolower((unsigned char)hbuf[i]);
    lbuf[hlen] = '\0';
    return strstr(lbuf, "transfer-encoding: chunked") != NULL ||
           strstr(lbuf, "transfer-encoding:chunked")  != NULL;
}

static int parse_location(const char *hbuf, char *loc, size_t len)
{
    const char *p = strstr(hbuf, "\r\nLocation:");
    if (!p) p = strstr(hbuf, "\r\nlocation:");
    if (!p) return -1;
    p = strchr(p + 2, ':') + 1;
    while (*p == ' ') p++;
    const char *end = strstr(p, "\r\n");
    size_t loclen = end ? (size_t)(end - p) : strlen(p);
    if (loclen >= len) loclen = len - 1;
    memcpy(loc, p, loclen);
    loc[loclen] = '\0';
    return 0;
}

/* 读 chunked chunk-size 行；返回 chunk 字节数，0=最后一块，-1=出错 */
static int read_chunk_size(ota_io_t *io)
{
    char line[48];
    int pos = 0;
    while (pos < (int)sizeof(line) - 1) {
        int rc = io_recv(io, line + pos, 1);
        if (rc <= 0) return -1;
        pos++;
        if (pos >= 2 && line[pos-2] == '\r' && line[pos-1] == '\n') {
            line[pos-2] = '\0';
            return (int)strtol(line, NULL, 16);
        }
    }
    return -1;
}

/* 精确读取 n 字节（处理短读） */
static int io_recv_exact(ota_io_t *io, void *buf, int n)
{
    int got = 0;
    char *p = (char *)buf;
    while (got < n) {
        int rc = io_recv(io, p + got, (size_t)(n - got));
        if (rc <= 0) return -1;
        got += rc;
    }
    return 0;
}

/* ════════════════════════════════════════════════════════════════════════════
 * §6  流式 HTTP/HTTPS 下载（单次连接，带 Content-Length 进度追踪）
 * ══════════════════════════════════════════════════════════════════════════*/
typedef void (*progress_cb_t)(void *ud, long long dl, long long total);

/*
 * 返回 0=成功，<0=错误。
 * out_content_length 如不为 NULL，写入 Content-Length（未知则 -1）。
 */
static int http_download_one(const char *url,
                              const char *out_path,
                              volatile sig_atomic_t *stop_flag,
                              progress_cb_t progress_cb, void *progress_ud,
                              long long *out_content_length)
{
    parsed_url_t u;
    ota_io_t io;
    char hbuf[OTA_MAX_HEADER_BUF + 1];
    char rxbuf[OTA_HTTP_RX_BUF];
    char req[APP_TEXT_LARGE * 2];
    char redirect_url[APP_TEXT_LARGE];
    char cur_url[APP_TEXT_LARGE];
    long long content_length = -1;
    long long downloaded = 0;
    int fd_out = -1;
    int is_chunked = 0;
    int redirects = 0;
    int status = -1;
    int rc = -1;
    time_t last_progress = 0;
    char tmp_path[APP_PATH_MAX + 8];

    snprintf(cur_url, sizeof(cur_url), "%s", url);
    if (out_content_length) *out_content_length = -1;

redirect_loop:
    if (parse_url(cur_url, &u) != 0) { rc = -2; goto done; }
    io_init(&io);
    if (io_connect(&io, &u) != 0) {
        LOG_WARN(TAG, "connect failed: %s:%s", u.host, u.port);
        io_close(&io); rc = -3; goto done;
    }

    snprintf(req, sizeof(req),
             "GET %s HTTP/1.1\r\n"
             "Host: %s\r\n"
             "Connection: close\r\n"
             "User-Agent: camera-app-ota/%s\r\n"
             "\r\n",
             u.path, u.host, CARMEN_FIRMWARE_VERSION);
    if (io_send(&io, req, strlen(req)) < 0) {
        io_close(&io); rc = -4; goto done;
    }

    if (read_headers(&io, hbuf, sizeof(hbuf)) < 0) {
        io_close(&io); rc = -5; goto done;
    }
    status = parse_status_code(hbuf);
    LOG_INFO(TAG, "HTTP %d  %s", status, cur_url);

    if (status == 301 || status == 302 || status == 307 || status == 308) {
        if (++redirects > OTA_MAX_REDIRECTS) { io_close(&io); rc = -6; goto done; }
        if (parse_location(hbuf, redirect_url, sizeof(redirect_url)) == 0) {
            io_close(&io);
            snprintf(cur_url, sizeof(cur_url), "%s", redirect_url);
            goto redirect_loop;
        }
        io_close(&io); rc = -7; goto done;
    }
    if (status != 200) { io_close(&io); rc = -status; goto done; }

    content_length = parse_content_length(hbuf);
    is_chunked     = parse_is_chunked(hbuf);
    if (out_content_length) *out_content_length = content_length;

    /* 写入临时文件，成功后 rename（防止不完整文件残留在目标路径） */
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", out_path);
    fd_out = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (fd_out < 0) { io_close(&io); rc = -8; goto done; }

    if (is_chunked) {
        /* ── chunked transfer encoding ── */
        for (;;) {
            int chunk_size = read_chunk_size(&io);
            if (chunk_size < 0) { rc = -9; goto done; }
            if (chunk_size == 0) break;     /* 终止块 */
            int remaining = chunk_size;
            while (remaining > 0) {
                if (stop_flag && *stop_flag) { rc = -99; goto done; }
                int want = (remaining < (int)sizeof(rxbuf)) ? remaining : (int)sizeof(rxbuf);
                int n = io_recv(&io, rxbuf, (size_t)want);
                if (n <= 0) { rc = -10; goto done; }
                if (write(fd_out, rxbuf, (size_t)n) != (ssize_t)n) { rc = -11; goto done; }
                downloaded += n;
                remaining  -= n;
                time_t now = time(NULL);
                if (progress_cb && (now - last_progress >= OTA_PROGRESS_INTERVAL_SEC)) {
                    progress_cb(progress_ud, downloaded, content_length);
                    last_progress = now;
                }
            }
            /* 每个 chunk 后有 \r\n */
            char crlf[2];
            if (io_recv_exact(&io, crlf, 2) != 0) { rc = -15; goto done; }
        }
    } else {
        /* ── Content-Length 或 read-until-close ── */
        for (;;) {
            int n;
            if (stop_flag && *stop_flag) { rc = -99; goto done; }
            n = io_recv(&io, rxbuf, sizeof(rxbuf));
            if (n == 0) break;          /* 服务端关闭连接 */
            if (n < 0)  { rc = -12; goto done; }
            if (write(fd_out, rxbuf, (size_t)n) != (ssize_t)n) { rc = -11; goto done; }
            downloaded += n;
            if (content_length > 0 && downloaded >= content_length) break;
            time_t now = time(NULL);
            if (progress_cb && (now - last_progress >= OTA_PROGRESS_INTERVAL_SEC)) {
                progress_cb(progress_ud, downloaded, content_length);
                last_progress = now;
            }
        }
    }

    /* 校验大小 */
    if (content_length > 0 && downloaded != content_length) {
        LOG_WARN(TAG, "大小不匹配: got=%lld expected=%lld", downloaded, content_length);
        rc = -13; goto done;
    }
    if (fsync(fd_out) != 0) { rc = -14; goto done; }
    close(fd_out); fd_out = -1;
    chmod(tmp_path, 0755);
    if (rename(tmp_path, out_path) != 0) { rc = -16; goto done; }
    sync();
    LOG_INFO(TAG, "下载完成: %lld bytes → %s", downloaded, out_path);
    rc = 0;

done:
    if (fd_out >= 0) { close(fd_out); unlink(tmp_path); }
    io_close(&io);
    return rc;
}

/* ════════════════════════════════════════════════════════════════════════════
 * §6.5  通用 HTTP/HTTPS POST（绑定/注册复用 mbedTLS TLS 层）
 * ────────────────────────────────────────────────────────────────────────────
 * busybox wget 未编译 SSL（CONFIG_FEATURE_WGET_SSL 未开），无法访问 https；
 * 此函数在应用内用 mbedTLS 完成 TCP+TLS+HTTP POST（证书校验关闭，同 OTA）。
 * 返回 0=HTTP 2xx 成功；-1=失败（resp 尽力填充响应体，含业务码）。
 * ══════════════════════════════════════════════════════════════════════════*/
int ota_http_post(const char *url, const char *body, const char *content_type,
                  char *resp, size_t resp_len)
{
    parsed_url_t u;
    ota_io_t io;
    char hbuf[OTA_MAX_HEADER_BUF + 1];
    char req[APP_TEXT_LARGE * 2];
    int status;
    int rc = -1;

    if (!url || !body || !resp || resp_len == 0) return -1;
    if (parse_url(url, &u) != 0) {
        LOG_WARN(TAG, "http_post: parse_url failed: %s", url);
        return -1;
    }

    io_init(&io);
    if (io_connect(&io, &u) != 0) {
        LOG_WARN(TAG, "http_post: connect failed: %s:%s", u.host, u.port);
        io_close(&io);
        return -1;
    }

    snprintf(req, sizeof(req),
             "POST %s HTTP/1.1\r\n"
             "Host: %s\r\n"
             "Content-Type: %s\r\n"
             "Content-Length: %zu\r\n"
             "Connection: close\r\n"
             "User-Agent: camera-app/%s\r\n"
             "\r\n",
             u.path, u.host,
             content_type && content_type[0] ? content_type : "application/json",
             strlen(body), CARMEN_FIRMWARE_VERSION);
    if (io_send(&io, req, strlen(req)) < 0 ||
        io_send(&io, body, strlen(body)) < 0) {
        io_close(&io);
        return -1;
    }

    if (read_headers(&io, hbuf, sizeof(hbuf)) < 0) { io_close(&io); return -1; }
    status = parse_status_code(hbuf);
    LOG_INFO(TAG, "HTTP %d  %s", status, url);

    /* 读响应体：Content-Length / chunked / read-until-close */
    {
        long long cl = parse_content_length(hbuf);
        int chunked   = parse_is_chunked(hbuf);
        size_t w = 0;
        resp[0] = '\0';

        if (cl >= 0) {
            while (w < (size_t)cl && w < resp_len - 1) {
                size_t want = (size_t)cl - w;
                if (want > resp_len - 1 - w) want = resp_len - 1 - w;
                int n = io_recv(&io, resp + w, want);
                if (n <= 0) break;
                w += (size_t)n;
            }
        } else if (chunked) {
            for (;;) {
                int csz = read_chunk_size(&io);
                if (csz <= 0) break;   /* 出错或终止块 */
                int remaining = csz;
                while (remaining > 0 && w < resp_len - 1) {
                    int want = remaining;
                    if (want > (int)(resp_len - 1 - w)) want = (int)(resp_len - 1 - w);
                    if (io_recv_exact(&io, resp + w, want) != 0) break;
                    w += (size_t)want;
                    remaining -= want;
                }
                /* 跳过 chunk 尾部 CRLF */
                {
                    char crlf[2];
                    io_recv_exact(&io, crlf, 2);
                }
                if (remaining > 0) break;   /* 缓冲区满，放弃后续 chunk */
            }
        } else {
            while (w < resp_len - 1) {
                int n = io_recv(&io, resp + w, resp_len - 1 - w);
                if (n <= 0) break;
                w += (size_t)n;
            }
        }
        resp[w] = '\0';
    }

    rc = (status >= 200 && status < 300) ? 0 : -1;
    io_close(&io);
    return rc;
}

/* ════════════════════════════════════════════════════════════════════════════
 * §7  SHA-256 校验（mbedTLS 内置实现）
 * ══════════════════════════════════════════════════════════════════════════*/
static int sha256_matches(const char *path, const char *expected_hex)
{
    mbedtls_sha256_context ctx;
    unsigned char hash[32], buf[4096];
    char hex[65];
    FILE *fp;
    size_t n;
    int i;
    if (!expected_hex || !expected_hex[0]) return 1;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts_ret(&ctx, 0);
    fp = fopen(path, "rb");
    if (!fp) { mbedtls_sha256_free(&ctx); return 0; }
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0)
        mbedtls_sha256_update_ret(&ctx, buf, n);
    fclose(fp);
    mbedtls_sha256_finish_ret(&ctx, hash);
    mbedtls_sha256_free(&ctx);
    for (i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", hash[i]);
    hex[64] = '\0';
    return strncasecmp(hex, expected_hex, 64) == 0;
}

/* ════════════════════════════════════════════════════════════════════════════
 * §8  启动检查（联网 + 按键初始化完成后调用，其他任务之前）
 * ══════════════════════════════════════════════════════════════════════════*/
int ota_service_startup_check(app_context_t *ctx)
{
    char state_path[APP_PATH_MAX];
    char new_app[APP_PATH_MAX];
    char bak_app[APP_PATH_MAX];
    char stage[APP_TEXT_SMALL];
    int new_app_exists, bak_app_exists;

    snprintf(state_path, sizeof(state_path), "%s", ctx->config.ota_state_path);
    get_new_app_path(ctx, new_app, sizeof(new_app));
    get_bak_app_path(ctx, bak_app, sizeof(bak_app));
    new_app_exists = (access(new_app, F_OK) == 0);
    bak_app_exists = (access(bak_app, F_OK) == 0);

    /* ── 没有状态文件 ── */
    if (state_read_stage(state_path, stage, sizeof(stage)) != 0) {
        if (new_app_exists) {
            LOG_WARN(TAG, "发现孤立 .new 文件，删除: %s", new_app);
            unlink(new_app);
        }
        return 0;
    }

    LOG_INFO(TAG, "OTA 启动检查 stage=%s new=%s bak=%s",
             stage, new_app_exists ? "Y" : "N", bak_app_exists ? "Y" : "N");

    /* ── 下载中断 / 失败 → 清理 ── */
    if (strcmp(stage, STG_DOWNLOADING) == 0 || strcmp(stage, STG_FAILED) == 0) {
        if (new_app_exists) unlink(new_app);
        unlink(state_path);
        LOG_INFO(TAG, "OTA 残留已清理，正常启动");
        return 0;
    }

    /* ── 安装中断（rename 序列被断电）→ 重做安装 ── */
    if (strcmp(stage, STG_INSTALLING) == 0) {
        if (new_app_exists) {
            /* .new 存在 → 说明断电发生在 rename 序列之前（当前 camera_app 为旧版）
             * 或者刷入状态后尚未开始 rename；重做完整安装序列 */
            LOG_INFO(TAG, "断电恢复安装: %s → %s，%s → %s",
                     ctx->exec_path, bak_app, new_app, ctx->exec_path);
            unlink(bak_app);                        /* 清理可能存在的旧 bak */
            if (rename(ctx->exec_path, bak_app) != 0) {
                LOG_ERROR(TAG, "rescue rename 旧→bak 失败: %s", strerror(errno));
                state_write(state_path, STG_FAILED, 0, NULL, -1, -1, NULL, "rescue_bak_failed");
                return -1;
            }
            if (rename(new_app, ctx->exec_path) != 0) {
                LOG_ERROR(TAG, "rescue rename 新→app 失败: %s", strerror(errno));
                rename(bak_app, ctx->exec_path);    /* 尝试回滚 */
                state_write(state_path, STG_FAILED, 0, NULL, -1, -1, NULL, "rescue_app_failed");
                return -1;
            }
            chmod(ctx->exec_path, 0755);
            sync();
            state_write(state_path, STG_INSTALLED, 100, NULL, -1, -1, NULL, "rescue_done");
            sync();
            LOG_INFO(TAG, "断电恢复安装完成，重启...");
            sleep(1);
            system("reboot");
            ctx->stop_requested = 1;
            return 1;
        } else {
            /* .new 不存在 → rename(new→app) 已完成，当前 camera_app 已是新版本
             * state 未更新到 installed；直接删 bak + 状态文件 */
            LOG_INFO(TAG, "stage=installing 且 .new 不存在，app 已是新版本");
            if (bak_app_exists) { unlink(bak_app); sync(); }
            unlink(state_path);
            return 0;
        }
    }

    /* ── 新固件已运行 → 确认成功，删除旧版备份 ── */
    if (strcmp(stage, STG_INSTALLED) == 0) {
        LOG_INFO(TAG, "新固件启动成功，删除旧版备份%s",
                 bak_app_exists ? "" : "（已删除）");
        if (bak_app_exists) { unlink(bak_app); sync(); }
        unlink(state_path);
        return 0;
    }

    /* ── 已完成（旧阶段名兼容）→ 清理 ── */
    if (strcmp(stage, STG_COMPLETED) == 0) {
        if (new_app_exists) unlink(new_app);
        if (bak_app_exists) unlink(bak_app);
        unlink(state_path);
        return 0;
    }

    /* ── 未知状态 → 清理 ── */
    LOG_WARN(TAG, "未知 OTA 状态: '%s'，清理", stage);
    if (new_app_exists) unlink(new_app);
    unlink(state_path);
    return 0;
}

/* ════════════════════════════════════════════════════════════════════════════
 * §9  OTA 下载线程
 * ══════════════════════════════════════════════════════════════════════════*/
typedef struct {
    app_context_t *ctx;
    char  url[APP_TEXT_LARGE];
    char  sha256[APP_TEXT_MEDIUM];
    long long expected_size;
} ota_thread_args_t;

/* 进度回调上下文（传给 http_download_one） */
typedef struct {
    app_context_t *ctx;
    const char    *state_path;
    const char    *url;
    const char    *sha256;
    long long      expected_size;
    long long      last_downloaded;
    time_t         last_report;
} progress_ctx_t;

static void on_download_progress(void *ud, long long dl, long long total)
{
    progress_ctx_t *p = (progress_ctx_t *)ud;
    time_t now = time(NULL);
    long long cl = (total > 0) ? total : p->expected_size;
    int pct = (cl > 0) ? (int)(dl * 100 / cl) : -1;

    p->last_downloaded = dl;

    /* 每 2 秒更新状态文件 + 上报 MQTT */
    if (now - p->last_report >= OTA_PROGRESS_INTERVAL_SEC) {
        p->last_report = now;
        state_write(p->state_path, STG_DOWNLOADING, pct < 0 ? 20 : pct,
                    p->url, cl, dl, p->sha256, NULL);
        app_publish_eventf(p->ctx,
            "{\"type\":\"ota_status\",\"stage\":\"downloading\","
            "\"progress\":%d,\"downloaded\":%lld,\"total\":%lld}",
            pct < 0 ? -1 : pct, dl, cl);
    }
}

static void *ota_thread_fn(void *arg)
{
    ota_thread_args_t *args = (ota_thread_args_t *)arg;
    app_context_t *ctx = args->ctx;
    char new_app[APP_PATH_MAX];
    char bak_app[APP_PATH_MAX];
    char state_path[APP_PATH_MAX];
    progress_ctx_t prg;
    long long content_length;
    int attempt, dl_rc = -1;

    get_new_app_path(ctx, new_app, sizeof(new_app));
    get_bak_app_path(ctx, bak_app, sizeof(bak_app));
    snprintf(state_path, sizeof(state_path), "%s", ctx->config.ota_state_path);

    memset(&prg, 0, sizeof(prg));
    prg.ctx           = ctx;
    prg.state_path    = state_path;
    prg.url           = args->url;
    prg.sha256        = args->sha256;
    prg.expected_size = args->expected_size;
    prg.last_report   = 0;

    LOG_INFO(TAG, "OTA 线程启动: url=%s", args->url);
    state_write(state_path, STG_DOWNLOADING, 0,
                args->url, args->expected_size, 0, args->sha256,
                "starting_download");
    app_publish_eventf(ctx,
        "{\"type\":\"ota_status\",\"stage\":\"downloading\","
        "\"progress\":0,\"url\":\"%s\"}", args->url);

    /* ── 带重试的下载 ── */
    for (attempt = 0; attempt < OTA_DOWNLOAD_MAX_RETRIES; attempt++) {
        if (ctx->stop_requested) break;
        if (attempt > 0) {
            LOG_INFO(TAG, "下载重试 %d/%d ...", attempt + 1, OTA_DOWNLOAD_MAX_RETRIES);
            app_publish_eventf(ctx,
                "{\"type\":\"ota_status\",\"stage\":\"downloading\","
                "\"progress\":-1,\"message\":\"retry\",\"attempt\":%d}",
                attempt + 1);
            sleep(OTA_DOWNLOAD_RETRY_DELAY);
        }
        content_length = -1;
        dl_rc = http_download_one(args->url, new_app,
                                  &ctx->stop_requested,
                                  on_download_progress, &prg,
                                  &content_length);
        if (dl_rc == 0) break;
        LOG_WARN(TAG, "下载失败 attempt=%d rc=%d", attempt + 1, dl_rc);
        unlink(new_app);
    }

    if (ctx->stop_requested) {
        unlink(new_app);
        state_write(state_path, STG_FAILED, 0,
                    args->url, args->expected_size, 0, args->sha256, "aborted");
        goto thread_done;
    }
    if (dl_rc != 0) {
        LOG_ERROR(TAG, "下载失败（重试 %d 次）", OTA_DOWNLOAD_MAX_RETRIES);
        state_write(state_path, STG_FAILED, 0,
                    args->url, args->expected_size, 0, args->sha256, "download_failed");
        app_publish_eventf(ctx,
            "{\"type\":\"ota_status\",\"stage\":\"failed\","
            "\"error\":\"download_failed\"}");
        goto thread_done;
    }

    /* ── 文件大小校验 ── */
    if (args->expected_size > 0) {
        struct stat st;
        long long got = (stat(new_app, &st) == 0) ? (long long)st.st_size : -1;
        if (got != args->expected_size) {
            LOG_ERROR(TAG, "大小不匹配: got=%lld expected=%lld", got, args->expected_size);
            unlink(new_app);
            state_write(state_path, STG_FAILED, 0,
                        args->url, args->expected_size, 0, args->sha256, "size_mismatch");
            app_publish_eventf(ctx,
                "{\"type\":\"ota_status\",\"stage\":\"failed\","
                "\"error\":\"size_mismatch\"}");
            goto thread_done;
        }
    }

    /* ── SHA-256 校验（mbedTLS 内置，无需外部工具）── */
    if (args->sha256[0]) {
        LOG_INFO(TAG, "校验 SHA-256...");
        app_publish_eventf(ctx,
            "{\"type\":\"ota_status\",\"stage\":\"verifying\",\"progress\":85}");
        if (!sha256_matches(new_app, args->sha256)) {
            LOG_ERROR(TAG, "SHA-256 校验失败");
            unlink(new_app);
            state_write(state_path, STG_FAILED, 0,
                        args->url, args->expected_size, 0, args->sha256, "sha256_mismatch");
            app_publish_eventf(ctx,
                "{\"type\":\"ota_status\",\"stage\":\"failed\","
                "\"error\":\"sha256_mismatch\"}");
            goto thread_done;
        }
    }

    /* ── 执行安装：旧版 → .bak，新版 → 正式路径 ── */
    LOG_INFO(TAG, "校验通过，开始安装 (%lld bytes)...", prg.last_downloaded);
    state_write(state_path, STG_INSTALLING, 95,
                args->url, args->expected_size, prg.last_downloaded, args->sha256,
                "renaming");
    sync();
    app_publish_eventf(ctx,
        "{\"type\":\"ota_status\",\"stage\":\"installing\",\"progress\":95}");

    unlink(bak_app);        /* 清理可能存在的旧备份 */

    /* ① 旧二进制 → .bak */
    if (rename(ctx->exec_path, bak_app) != 0) {
        LOG_ERROR(TAG, "rename %s → %s 失败: %s",
                  ctx->exec_path, bak_app, strerror(errno));
        unlink(new_app);
        state_write(state_path, STG_FAILED, 0,
                    args->url, args->expected_size, 0, args->sha256, "rename_bak_failed");
        app_publish_eventf(ctx,
            "{\"type\":\"ota_status\",\"stage\":\"failed\",\"error\":\"rename_bak_failed\"}");
        goto thread_done;
    }

    /* ② 新固件 → 正式路径（原子，此后 camera_app 即新版） */
    if (rename(new_app, ctx->exec_path) != 0) {
        LOG_ERROR(TAG, "rename %s → %s 失败: %s",
                  new_app, ctx->exec_path, strerror(errno));
        if (rename(bak_app, ctx->exec_path) != 0)   /* 回滚 */
            LOG_ERROR(TAG, "回滚失败! bak=%s app=%s", bak_app, ctx->exec_path);
        unlink(new_app);
        state_write(state_path, STG_FAILED, 0,
                    args->url, args->expected_size, 0, args->sha256, "rename_app_failed");
        app_publish_eventf(ctx,
            "{\"type\":\"ota_status\",\"stage\":\"failed\",\"error\":\"rename_app_failed\"}");
        goto thread_done;
    }
    chmod(ctx->exec_path, 0755);
    sync();

    /* ③ 标记已安装；重启后 startup_check 确认新版运行正常再删 bak */
    state_write(state_path, STG_INSTALLED, 100,
                args->url, args->expected_size, prg.last_downloaded, args->sha256,
                "installed_reboot");
    sync();
    LOG_INFO(TAG, "固件安装完成（旧版已备份为 %s），重启...", bak_app);
    app_publish_eventf(ctx,
        "{\"type\":\"ota_status\",\"stage\":\"installed\","
        "\"progress\":100,\"message\":\"rebooting\"}");
    sleep(1);
    system("reboot");
    ctx->stop_requested = 1;

thread_done:
    pthread_mutex_lock(&ctx->lock);
    ctx->ota_busy = 0;
    pthread_mutex_unlock(&ctx->lock);
    free(args);
    return NULL;
}

/* ════════════════════════════════════════════════════════════════════════════
 * §10  服务接口
 * ══════════════════════════════════════════════════════════════════════════*/
int ota_service_start(app_context_t *ctx)
{
    if (!ctx->config.ota_enabled) {
        LOG_WARN(TAG, "OTA 已禁用（ota_enabled=0）");
        return 0;
    }
    ctx->ota.active = 1;
    LOG_INFO(TAG, "OTA 就绪: url_template=%s  state=%s",
             ctx->config.ota_update_url, ctx->config.ota_state_path);
    return 0;
}

void ota_service_stop(app_context_t *ctx)
{
    /* OTA 线程通过检查 ctx->stop_requested 实现协作式退出 */
    ctx->ota.active = 0;
    LOG_INFO(TAG, "OTA 已停止");
}

int ota_service_request(app_context_t *ctx, const char *url,
                        long long expected_size, const char *sha256)
{
    char resolved[APP_TEXT_LARGE];
    char esc_url[APP_TEXT_LARGE * 2];
    ota_thread_args_t *args;

    if (!ctx->config.ota_enabled)
        return app_publish_eventf(ctx,
            "{\"type\":\"ota_result\",\"ok\":false,\"error\":\"ota disabled\"}");

    pthread_mutex_lock(&ctx->lock);
    if (ctx->ota_busy) {
        pthread_mutex_unlock(&ctx->lock);
        return app_publish_eventf(ctx,
            "{\"type\":\"ota_result\",\"ok\":false,\"error\":\"ota already in progress\"}");
    }
    ctx->ota_busy = 1;
    pthread_mutex_unlock(&ctx->lock);

    /* 解析并展开 {device_id} 占位符 */
    if (app_expand_device_id(url && url[0] ? url : ctx->config.ota_update_url,
                             ctx->config.device_id, resolved, sizeof(resolved)) != 0 ||
        !app_is_http_url(resolved)) {
        pthread_mutex_lock(&ctx->lock);
        ctx->ota_busy = 0;
        pthread_mutex_unlock(&ctx->lock);
        return app_publish_eventf(ctx,
            "{\"type\":\"ota_result\",\"ok\":false,\"error\":\"invalid ota url\"}");
    }

    args = (ota_thread_args_t *)calloc(1, sizeof(*args));
    if (!args) {
        pthread_mutex_lock(&ctx->lock);
        ctx->ota_busy = 0;
        pthread_mutex_unlock(&ctx->lock);
        return -1;
    }
    args->ctx           = ctx;
    args->expected_size = expected_size;
    snprintf(args->url,    sizeof(args->url),    "%s", resolved);
    snprintf(args->sha256, sizeof(args->sha256), "%s", sha256 ? sha256 : "");

    if (pthread_create(&ctx->ota.thread, NULL, ota_thread_fn, args) != 0) {
        free(args);
        pthread_mutex_lock(&ctx->lock);
        ctx->ota_busy = 0;
        pthread_mutex_unlock(&ctx->lock);
        return app_publish_eventf(ctx,
            "{\"type\":\"ota_result\",\"ok\":false,\"error\":\"thread_create_failed\"}");
    }
    pthread_detach(ctx->ota.thread);

    app_json_escape(resolved, esc_url, sizeof(esc_url));
    return app_publish_eventf(ctx,
        "{\"type\":\"ota_result\",\"ok\":true,\"accepted\":true,\"url\":\"%s\"}",
        esc_url);
}
