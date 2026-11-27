/**
 * @file rtc_ice_transport.c
 * @brief ICE 网络层: host 候选收集 + STUN Binding 查询
 */
#include <string.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <errno.h>
#include <sys/select.h>
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "lwip/netdb.h"
#include "rtc_peer.h"

#define TAG "RTC_ICE_NET"

int rtc_ice_gather_host(uint16_t bind_port, char *ip_out, int cap, uint16_t *port_out)
{
    if (ip_out == NULL || cap <= 0) {
        return -1;
    }
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip;
    if (netif == NULL || esp_netif_get_ip_info(netif, &ip) != ESP_OK || ip.ip.addr == 0) {
        return -0x10;   /* 无 IP (WiFi 未连) */
    }
    snprintf(ip_out, (size_t)cap, IPSTR, IP2STR(&ip.ip));

    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) {
        return -2;
    }
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = ip.ip.addr;
    a.sin_port = htons(bind_port);
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
        close(fd);
        return -3;
    }
    socklen_t len = sizeof(a);
    if (getsockname(fd, (struct sockaddr *)&a, &len) < 0) {
        close(fd);
        return -4;
    }
    if (port_out) {
        *port_out = ntohs(a.sin_port);
    }
    close(fd);
    return 0;
}

int rtc_ice_stun_query(const char *server, uint16_t port, int timeout_ms,
                       char *mapped_ip, int cap, uint16_t *mapped_port)
{
    if (server == NULL || mapped_ip == NULL || cap <= 0 || timeout_ms <= 0) {
        return -1;
    }
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    struct addrinfo *res = NULL;
    char ps[8];
    snprintf(ps, sizeof(ps), "%u", port);
    if (getaddrinfo(server, ps, &hints, &res) != 0 || res == NULL) {
        return -2;
    }
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) {
        freeaddrinfo(res);
        return -3;
    }
    uint8_t tid[12];
    for (int i = 0; i < 12; i++) {
        tid[i] = (uint8_t)esp_random();
    }
    uint8_t req[64];
    int n = rtc_stun_build_binding_request(req, sizeof(req), tid);
    if (n <= 0) {
        close(fd);
        freeaddrinfo(res);
        return -4;
    }
    sendto(fd, req, (size_t)n, 0, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    /* 注: 这里失败(ENOBUFS/EIO)只会导致拿不到 srflx 候选, 不影响 relay/P2P 主路径,
     * 不加重试; select() 超时会走 -5 分支并记日志。 */

    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(fd, &fds);
    int sel = select(fd + 1, &fds, NULL, NULL, &tv);
    int ret = -5;
    if (sel > 0) {
        uint8_t resp[512];
        int rl = (int)recv(fd, resp, sizeof(resp), 0);
        if (rl > 0) {
            uint8_t ip[4];
            uint16_t p = 0;
            if (rtc_stun_parse_binding_response(resp, rl, ip, &p) == 0) {
                snprintf(mapped_ip, (size_t)cap, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
                if (mapped_port) {
                    *mapped_port = p;
                }
                ret = 0;
            }
        }
    }
    close(fd);
    return ret;
}
