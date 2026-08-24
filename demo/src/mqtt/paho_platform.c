/*
 * paho_platform.c - Paho embedded-c 平台实现 (Timer + Network)
 *
 * Timer 基于 CLOCK_MONOTONIC：NTP 校时不会影响 MQTT 保活/超时判断。
 * Network 基于 POSIX TCP：域名解析 + 非阻塞连接 + 超时。
 */
/* 需在 paho_platform.h（定义 _POSIX_C_SOURCE）之前定义，使 GNU 扩展
 * （pthread_timedjoin_np 等）可见 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "paho_platform.h"

#include <pthread.h>   /* dns 超时解析线程 */

/* ================= Timer (monotonic) ================= */

void TimerInit(Timer* timer)
{
    if (!timer) return;
    timer->end_time.tv_sec = 0;
    timer->end_time.tv_nsec = 0;
}

static void now_monotonic(struct timespec *ts)
{
    clock_gettime(CLOCK_MONOTONIC, ts);
}

char TimerIsExpired(Timer* timer)
{
    struct timespec now;
    if (!timer) return 1;
    now_monotonic(&now);
    if (now.tv_sec > timer->end_time.tv_sec) return 1;
    if (now.tv_sec < timer->end_time.tv_sec) return 0;
    return now.tv_nsec >= timer->end_time.tv_nsec;
}

void TimerCountdownMS(Timer* timer, unsigned int timeout)
{
    struct timespec now;
    if (!timer) return;
    now_monotonic(&now);
    timer->end_time.tv_sec  = now.tv_sec + timeout / 1000;
    timer->end_time.tv_nsec = now.tv_nsec + (long)(timeout % 1000) * 1000000L;
    if (timer->end_time.tv_nsec >= 1000000000L) {
        timer->end_time.tv_nsec -= 1000000000L;
        timer->end_time.tv_sec++;
    }
}

void TimerCountdown(Timer* timer, unsigned int timeout)
{
    TimerCountdownMS(timer, timeout * 1000);
}

int TimerLeftMS(Timer* timer)
{
    struct timespec now;
    long long left_ns;
    int ms;
    if (!timer) return 0;
    now_monotonic(&now);
    left_ns = (long long)(timer->end_time.tv_sec - now.tv_sec) * 1000000000LL
            + (timer->end_time.tv_nsec - now.tv_nsec);
    if (left_ns <= 0) return 0;
    ms = (int)(left_ns / 1000000);
    if (ms == 0) ms = 1;   /* 剩余不足 1ms 也返回 1ms，避免 select(0) 导致 CPU 忙转 */
    return ms;
}

/* ================= Network (TCP) ================= */

/* 带超时的 DNS 解析：resolver 无响应时 getaddrinfo 会阻塞很久（无超时），
 * 会导致 MQTT 重连循环被卡死（实机曾出现重试间隔异常漫长）。
 * 用独立线程 + pthread_cond_timedwait（标准 POSIX）实现 5s 超时。 */
typedef struct {
    const char *host;
    const char *port;
    const struct addrinfo *hints;
    struct addrinfo **res;
    int rc;
    int done;
    pthread_mutex_t mtx;
    pthread_cond_t cond;
} dns_ctx_t;

static void *dns_lookup_thread(void *arg)
{
    dns_ctx_t *c = (dns_ctx_t *)arg;
    c->rc = getaddrinfo(c->host, c->port, c->hints, c->res);
    pthread_mutex_lock(&c->mtx);
    c->done = 1;
    pthread_cond_signal(&c->cond);
    pthread_mutex_unlock(&c->mtx);
    return NULL;
}

static int dns_resolve_timeout(const char *host, const char *port,
                               const struct addrinfo *hints,
                               struct addrinfo **res, int timeout_sec)
{
    dns_ctx_t *c;
    pthread_t th;
    struct timespec ts;
    int rc = 0;
    int gai;

    c = (dns_ctx_t *)calloc(1, sizeof(*c));
    if (!c) return getaddrinfo(host, port, hints, res);
    c->host = host; c->port = port; c->hints = hints; c->res = res; c->rc = -1;
    pthread_mutex_init(&c->mtx, NULL);
    pthread_cond_init(&c->cond, NULL);

    if (pthread_create(&th, NULL, dns_lookup_thread, c) != 0) {
        pthread_mutex_destroy(&c->mtx);
        pthread_cond_destroy(&c->cond);
        free(c);
        return getaddrinfo(host, port, hints, res);
    }

    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_sec;
    pthread_mutex_lock(&c->mtx);
    while (!c->done && rc == 0)
        rc = pthread_cond_timedwait(&c->cond, &c->mtx, &ts);
    pthread_mutex_unlock(&c->mtx);

    if (c->done) {
        gai = c->rc;
        pthread_join(th, NULL);
        pthread_mutex_destroy(&c->mtx);
        pthread_cond_destroy(&c->cond);
        free(c);
        return gai;
    }
    /* 超时：detach 让线程自行结束；泄漏 dns_ctx_t（罕见场景，可接受） */
    pthread_detach(th);
    fprintf(stderr, "paho: DNS 解析超时(>%ds) %s\n", timeout_sec, host);
    return -2;
}

