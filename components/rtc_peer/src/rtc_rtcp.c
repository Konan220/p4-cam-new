/**
 * @file rtc_rtcp.c
 * @brief RTCP 构包/解析 (RR / PLI / NACK)
 */
#include <stdint.h>
#include "rtc_peer.h"

#define RTCP_SR   200
#define RTCP_RR   201
#define RTCP_SDES 202
#define RTCP_BYE  203
#define RTCP_APP  204
#define RTCP_RTPFB 205
#define RTCP_PSFB  206

static inline void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static inline void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

int rtc_rtcp_build_rr(uint8_t *buf, int cap, uint32_t ssrc, uint32_t media_ssrc,
                      uint8_t fraction_lost, uint32_t cum_lost, uint32_t ext_highest_seq,
                      uint32_t jitter, uint32_t lsr, uint32_t dlsr)
{
    if (buf == NULL || cap < 32) {
        return -1;
    }
    buf[0] = 0x81;              /* V=2, RC=1 */
    buf[1] = RTCP_RR;
    wr16(buf + 2, 7);           /* (8 words) - 1 */
    wr32(buf + 4, ssrc);
    wr32(buf + 8, media_ssrc);
    uint32_t fl = ((uint32_t)(fraction_lost & 0xFF) << 24) | (cum_lost & 0xFFFFFF);
    wr32(buf + 12, fl);
    wr32(buf + 16, ext_highest_seq);
    wr32(buf + 20, jitter);
    wr32(buf + 24, lsr);
    wr32(buf + 28, dlsr);
    return 32;
}

int rtc_rtcp_build_pli(uint8_t *buf, int cap, uint32_t ssrc, uint32_t media_ssrc)
{
    if (buf == NULL || cap < 12) {
        return -1;
    }
    buf[0] = 0x81;              /* V=2, FMT=1 */
    buf[1] = RTCP_PSFB;
    wr16(buf + 2, 2);           /* (3 words) - 1 */
    wr32(buf + 4, ssrc);
    wr32(buf + 8, media_ssrc);
    return 12;
}

int rtc_rtcp_build_nack(uint8_t *buf, int cap, uint32_t ssrc, uint32_t media_ssrc,
                        uint16_t pid, uint16_t blp)
{
    if (buf == NULL || cap < 16) {
        return -1;
    }
    buf[0] = 0x81;              /* V=2, FMT=1 */
    buf[1] = RTCP_RTPFB;
    wr16(buf + 2, 3);           /* (4 words) - 1 */
    wr32(buf + 4, ssrc);
    wr32(buf + 8, media_ssrc);
    wr16(buf + 12, pid);
    wr16(buf + 14, blp);
    return 16;
}

int rtc_rtcp_parse(const uint8_t *buf, int len, uint8_t *pt, uint8_t *fmt, int *pkt_len)
{
    if (buf == NULL || len < 4) {
        return -1;
    }
    if ((buf[0] >> 6) != 2) {
        return -2;
    }
    int words = (((int)buf[2] << 8) | buf[3]) + 1;
    int n = words * 4;
    if (n > len || n < 4) {
        return -3;
    }
    if (pt) {
        *pt = buf[1];
    }
    if (fmt) {
        *fmt = buf[0] & 0x1F;
    }
    if (pkt_len) {
        *pkt_len = n;
    }
    return 0;
}
