/*
 * paho_platform.h - Paho embedded-c 平台抽象 (Timer + Network)
 *
 * 说明：
 *   - Timer 使用 CLOCK_MONOTONIC 单调时钟，避免 NTP 校时导致墙上时钟跳变
 *     使 MQTT 保活/超时判断失效（设备 RTC=1970，校时后 time() 突增几十亿秒）。
 *   - Network 基于 POSIX TCP socket，支持域名解析 + 非阻塞连接 + 超时。
 */
#ifndef PAHO_PLATFORM_H
#define PAHO_PLATFORM_H

/* 需在包含系统头前定义，确保 clock_gettime/CLOCK_MONOTONIC 可用 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <time.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <fcntl.h>

/* ---------- Timer（单调时钟） ---------- */
typedef struct Timer
{
    struct timespec end_time;
} Timer;

void TimerInit(Timer*);
char TimerIsExpired(Timer*);
void TimerCountdownMS(Timer*, unsigned int);
void TimerCountdown(Timer*, unsigned int);
int TimerLeftMS(Timer*);

/* ---------- Network（TCP） ---------- */
typedef struct Network
{
    int my_socket;
    int last_errno;         /* TCP 层最近错误（0=对端关闭） */
    int last_dns_timeout;   /* 1=DNS 解析超时 */
    int last_dns_gai;       /* getaddrinfo 错误码（0=无） */
    int (*mqttread) (struct Network*, unsigned char*, int, int);
    int (*mqttwrite) (struct Network*, unsigned char*, int, int);
} Network;

int paho_network_read(Network*, unsigned char*, int, int);
int paho_network_write(Network*, unsigned char*, int, int);

/* 连接 TCP 服务器（域名/IP + 端口，非阻塞 + 超时秒数） */
void NetworkInit(Network*);
int NetworkConnect(Network*, char*, int);
void NetworkDisconnect(Network*);

#endif /* PAHO_PLATFORM_H */