static int tcp_connect_timeout(const char *host, int port, int timeout_sec,
                               int *dns_timeout, int *dns_gai)
{
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    struct addrinfo *it;
    char port_text[16];
    int sock = -1;
    int tries = 0;
    int last_err = 0;

    if (dns_timeout) *dns_timeout = 0;
    if (dns_gai) *dns_gai = 0;
    if (!host || port <= 0) return -1;
    snprintf(port_text, sizeof(port_text), "%d", port);
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    {
        int gai = dns_resolve_timeout(host, port_text, &hints, &res, 5);
        if (gai == -2) {
            if (dns_timeout) *dns_timeout = 1;
            fprintf(stderr, "paho: DNS 解析超时(>5s) %s\n", host);
            return -1;
        }
        if (gai != 0) {
            if (dns_gai) *dns_gai = gai;
            fprintf(stderr, "paho: DNS 解析失败 %s: %s\n", host, gai_strerror(gai));
            return -1;
        }
    }

    for (it = res; it; it = it->ai_next) {
        int flags;
        int err = 0;
        socklen_t err_len = sizeof(err);
        fd_set wfds;
        struct timeval tv;

        tries++;
        sock = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (sock < 0) { last_err = errno; continue; }

        flags = fcntl(sock, F_GETFL, 0);
        fcntl(sock, F_SETFL, flags | O_NONBLOCK);
        if (connect(sock, it->ai_addr, it->ai_addrlen) != 0 && errno != EINPROGRESS) {
            last_err = errno;
            close(sock);
            sock = -1;
            continue;
        }

        FD_ZERO(&wfds);
        FD_SET(sock, &wfds);
        tv.tv_sec = timeout_sec;
        tv.tv_usec = 0;
        if (select(sock + 1, NULL, &wfds, NULL, &tv) <= 0) {
            last_err = errno ? errno : ETIMEDOUT;
            close(sock);
            sock = -1;
            continue;
        }
        if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &err, &err_len) != 0 || err != 0) {
            last_err = err ? err : (errno ? errno : EIO);
            close(sock);
            sock = -1;
            continue;
        }
        fcntl(sock, F_SETFL, flags);
        break;
    }

    freeaddrinfo(res);
    if (sock < 0)
        fprintf(stderr, "paho: TCP 连接失败 %s:%s (尝试 %d 个地址, errno=%d %s)\n",
                host, port_text, tries, last_err, strerror(last_err));
    return sock;
}

void NetworkInit(Network* n)
{
    if (!n) return;
    n->my_socket = -1;
    n->last_errno = 0;
    n->mqttread = paho_network_read;
    n->mqttwrite = paho_network_write;
}

int NetworkConnect(Network* n, char* addr, int port)
{
    int dns_to = 0, dns_gai = 0;
    if (!n) return -1;
    NetworkDisconnect(n);
    n->last_errno = 0;
    n->last_dns_timeout = 0;
    n->last_dns_gai = 0;
    n->my_socket = tcp_connect_timeout(addr, port, 5, &dns_to, &dns_gai);
    if (n->my_socket < 0) {
        n->last_dns_timeout = dns_to;
        n->last_dns_gai = dns_gai;
        return -1;
    }
    return 0;
}

void NetworkDisconnect(Network* n)
{
    if (!n) return;
    if (n->my_socket >= 0) {
        shutdown(n->my_socket, SHUT_RDWR);
        close(n->my_socket);
        n->my_socket = -1;
    }
}

int paho_network_read(Network* n, unsigned char* buffer, int len, int timeout_ms)
{
    int bytes = 0;
    if (!n || n->my_socket < 0 || !buffer || len <= 0) return -1;

    /* Paho 要求完整读满 len 字节（单次调用），带超时。
     * 注意：Paho 的 readPacket 把 "返回 0" 当作正常超时（无数据），
     *       把 "返回 <0" 当作错误并断开连接。
     *       因此超时无数据必须返回 0，只有真正错误才返回负值。 */
    while (bytes < len) {
        fd_set rfds;
        struct timeval tv;
        int rc;

        FD_ZERO(&rfds);
        FD_SET(n->my_socket, &rfds);
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        rc = select(n->my_socket + 1, &rfds, NULL, NULL, &tv);
        if (rc <= 0) {
            if (rc == 0) return bytes; /* 超时：返回已读字节(可能为0) */
            if (errno == EINTR) continue;
            return bytes;              /* 非致命错误：返回已读字节 */
        }

        rc = (int)recv(n->my_socket, buffer + bytes, (size_t)(len - bytes), 0);
        if (rc < 0) {
            if (errno == EINTR) continue;
            n->last_errno = errno;     /* 记录错误，供断开诊断 */
            return -1;                 /* 真正错误：返回负值 */
        }
        if (rc == 0) {
            n->last_errno = 0;         /* 对端关闭连接 */
            return -1;
        }
        bytes += rc;
    }
    return bytes;
}

int paho_network_write(Network* n, unsigned char* buffer, int len, int timeout_ms)
{
    int sent = 0;
    if (!n || n->my_socket < 0 || !buffer || len <= 0) return -1;

    while (sent < len) {
        fd_set wfds;
        struct timeval tv;
        int rc;

        FD_ZERO(&wfds);
        FD_SET(n->my_socket, &wfds);
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        rc = select(n->my_socket + 1, NULL, &wfds, NULL, &tv);
        if (rc <= 0) {
            if (rc == 0) return sent > 0 ? sent : -1;
            if (errno == EINTR) continue;
            n->last_errno = errno;     /* 记录错误，供断开诊断 */
            return sent > 0 ? sent : -1;
        }

        rc = (int)send(n->my_socket, buffer + sent, (size_t)(len - sent), MSG_NOSIGNAL);
        if (rc < 0) {
            if (errno == EINTR) continue;
            n->last_errno = errno;     /* 记录错误，供断开诊断（常见 EPIPE=对端已关） */
            return sent > 0 ? sent : -1;
        }
        if (rc == 0) return sent > 0 ? sent : -1;
        sent += rc;
    }
    return sent;
}
