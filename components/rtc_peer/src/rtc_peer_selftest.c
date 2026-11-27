/**
 * @file rtc_peer_selftest.c
 * @brief rtc_peer 鍗忚灞傝嚜妫€ (RTP FU-A / STUN XOR-MAPPED-ADDRESS)
 */
#include <string.h>
#include <stdio.h>
#include "esp_log.h"
#include "rtc_peer.h"
#include "rtc_ice_checklist.h"
#include "rtc_turn.h"
#include "rtc_dtls.h"

#define TAG "RTC_PEER"

static char s_err[320];

const char *rtc_peer_selftest_error(void)
{
    return s_err;
}

static int test_rtp(void)
{
    static uint8_t nal[3000];
    static uint8_t out[4096];
    int offs[8], sizes[8];
    for (int i = 0; i < (int)sizeof(nal); i++) {
        nal[i] = (uint8_t)i;
    }
    nal[0] = 0x65; /* IDR, NRI=3 */

    rtc_rtp_hdr_t hdr = {
        .seq = 1000,
        .ssrc = 0x11223344,
        .timestamp = 0x55667788,
        .pt = 96,
    };
    int n = rtc_rtp_pack_h264(nal, sizeof(nal), &hdr, 1200, out, sizeof(out),
                              offs, sizes, 8);
    if (n != 3) {
        ESP_LOGE(TAG, "RTP: expect 3 pkts, got %d", n);
        return -1;
    }
    /* 绗竴鍖? FU indicator = 0x60|28, FU header S=1 涓?type=5 */
    uint8_t *p0 = out + offs[0];
    if (p0[12] != 0x7C || p0[13] != 0x85) {
        ESP_LOGE(TAG, "RTP: bad FU-A start %02X %02X", p0[12], p0[13]);
        return -2;
    }
    /* 鏈€鍚庝竴鍖? E=1, 涓?marker 缃綅 */
    uint8_t *pl = out + offs[2];
    if (pl[13] != 0x45 || (pl[1] & 0x80) == 0) {
        ESP_LOGE(TAG, "RTP: bad FU-A end %02X marker=%d", pl[13], pl[1] >> 7);
        return -3;
    }
    /* 搴忓垪鍙烽€掑 3 娆?*/
    if (hdr.seq != 1003) {
        ESP_LOGE(TAG, "RTP: seq=%u, expect 1003", hdr.seq);
        return -4;
    }
    /* 鍒嗙墖杞借嵎鎬诲拰 = nal_len - 1 */
    int total = 0;
    for (int i = 0; i < n; i++) {
        total += sizes[i] - 14;
    }
    if (total != (int)sizeof(nal) - 1) {
        ESP_LOGE(TAG, "RTP: payload bytes %d, expect %d", total, (int)sizeof(nal) - 1);
        return -5;
    }
    ESP_LOGI(TAG, "RTP selftest OK (FU-A 3 pkts, seq 1000->1003)");
    return 0;
}

