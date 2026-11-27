# rtc_peer —— 自研 WebRTC 协议栈（移植自 p4cam components/av_webrtc/src/rtc + src/link）
#
# 目的：替换预编译的 esp_peer（libpeer_default.a 无源码）。esp_peer 在中继模式下
# ICE 提名固定 ~2.4s（库内部绑定重试节奏），而自研栈可在 TURN Allocate 后直接提名，
# 参考工程实测"点连接→出图"中继 ~1s。
#
# 编译开关：CONFIG_RTC_PEER_ENABLE（默认 n，关掉时不编译任何 .c，只用头文件）
# 运行开关：CONFIG_RTC_PEER_USE（默认 n，决定信令/媒体是否走本栈）

set(rtc_peer_srcs "")
if(CONFIG_RTC_PEER_ENABLE)
    list(APPEND rtc_peer_srcs
        "src/rtc_crypto.c"
        "src/rtc_dtls.c"
        "src/rtc_ice.c"
        "src/rtc_ice_checklist.c"
        "src/rtc_ice_transport.c"
        "src/rtc_link.c"
        "src/rtc_rtcp.c"
        "src/rtc_rtp.c"
        "src/rtc_sdp.c"
        "src/rtc_session.c"
        "src/rtc_srtp.c"
        "src/rtc_stun.c"
        "src/rtc_turn.c"
    )
    if(CONFIG_RTC_PEER_SELFTEST)
        list(APPEND rtc_peer_srcs "src/rtc_peer_selftest.c")
    endif()
else()
    # 关闭时也保留一个空实现的 TU，避免空静态库在部分 IDF 版本上告警
    list(APPEND rtc_peer_srcs "src/rtc_peer_idle.c")
endif()

idf_component_register(
    SRCS ${rtc_peer_srcs}
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
    REQUIRES
        mbedtls
        espressif__esp_libsrtp
        lwip
        esp_netif
        esp_timer
        esp_event
)
