/**
 * @file rtc_rtp.c
 * @brief H.264 RTP 打包 (单 NAL + FU-A)
 */
#include <string.h>
#include <stdint.h>
#include "rtc_peer.h"

#define RTP_HDR_LEN 12
#define FU_A_TYPE   28

static inline void wr_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static inline void wr_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void write_rtp_hdr(uint8_t *p, const rtc_rtp_hdr_t *h, bool marker)
{
    p[0] = 0x80;                              /* V=2, P=0, X=0, CC=0 */
    p[1] = (uint8_t)((marker ? 0x80 : 0x00) | (h->pt & 0x7F));
    wr_be16(p + 2, h->seq);
    wr_be32(p + 4, h->timestamp);
    wr_be32(p + 8, h->ssrc);
}

int rtc_rtp_pack_h264(const uint8_t *nal, int nal_len, rtc_rtp_hdr_t *hdr,
                      int mtu, uint8_t *out, int out_cap,
                      int *offs, int *sizes, int max_pkts)
{
    if (nal == NULL || nal_len <= 0 || hdr == NULL || out == NULL || mtu <= RTP_HDR_LEN + 2) {
        return -1;
    }
    const int payload_max = mtu - RTP_HDR_LEN;
    int n = 0;
    int pos = 0;

    if (nal_len <= payload_max) {
        /* 单 NAL */
        if (out_cap < RTP_HDR_LEN + nal_len || n >= max_pkts) {
            return -1;
        }
        write_rtp_hdr(out, hdr, true);
        memcpy(out + RTP_HDR_LEN, nal, nal_len);
        if (offs)  offs[n] = 0;
        if (sizes) sizes[n] = RTP_HDR_LEN + nal_len;
        hdr->seq++;
        return 1;
    }

    /* FU-A 分片: indicator(1) + header(1) */
    const int frag_max = payload_max - 2;
    if (frag_max <= 0) {
        return -1;
    }
    const uint8_t nal_hdr = nal[0];
    const uint8_t nri = nal_hdr & 0x60;
    const uint8_t nal_type = nal_hdr & 0x1F;
    int remain = nal_len - 1;
    const uint8_t *src = nal + 1;

    while (remain > 0) {
        int chunk = remain > frag_max ? frag_max : remain;
        bool start = (pos == 0);
        bool end = (chunk == remain);
        int pkt_len = RTP_HDR_LEN + 2 + chunk;
        if (pos + pkt_len > out_cap || n >= max_pkts) {
            return -1;
        }
        uint8_t *p = out + pos;
        write_rtp_hdr(p, hdr, end);
        p[RTP_HDR_LEN] = (uint8_t)(nri | FU_A_TYPE);
        p[RTP_HDR_LEN + 1] = (uint8_t)((start ? 0x80 : 0x00) | (end ? 0x40 : 0x00) | nal_type);
        memcpy(p + RTP_HDR_LEN + 2, src, chunk);
        if (offs)  offs[n] = pos;
        if (sizes) sizes[n] = pkt_len;
        pos += pkt_len;
        src += chunk;
        remain -= chunk;
        hdr->seq++;
        n++;
    }
    return n;
}