static int test_stun(void)
{
    uint8_t tid[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
    uint8_t req[32];
    int n = rtc_stun_build_binding_request(req, sizeof(req), tid);
    if (n != 20 || req[0] != 0x00 || req[1] != 0x01) {
        ESP_LOGE(TAG, "STUN: build request failed n=%d", n);
        return -1;
    }

    /* 鏋勯€?Binding Success + XOR-MAPPED-ADDRESS (192.168.1.10:5000) */
    uint8_t resp[32];
    const uint16_t port = 5000;
    const uint8_t ip[4] = {192, 168, 1, 10};
    memset(resp, 0, sizeof(resp));
    resp[0] = 0x01;
    resp[1] = 0x01;
    resp[2] = 0x00;
    resp[3] = 12; /* attr 4 + value 8 */
    resp[4] = 0x21; resp[5] = 0x12; resp[6] = 0xA4; resp[7] = 0x42;
    memcpy(resp + 8, tid, 12);
    resp[20] = 0x00; resp[21] = 0x20; /* XOR-MAPPED-ADDRESS */
    resp[22] = 0x00; resp[23] = 0x08;
    resp[24] = 0x00; resp[25] = 0x01;
    uint16_t xp = (uint16_t)(port ^ 0x2112);
    resp[26] = (uint8_t)(xp >> 8);
    resp[27] = (uint8_t)xp;
    uint32_t xa = ((uint32_t)ip[0] << 24 | (uint32_t)ip[1] << 16 |
                   (uint32_t)ip[2] << 8 | ip[3]) ^ 0x2112A442u;
    resp[28] = (uint8_t)(xa >> 24);
    resp[29] = (uint8_t)(xa >> 16);
    resp[30] = (uint8_t)(xa >> 8);
    resp[31] = (uint8_t)xa;

    uint8_t got_ip[4] = {0};
    uint16_t got_port = 0;
    int r = rtc_stun_parse_binding_response(resp, sizeof(resp), got_ip, &got_port);
    if (r != 0 || got_port != port || memcmp(got_ip, ip, 4) != 0) {
        ESP_LOGE(TAG, "STUN: parse failed r=%d port=%u ip=%u.%u.%u.%u",
                 r, got_port, got_ip[0], got_ip[1], got_ip[2], got_ip[3]);
        return -2;
    }
    ESP_LOGI(TAG, "STUN selftest OK (xor-mapped 192.168.1.10:5000)");
    return 0;
}

static int test_rtcp(void)
{
    uint8_t buf[64];
    int n = rtc_rtcp_build_rr(buf, sizeof(buf), 0x11111111, 0x22222222, 3, 100, 5000, 20, 0, 0);
    if (n != 32 || buf[1] != 201 || (buf[0] & 0x1F) != 1) {
        ESP_LOGE(TAG, "RTCP: bad RR n=%d pt=%d rc=%d", n, buf[1], buf[0] & 0x1F);
        return -1;
    }
    uint8_t pt = 0, fmt = 0;
    int plen = 0;
    if (rtc_rtcp_parse(buf, n, &pt, &fmt, &plen) != 0 || pt != 201 || plen != 32) {
        ESP_LOGE(TAG, "RTCP: parse RR failed");
        return -2;
    }
    n = rtc_rtcp_build_pli(buf, sizeof(buf), 0x11111111, 0x22222222);
    if (n != 12 || buf[1] != 206 || (buf[0] & 0x1F) != 1) {
        ESP_LOGE(TAG, "RTCP: bad PLI n=%d", n);
        return -3;
    }
    n = rtc_rtcp_build_nack(buf, sizeof(buf), 0x11111111, 0x22222222, 4321, 5);
    if (n != 16 || buf[1] != 205 || (((buf[12] << 8) | buf[13]) != 4321)) {
        ESP_LOGE(TAG, "RTCP: bad NACK n=%d", n);
        return -4;
    }
    ESP_LOGI(TAG, "RTCP selftest OK (RR/PLI/NACK)");
    return 0;
}

static int test_sdp(void)
{
    char offer[1024];
    int n = rtc_sdp_build_offer(offer, sizeof(offer), "ufrag1", "pwd1234567890",
                                "sha-256 AB:CD:EF", 12345);
    if (n <= 0) {
        ESP_LOGE(TAG, "SDP: build offer failed n=%d", n);
        return -1;
    }
    if (!strstr(offer, "a=mid:0") || !strstr(offer, "m=audio 9") ||
        !strstr(offer, "a=rtpmap:111 opus/48000/2")) {
        ESP_LOGE(TAG, "SDP: offer missing expected lines");
        return -2;
    }

    const char *ans =
        "v=0\r\n"
        "m=video 5000 UDP/TLS/RTP/SAVPF 96\r\n"
        "a=ice-ufrag:u1\r\n"
        "a=ice-pwd:p1\r\n"
        "a=fingerprint:sha-256 11:22\r\n"
        "a=setup:active\r\n"
        "m=audio 5001 UDP/TLS/RTP/SAVPF 111\r\n";
    rtc_sdp_answer_t a;
    if (rtc_sdp_parse_answer(ans, &a) != 0) {
        ESP_LOGE(TAG, "SDP: parse answer failed");
        return -3;
    }
    if (a.video_port != 5000 || a.audio_port != 5001) {
        ESP_LOGE(TAG, "SDP: bad ports %d/%d", a.video_port, a.audio_port);
        return -4;
    }
    if (strcmp(a.ice_ufrag, "u1") != 0 || strcmp(a.ice_pwd, "p1") != 0 ||
        strcmp(a.setup, "active") != 0) {
        ESP_LOGE(TAG, "SDP: bad ice/setup fields");
        return -5;
    }
    ESP_LOGI(TAG, "SDP selftest OK (offer %d B, answer ports %d/%d)", n, a.video_port, a.audio_port);
    return 0;
}

static int test_ice(void)
{
    uint8_t buf[256];
    uint8_t tid[12] = {0};
    int n = 0;
    if (rtc_ice_build_binding_request(buf, sizeof(buf), "abcd:wxyz", "secretpwd",
                                      0x7E0001FFu, tid, &n) != 0 || n < 64) {
        ESP_LOGE(TAG, "ICE: build binding request failed n=%d", n);
        return -1;
    }
    if (rtc_ice_verify_integrity(buf, n, "secretpwd") != 0) {
        ESP_LOGE(TAG, "ICE: MESSAGE-INTEGRITY verify failed");
        return -2;
    }
    if (rtc_ice_verify_integrity(buf, n, "wrongpwd") == 0) {
        ESP_LOGE(TAG, "ICE: wrong password accepted!");
        return -3;
    }
    char cand[128];
    if (rtc_ice_build_candidate(cand, sizeof(cand), "1", "192.168.1.10", 5000,
                                0x7E0001FFu, "host") < 0 || !strstr(cand, "typ host")) {
        ESP_LOGE(TAG, "ICE: candidate build failed: %s", cand);
        return -4;
    }
    uint64_t pp = rtc_ice_pair_priority(200, 100);
    if (pp != (((uint64_t)100 << 32) + 200u * 2u + 1u)) {
        ESP_LOGE(TAG, "ICE: pair priority wrong %llu", (unsigned long long)pp);
        return -5;
    }
    uint64_t arr[4] = {3, 9, 1, 5};
    rtc_ice_sort_pairs(arr, 4);
    if (arr[0] != 9 || arr[1] != 5 || arr[2] != 3 || arr[3] != 1) {
        ESP_LOGE(TAG, "ICE: sort pairs failed");
        return -6;
    }
    ESP_LOGI(TAG, "ICE selftest OK (MI/FINGERPRINT + candidate + pair priority)");
    return 0;
}

static int test_ice_net(void)
{
    char ip[32] = {0};
    uint16_t port = 0;
    int r = rtc_ice_gather_host(0, ip, sizeof(ip), &port);
    if (r == -0x10) {
        ESP_LOGW(TAG, "ICE net: no IP yet (WiFi not connected), skip");
        return 0;
    }
    if (r != 0 || strchr(ip, '.') == NULL || port == 0) {
        ESP_LOGE(TAG, "ICE net: gather host failed r=%d ip=%s port=%u", r, ip, port);
        return -1;
    }
    ESP_LOGI(TAG, "ICE net selftest OK (host %s:%u)", ip, port);
    return 0;
}

static int test_checklist(void)
{
    static rtc_ice_checklist_t cl;
    rtc_ice_checklist_init(&cl, "locufrag", "locpwdlocpwd", true, 0x1122334455667788ull);
    if (rtc_ice_checklist_add_local(&cl, "192.168.1.50", 50000, RTC_CAND_HOST) != 0) {
        ESP_LOGE(TAG, "CL: add_local failed");
        return -1;
    }
    rtc_ice_checklist_set_remote(&cl, "remufrag", "rempwdrempwd");
    if (rtc_ice_checklist_add_remote(&cl, "10.0.0.9", 60000, RTC_CAND_HOST, 0) <= 0) {
        ESP_LOGE(TAG, "CL: add_remote failed");
        return -2;
    }
    if (rtc_ice_checklist_start(&cl) != 0) {
        ESP_LOGE(TAG, "CL: start failed");
        return -3;
    }

    uint8_t buf[256];
    int n = 0;
    char dip[32] = {0};
    uint16_t dport = 0;
    int r = rtc_ice_checklist_tick(&cl, 1000, buf, sizeof(buf), &n, dip, sizeof(dip), &dport);
    if (r != 1 || n < 64 || strcmp(dip, "10.0.0.9") != 0 || dport != 60000) {
        ESP_LOGE(TAG, "CL: tick r=%d n=%d dst=%s:%u", r, n, dip, dport);
        return -4;
    }
    uint16_t mtype = 0;
    if (rtc_stun_msg_type(buf, n, &mtype, NULL) != 0 || mtype != 0x0001) {
        ESP_LOGE(TAG, "CL: bad msg type %04X", mtype);
        return -5;
    }
    if (rtc_ice_verify_integrity(buf, n, "rempwdrempwd") != 0) {
        ESP_LOGE(TAG, "CL: check MI not verifiable with remote pwd");
        return -6;
    }
    const uint8_t *un = NULL;
    uint16_t unlen = 0;
    const char *expect_user = "remufrag:locufrag";
    if (rtc_stun_find_attr(buf, n, 0x0006, &un, &unlen) != 0 ||
        unlen != (uint16_t)strlen(expect_user) ||
        memcmp(un, expect_user, unlen) != 0) {
        ESP_LOGE(TAG, "CL: username attr wrong (len=%u, expect %u)",
                 unlen, (unsigned)strlen(expect_user));
        return -7;
    }
    if (rtc_stun_find_attr(buf, n, 0x8029, NULL, NULL) != 0) {
        ESP_LOGE(TAG, "CL: ICE-CONTROLLING missing");
        return -8;
    }

    /* 浼€犲绔?Binding Success Response (tid 鍙栬嚜妫€鏌ュ寘, MI 鐢?remote pwd) */
    uint8_t resp[96];
    const uint8_t *tid = buf + 8;
    uint8_t rip[4] = {192, 168, 1, 50};
    int rl = 0;
    if (rtc_ice_build_response(resp, sizeof(resp), tid, rip, 50000,
                               "rempwdrempwd", &rl) != 0) {
        ESP_LOGE(TAG, "CL: build response failed");
        return -9;
    }
    uint8_t rresp[96];
    int rrl = 0;
    if (rtc_ice_checklist_on_stun(&cl, resp, rl, "10.0.0.9", 60000, 1200,
                                  rresp, sizeof(rresp), &rrl) != 0) {
        ESP_LOGE(TAG, "CL: on_stun(response) failed");
        return -10;
    }
    if (!rtc_ice_checklist_done(&cl)) {
        ESP_LOGE(TAG, "CL: pair not selected");
        return -11;
    }
    const rtc_ice_pair_t *p = rtc_ice_checklist_selected(&cl);
    if (p == NULL || p->state != RTC_PAIR_SUCCEEDED || p->rtt_ms != 200) {
        ESP_LOGE(TAG, "CL: bad selected pair state=%d rtt=%u",
                 p ? (int)p->state : -1, p ? p->rtt_ms : 0);
        return -12;
    }

    /* 浼€犲绔?Binding Request, 搴斿洖鍝嶅簲 */
    rtc_ice_check_params_t cp = {
        .username = "locufrag:remufrag",
        .pwd = "locpwdlocpwd",
        .priority = 0x7E0001FFu,
        .tie_breaker = 1,
        .controlling = 0,
        .use_candidate = 1,
        .tid = tid,
    };
    uint8_t req[256];
    int reqn = 0;
    if (rtc_ice_build_check(req, sizeof(req), &cp, &reqn) != 0) {
        ESP_LOGE(TAG, "CL: build peer request failed");
        return -13;
    }
    uint8_t out[128];
    int outn = 0;
    if (rtc_ice_checklist_on_stun(&cl, req, reqn, "10.0.0.9", 60000, 1300,
                                  out, sizeof(out), &outn) != 0 || outn <= 0) {
        ESP_LOGE(TAG, "CL: request not answered (outn=%d)", outn);
        return -14;
    }
    if (rtc_stun_msg_type(out, outn, &mtype, NULL) != 0 || mtype != 0x0101) {
        ESP_LOGE(TAG, "CL: response type %04X", mtype);
        return -15;
    }
    ESP_LOGI(TAG, "ICE checklist selftest OK (pair selected rtt=%ums, req answered)",
             p->rtt_ms);
    return 0;
}

static int test_turn(void)
{
    /* MD5 宸茬煡鍚戦噺 */
    uint8_t d[16];
    rtc_turn_md5(NULL, 0, d);
    const uint8_t md5_empty[16] = {0xd4, 0x1d, 0x8c, 0xd9, 0x8f, 0x00, 0xb2, 0x04,
                                   0xe9, 0x80, 0x09, 0x98, 0xec, 0xf8, 0x42, 0x7e};
    if (memcmp(d, md5_empty, 16) != 0) {
        ESP_LOGE(TAG, "TURN: MD5('') mismatch");
        return -1;
    }
    rtc_turn_md5((const uint8_t *)"abc", 3, d);
    const uint8_t md5_abc[16] = {0x90, 0x01, 0x50, 0x98, 0x3c, 0xd2, 0x4f, 0xb0,
                                 0xd6, 0x96, 0x3f, 0x7d, 0x28, 0xe1, 0x7f, 0x72};
    if (memcmp(d, md5_abc, 16) != 0) {
        ESP_LOGE(TAG, "TURN: MD5('abc') mismatch");
        return -2;
    }

    rtc_turn_ctx_t t;
    memset(&t, 0, sizeof(t));
    snprintf(t.username, sizeof(t.username), "device-002");
    snprintf(t.password, sizeof(t.password), "device-002");
    snprintf(t.realm, sizeof(t.realm), "makeiot");
    snprintf(t.nonce, sizeof(t.nonce), "abc123nonce");

    uint8_t buf[512];
    int n = 0;
    if (rtc_turn_allocate_request(&t, buf, sizeof(buf), &n) != 0 || n < 28) {
        ESP_LOGE(TAG, "TURN: allocate req failed n=%d", n);
        return -3;
    }
    uint16_t mt = 0;
    if (rtc_stun_msg_type(buf, n, &mt, NULL) != 0 || mt != 0x0003) {
        ESP_LOGE(TAG, "TURN: bad allocate type %04X", mt);
        return -4;
    }
    if (rtc_stun_find_attr(buf, n, 0x0019, NULL, NULL) != 0) {
        ESP_LOGE(TAG, "TURN: REQUESTED-TRANSPORT missing");
        return -5;
    }

    if (rtc_turn_allocate_auth_request(&t, buf, sizeof(buf), &n) != 0 || n < 96) {
        ESP_LOGE(TAG, "TURN: auth allocate failed n=%d", n);
        return -6;
    }
    if (rtc_stun_find_attr(buf, n, 0x0008, NULL, NULL) != 0) {
        ESP_LOGE(TAG, "TURN: MESSAGE-INTEGRITY missing");
        return -7;
    }
    if (rtc_stun_find_attr(buf, n, 0x8028, NULL, NULL) != 0) {
        ESP_LOGE(TAG, "TURN: FINGERPRINT missing");
        return -8;
    }

    if (rtc_turn_create_permission_request(&t, "203.0.113.7", buf, sizeof(buf), &n) != 0) {
        ESP_LOGE(TAG, "TURN: permission req failed");
        return -9;
    }
    if (rtc_stun_msg_type(buf, n, &mt, NULL) != 0 || mt != 0x0008) {
        ESP_LOGE(TAG, "TURN: bad permission type %04X", mt);
        return -10;
    }
    if (rtc_turn_channel_bind_request(&t, "203.0.113.7", 42000, 0x4001,
                                      buf, sizeof(buf), &n) != 0) {
        ESP_LOGE(TAG, "TURN: channel bind failed");
        return -11;
    }
    if (rtc_stun_msg_type(buf, n, &mt, NULL) != 0 || mt != 0x0009) {
        ESP_LOGE(TAG, "TURN: bad channel bind type %04X", mt);
        return -12;
    }

    /* ChannelData 寰€杩?*/
    uint8_t cd[64];
    int cdn = 0;
    const uint8_t payload[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    if (rtc_turn_channel_data(0x4001, payload, sizeof(payload), cd, sizeof(cd), &cdn) != 0) {
        ESP_LOGE(TAG, "TURN: channel data pack failed");
        return -13;
    }
    uint16_t ch = 0;
    int poff = 0;
    int pl = rtc_turn_parse_channel_data(cd, cdn, &ch, &poff);
    if (pl != 8 || ch != 0x4001 || poff != 4 || memcmp(cd + poff, payload, 8) != 0) {
        ESP_LOGE(TAG, "TURN: channel data parse failed pl=%d ch=%04X", pl, ch);
        return -14;
    }

    /* 浼€?Allocate Success Response: XOR-RELAYED-ADDRESS + LIFETIME */
    uint8_t rs[96];
    memset(rs, 0, sizeof(rs));
    rs[0] = 0x01; rs[1] = 0x03;
    rs[4] = 0x21; rs[5] = 0x12; rs[6] = 0xA4; rs[7] = 0x42;
    int off = 20;
    rs[20] = 0x00; rs[21] = 0x16; rs[22] = 0x00; rs[23] = 0x08;
    rs[24] = 0x00; rs[25] = 0x01;
    uint16_t xp = (uint16_t)(39000 ^ 0x2112);
    rs[26] = (uint8_t)(xp >> 8); rs[27] = (uint8_t)xp;
    uint32_t xa = ((uint32_t)203 << 24 | (uint32_t)0 << 16 | (uint32_t)113 << 8 | 7) ^ 0x2112A442u;
    rs[28] = (uint8_t)(xa >> 24); rs[29] = (uint8_t)(xa >> 16);
    rs[30] = (uint8_t)(xa >> 8);  rs[31] = (uint8_t)xa;
    off = 32;
    rs[off] = 0x00; rs[off + 1] = 0x0D; rs[off + 2] = 0x00; rs[off + 3] = 0x04;
    rs[off + 4] = 0x00; rs[off + 5] = 0x00; rs[off + 6] = 0x02; rs[off + 7] = 0x58; /* 600s */
    off += 8;
    rs[2] = (uint8_t)((off - 20) >> 8);
    rs[3] = (uint8_t)(off - 20);

    rtc_turn_ctx_t out;
    memset(&out, 0, sizeof(out));
    int pt = rtc_turn_parse(rs, off, &out);
    if (pt != 0x0103) {
        ESP_LOGE(TAG, "TURN: parse type %04X", pt);
        return -15;
    }
    if (strcmp(out.relay_ip, "203.0.113.7") != 0 || out.relay_port != 39000 ||
        out.lifetime != 600) {
        ESP_LOGE(TAG, "TURN: relay=%s:%u life=%u", out.relay_ip, out.relay_port, out.lifetime);
        return -16;
    }
    ESP_LOGI(TAG, "TURN selftest OK (MD5 + allocate/permission/bind + relay %s:%u)",
             out.relay_ip, out.relay_port);
    return 0;
}

int rtc_peer_selftest(void)
{
    s_err[0] = 0;
    int r1 = test_rtp();
    int r2 = test_stun();
    int r3 = test_rtcp();
    int r4 = test_sdp();
    int r5 = test_ice();
    int r6 = test_ice_net();
    int r7 = test_checklist();
    int r8 = test_turn();
    int r9 = rtc_dtls_selftest();
    if (r1 == 0 && r2 == 0 && r3 == 0 && r4 == 0 && r5 == 0 && r6 == 0 &&
        r7 == 0 && r8 == 0 && r9 == 0) {
        ESP_LOGI(TAG, "rtc_peer selftest PASS (rtp/stun/rtcp/sdp/ice/net/checklist/turn/dtls)");
        snprintf(s_err, sizeof(s_err), "PASS");
        return 0;
    }
    ESP_LOGE(TAG, "rtc_peer selftest FAIL (rtp=%d stun=%d rtcp=%d sdp=%d ice=%d net=%d "
             "cl=%d turn=%d dtls=%d)", r1, r2, r3, r4, r5, r6, r7, r8, r9);
    snprintf(s_err, sizeof(s_err),
             "rtp=%d,stun=%d,rtcp=%d,sdp=%d,ice=%d,net=%d,cl=%d,turn=%d,dtls=%d[%s]",
             r1, r2, r3, r4, r5, r6, r7, r8, r9, rtc_dtls_selftest_error());
    return -1;
}
