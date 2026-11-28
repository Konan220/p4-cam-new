/**
 * @file rtc_sdp.c
 * @brief 最小 SDP 生成/解析 (H.264 + Opus, BUNDLE, rtcp-mux)
 */
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <stdlib.h>
#include "rtc_peer.h"

static int app(char *buf, int cap, int *pos, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *pos, (size_t)(cap - *pos), fmt, ap);
    va_end(ap);
    if (n < 0 || *pos + n >= cap) {
        return -1;
    }
    *pos += n;
    return 0;
}

int rtc_sdp_build_offer(char *buf, int cap, const char *ufrag, const char *pwd,
                        const char *fingerprint, uint32_t session_id)
{
    if (buf == NULL || cap <= 0 || ufrag == NULL || pwd == NULL || fingerprint == NULL) {
        return -1;
    }
    int pos = 0;
    buf[0] = 0;
    if (app(buf, cap, &pos, "v=0\r\n") ||
        app(buf, cap, &pos, "o=- %lu 2 IN IP4 0.0.0.0\r\n", (unsigned long)session_id) ||
        app(buf, cap, &pos, "s=-\r\n") ||
        app(buf, cap, &pos, "t=0 0\r\n") ||
        app(buf, cap, &pos, "a=group:BUNDLE 0\r\n") ||
        app(buf, cap, &pos, "a=msid-semantic: WMS\r\n") ||
        app(buf, cap, &pos, "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n") ||
        app(buf, cap, &pos, "c=IN IP4 0.0.0.0\r\n") ||
        app(buf, cap, &pos, "a=rtcp-mux\r\n") ||
        app(buf, cap, &pos, "a=mid:0\r\n") ||
        app(buf, cap, &pos, "a=sendonly\r\n") ||
        app(buf, cap, &pos, "a=ice-ufrag:%s\r\n", ufrag) ||
        app(buf, cap, &pos, "a=ice-pwd:%s\r\n", pwd) ||
        app(buf, cap, &pos, "a=fingerprint:%s\r\n", fingerprint) ||
        app(buf, cap, &pos, "a=setup:actpass\r\n") ||
        app(buf, cap, &pos, "a=rtpmap:96 H264/90000\r\n") ||
        /* ⚠️ profile-level-id 必须是 4.0 (42e028): 1080p25 = 8160 MBs / 204000 MB/s,
         * 已超过 Level 3.1 的 3600 MBs / 108000 MB/s。原来写 42e01f(3.1) —— Chrome
         * 宽容，但 Safari/iOS 会按 level 解析失败或拒绝解码。 */
        app(buf, cap, &pos, "a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;"
                            "profile-level-id=42e028\r\n") ||
        /* ⚠️ 必须显式宣告反馈能力, 否则浏览器不发这些 RTCP:
         *   - nack pli : 丢包/参考链断时请求关键帧 (我们没有它就只能等自然 GOP)
         *   - goog-remb: 接收端带宽估计 (之前 ABR 看不到网络反馈, 就是因为没宣告) */
        app(buf, cap, &pos, "a=rtcp-fb:96 nack\r\n") ||
        app(buf, cap, &pos, "a=rtcp-fb:96 nack pli\r\n") ||
        app(buf, cap, &pos, "a=rtcp-fb:96 goog-remb\r\n")) {
        // 纯视频会话: 原实现还带一条 opus 音频 m-line (产品决策已取消对讲), 现移除。
        return -1;
    }
    return pos;
}

static void copy_value(const char *line, const char *prefix, char *out, int cap)
{
    size_t pl = strlen(prefix);
    if (strncmp(line, prefix, pl) != 0) {
        return;
    }
    const char *v = line + pl;
    size_t n = strcspn(v, "\r\n");
    if (n >= (size_t)cap) {
        n = (size_t)cap - 1;
    }
    memcpy(out, v, n);
    out[n] = 0;
}

int rtc_sdp_parse_answer(const char *sdp, rtc_sdp_answer_t *out)
{
    if (sdp == NULL || out == NULL) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    const char *p = sdp;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        char line[512];
        if (len >= sizeof(line)) {
            len = sizeof(line) - 1;
        }
        memcpy(line, p, len);
        line[len] = 0;

        copy_value(line, "a=ice-ufrag:", out->ice_ufrag, sizeof(out->ice_ufrag));
        copy_value(line, "a=ice-pwd:", out->ice_pwd, sizeof(out->ice_pwd));
        copy_value(line, "a=fingerprint:", out->fingerprint, sizeof(out->fingerprint));
        copy_value(line, "a=setup:", out->setup, sizeof(out->setup));
        if (strncmp(line, "m=video ", 8) == 0) {
            out->video_port = atoi(line + 8);
        } else if (strncmp(line, "m=audio ", 8) == 0) {
            out->audio_port = atoi(line + 8);
        }
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
    if (out->ice_ufrag[0] == 0 || out->ice_pwd[0] == 0 || out->fingerprint[0] == 0) {
        return -2;
    }
    return 0;
}
