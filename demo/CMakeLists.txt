cmake_minimum_required(VERSION 3.8)
project(camera_app_clean C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE MinSizeRel CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/system/bin)
set(CMAKE_C_FLAGS_MINSIZEREL "${CMAKE_C_FLAGS_MINSIZEREL} -Os -ffunction-sections -fdata-sections")
set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,--gc-sections -Wl,--strip-all -static-libgcc")
set(CMAKE_SKIP_RPATH TRUE)

set(FRESH_METARTC_ROOT "${CMAKE_SOURCE_DIR}/third_party/metaRTC-fresh-broken")
set(OLD_METARTC_ROOT "${CMAKE_SOURCE_DIR}/third_party/metaRTC")
set(METARTC_DEPS_ROOT "${CMAKE_SOURCE_DIR}/third_party/metartc-deps/install")
set(METARTC_LIB_ROOT "${FRESH_METARTC_ROOT}/bin/lib_mips")
# mbedTLS 2.28 LTS (proven working on Ingenic T32/T33 MIPS board)
# Avoids mbedtls_ctr_drbg_seed failures caused by mbedTLS 3.6 PSA/struct changes
set(MBEDTLS2_ROOT "${CMAKE_SOURCE_DIR}/third_party/mbedtls")
set(SRTP2_MIPS_DIR "${CMAKE_SOURCE_DIR}/third_party/libsrtp2-mips")
# quirc removed (QR scan functionality removed)

# ---- mbedTLS 2.28 from source (needs DTLS fragment reassembly for Chrome) ----
file(GLOB MBEDTLS_SOURCES "${MBEDTLS2_ROOT}/library/*.c")
list(FILTER MBEDTLS_SOURCES EXCLUDE REGEX "net_sockets\\.c$")
add_library(mbedtls2_s STATIC ${MBEDTLS_SOURCES})
target_include_directories(mbedtls2_s PUBLIC ${MBEDTLS2_ROOT}/include)
target_compile_definitions(mbedtls2_s PRIVATE
    MBEDTLS_SSL_DTLS_MAX_BUFFERING=32768
    MBEDTLS_SSL_IN_CONTENT_LEN=16384
    MBEDTLS_SSL_OUT_CONTENT_LEN=16384
)
target_compile_options(mbedtls2_s PRIVATE -Os -ffunction-sections -fdata-sections)
# Ingenic IMP 媒体库 (2.2.0 SDK board 目录)
# 应用位于 <sdk>/Application/camera_app，媒体库位于 <sdk>/board/Ingenic-SDK-T32╱T33/media/zh
set(INGENIC_MEDIA_ROOT "${CMAKE_SOURCE_DIR}/../../board/Ingenic-SDK-T32╱T33/media/zh")
set(INGENIC_IMP_INCLUDE_DIR "${INGENIC_MEDIA_ROOT}/include")
set(INGENIC_IMP_LIB_DIR "${INGENIC_MEDIA_ROOT}/lib/glibc")
set(INGENIC_IMP_STATIC_LIBS
    "${INGENIC_IMP_LIB_DIR}/libimp.a"
    "${INGENIC_IMP_LIB_DIR}/libalog.a"
    "${INGENIC_IMP_LIB_DIR}/libsysutils.a"
)
set(INGENIC_IMP_SHARED_LIBS
    "${INGENIC_IMP_LIB_DIR}/libimp.so"
    "${INGENIC_IMP_LIB_DIR}/libalog.so"
)
set(CAMERA_APP_TOOLCHAIN_USR_LIB "${CMAKE_FIND_ROOT_PATH}/usr/lib")
set(CAMERA_APP_CXX_STATIC_LIBS
    "${CAMERA_APP_TOOLCHAIN_USR_LIB}/libstdc++.a"
    "${CAMERA_APP_TOOLCHAIN_USR_LIB}/libatomic.a"
)
# Auto-detect IMP media support (enabled when cross-compiling with all required IMP libs)
if(CMAKE_CROSSCOMPILING AND
   EXISTS "${INGENIC_IMP_LIB_DIR}/libimp.a" AND
   EXISTS "${INGENIC_IMP_LIB_DIR}/libalog.a" AND
   EXISTS "${INGENIC_IMP_LIB_DIR}/libsysutils.a")
    set(CAMERA_APP_HAVE_IMP_MEDIA 1)
else()
    set(CAMERA_APP_HAVE_IMP_MEDIA 0)
endif()
set(AUDIO_SOURCE_DIR "${CMAKE_SOURCE_DIR}/AudioFile")
set(GENERATED_DIR "${CMAKE_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${GENERATED_DIR}")

set(VOICE_ASSET_FILES
    "${AUDIO_SOURCE_DIR}/device_ready.pcm"
    "${AUDIO_SOURCE_DIR}/factory_reset_done.pcm"
    "${AUDIO_SOURCE_DIR}/provision_enter.pcm"
    "${AUDIO_SOURCE_DIR}/wifi_connected.pcm"
    "${AUDIO_SOURCE_DIR}/wifi_connecting.pcm"
    "${AUDIO_SOURCE_DIR}/wifi_failed.pcm"
)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${VOICE_ASSET_FILES})
set(VOICE_ASSET_GENERATED_C "${GENERATED_DIR}/voice_assets.c")
set(VOICE_ASSET_SOURCE "#include \"voice/voice_assets.h\"\n\n")
set(VOICE_ASSET_TABLE "")
foreach(VOICE_ASSET_FILE IN LISTS VOICE_ASSET_FILES)
    if(EXISTS "${VOICE_ASSET_FILE}")
        get_filename_component(VOICE_ASSET_NAME "${VOICE_ASSET_FILE}" NAME)
        string(MAKE_C_IDENTIFIER "${VOICE_ASSET_NAME}" VOICE_ASSET_IDENT)
        file(READ "${VOICE_ASSET_FILE}" VOICE_ASSET_HEX HEX)
        string(REGEX REPLACE "([0-9A-Fa-f][0-9A-Fa-f])" "0x\\1," VOICE_ASSET_BYTES "${VOICE_ASSET_HEX}")
        string(REGEX REPLACE "((0x[0-9A-Fa-f][0-9A-Fa-f],){16})" "\\1\n    " VOICE_ASSET_BYTES "${VOICE_ASSET_BYTES}")
        string(APPEND VOICE_ASSET_SOURCE
            "static const unsigned char kVoiceAsset_${VOICE_ASSET_IDENT}[] = {\n    ${VOICE_ASSET_BYTES}\n};\n\n")
        string(APPEND VOICE_ASSET_TABLE
            "    { \"${VOICE_ASSET_NAME}\", kVoiceAsset_${VOICE_ASSET_IDENT}, sizeof(kVoiceAsset_${VOICE_ASSET_IDENT}) },\n")
    else()
        message(WARNING "Voice asset missing: ${VOICE_ASSET_FILE}")
    endif()
endforeach()
string(APPEND VOICE_ASSET_SOURCE
    "static const app_voice_asset_t kVoiceAssets[] = {\n${VOICE_ASSET_TABLE}};\n\n"
    "const app_voice_asset_t *voice_assets_get(size_t *count)\n"
    "{\n"
    "    if (count) *count = sizeof(kVoiceAssets) / sizeof(kVoiceAssets[0]);\n"
    "    return kVoiceAssets;\n"
    "}\n")
file(WRITE "${VOICE_ASSET_GENERATED_C}" "${VOICE_ASSET_SOURCE}")
if(CAMERA_APP_HAVE_IMP_MEDIA)
    set(QUIRC_SOURCES
        ${CMAKE_SOURCE_DIR}/third_party/quirc/quirc.c
        ${CMAKE_SOURCE_DIR}/third_party/quirc/decode.c
        ${CMAKE_SOURCE_DIR}/third_party/quirc/identify.c
        ${CMAKE_SOURCE_DIR}/third_party/quirc/version_db.c
    )
else()
    set(QUIRC_SOURCES "")
endif()
if(EXISTS "${OLD_METARTC_ROOT}/include/yangrtc/YangPeerConnection.h")
    set(CAMERA_APP_HAVE_FRESH_METARTC_SOURCE 1)
else()
    set(CAMERA_APP_HAVE_FRESH_METARTC_SOURCE 0)
endif()
if(EXISTS "${METARTC_DEPS_ROOT}/lib/libmbedtls.a" AND
   EXISTS "${METARTC_DEPS_ROOT}/lib/libmbedx509.a" AND
   EXISTS "${METARTC_DEPS_ROOT}/lib/libmbedcrypto.a" AND
   EXISTS "${METARTC_DEPS_ROOT}/lib/libsrtp2.a")
    set(CAMERA_APP_HAVE_METARTC_MBEDTLS_SRTP 1)
else()
    set(CAMERA_APP_HAVE_METARTC_MBEDTLS_SRTP 0)
endif()
if(CAMERA_APP_HAVE_FRESH_METARTC_SOURCE AND CAMERA_APP_HAVE_METARTC_MBEDTLS_SRTP AND
   EXISTS "${METARTC_LIB_ROOT}/libyangutil8.a" AND
   EXISTS "${METARTC_LIB_ROOT}/libmetartccore8.a")
    set(CAMERA_APP_HAVE_METARTC_LINKED 1)
else()
    set(CAMERA_APP_HAVE_METARTC_LINKED 0)
endif()
# Prefer source-compilation with mbedTLS 2.28 over precompiled .a with mbedTLS 3.6.
# The Ingenic T32/T33 board fails mbedtls_ctr_drbg_seed with mbedTLS 3.6.
if(CAMERA_APP_HAVE_FRESH_METARTC_SOURCE AND
   EXISTS "${MBEDTLS2_ROOT}/include/mbedtls/version.h" AND
   EXISTS "${MBEDTLS2_ROOT}/lib/libmbedcrypto.a" AND
   EXISTS "${MBEDTLS2_ROOT}/lib/libmbedtls.a" AND
   EXISTS "${MBEDTLS2_ROOT}/lib/libmbedx509.a" AND
   EXISTS "${SRTP2_MIPS_DIR}/libsrtp2.a")
    # Build OLD proven metaRTC source with mbedTLS 2.28 (no PSA crash on T32/T33)
    set(CAMERA_APP_BUILD_METARTC_FROM_SOURCE 1)
    # Ensure http_client.c is compiled even if metartc-deps is absent
    set(CAMERA_APP_HAVE_METARTC_MBEDTLS_SRTP 1)
else()
    set(CAMERA_APP_BUILD_METARTC_FROM_SOURCE 0)
endif()
if(CAMERA_APP_BUILD_METARTC_FROM_SOURCE)
    set(METARTC_CORE_SRC_DIR "${OLD_METARTC_ROOT}/libmetartccore8/src")
    set(METARTC_UTIL_SRC_DIR "${OLD_METARTC_ROOT}/libyangutil8/src")
    file(GLOB_RECURSE METARTC_RTC_SRCS
        ${METARTC_CORE_SRC_DIR}/yangssl/*.c
        ${METARTC_CORE_SRC_DIR}/yangrtc/*.c
        ${METARTC_CORE_SRC_DIR}/yangsdp/*.c
        ${METARTC_CORE_SRC_DIR}/yangpacer/*.c
        ${METARTC_CORE_SRC_DIR}/yangpush/*.c
        ${METARTC_CORE_SRC_DIR}/yangrtp/*.c
        ${METARTC_CORE_SRC_DIR}/yangice/*.c
        ${METARTC_CORE_SRC_DIR}/yangutil/sys/*.c
    )
    list(FILTER METARTC_RTC_SRCS EXCLUDE REGEX "YangDatachannel\\.c$")
    list(FILTER METARTC_RTC_SRCS EXCLUDE REGEX "YangSctp\\.c$")
    file(GLOB_RECURSE METARTC_UTIL_SRCS
        ${METARTC_UTIL_SRC_DIR}/yangutil/sys/*.c
        ${METARTC_UTIL_SRC_DIR}/yangutil/buffer2/*.c
        ${METARTC_UTIL_SRC_DIR}/yangjson/*.c
        ${METARTC_UTIL_SRC_DIR}/yangvideo/*.c
    )
    file(GLOB METARTC_STREAM_SRCS ${METARTC_CORE_SRC_DIR}/yangstream/*.c)
    add_library(metartccore8_s STATIC
        ${METARTC_RTC_SRCS}
        ${METARTC_UTIL_SRCS}
        ${METARTC_STREAM_SRCS}
    )
    target_include_directories(metartccore8_s PRIVATE
        ${OLD_METARTC_ROOT}/include
        ${OLD_METARTC_ROOT}/thirdparty/include
        ${OLD_METARTC_ROOT}/thirdparty/user_include
        ${OLD_METARTC_ROOT}/thirdparty/user_include/mbedtls2
        ${MBEDTLS2_ROOT}/include
        ${METARTC_CORE_SRC_DIR}
        ${METARTC_UTIL_SRC_DIR}
    )
    target_compile_definitions(metartccore8_s PRIVATE
        __STDC_FORMAT_MACROS
        _GNU_SOURCE
        Yang_Enable_Datachannel=0
        Yang_Enable_Openssl=0
        MBEDTLS_SSL_DTLS_MAX_BUFFERING=32768
        MBEDTLS_SSL_IN_CONTENT_LEN=16384
    )
    target_compile_options(metartccore8_s PRIVATE -Os -ffunction-sections -fdata-sections)
    message(STATUS "metaRTC: compiling from source with mbedTLS 2.28")
endif()
if(CAMERA_APP_HAVE_IMP_MEDIA)
    set(CAMERA_APP_HAVE_QUIRC 1)
    set(CAMERA_APP_MEDIA_BACKEND_SOURCES
        src/media/capture.c
        src/media/autoir.c
        src/media/osd.c
        src/media/bgramapinfo.c
        src/media/audio.c
        src/media/media_service.c
        src/provision/provision.c
        ${QUIRC_SOURCES}
    )
else()
    set(CAMERA_APP_HAVE_QUIRC 0)
    set(CAMERA_APP_MEDIA_BACKEND_SOURCES
        src/media/capture_stub.c
        src/media/autoir_stub.c
        src/media/osd_stub.c
        src/media/audio_stub.c
        src/media/media_service.c
        src/provision/provision_stub.c
    )
endif()

set(APP_SOURCES
    src/main.c
    src/mqtt/mqtt_adapter.c
    src/mqtt/paho_platform.c
    src/webrtc/webrtc_adapter.c
    src/core/app_config.c
    src/core/commands.c
    src/core/events.c
    src/core/log.c
    src/core/media.c
    src/core/runtime.c
    src/core/util.c
    src/signaling/signaling_service.c
    src/ota/ota_service.c
    src/platform/platform_service.c
    src/voice/voice_service.c
    src/watchdog/watchdog_service.c
    src/storage/tf_card_service.c
    ${CAMERA_APP_MEDIA_BACKEND_SOURCES}
    ${VOICE_ASSET_GENERATED_C}
)

add_executable(camera_app ${APP_SOURCES})
target_include_directories(camera_app PRIVATE ${CMAKE_SOURCE_DIR}/include)

# ---- Eclipse Paho embedded-c (MQTT 客户端) ----
# MQTTPacket: 协议编解码层; MQTTClient-C: 客户端 API 层
# 平台实现 (Timer/Network) 用自定义 paho_platform.c (CLOCK_MONOTONIC, 防 NTP 校时跳变)
set(PAHO_ROOT "${CMAKE_SOURCE_DIR}/third_party/paho.mqtt.embedded-c")
set(PAHO_PACKET_SOURCES
    ${PAHO_ROOT}/MQTTPacket/src/MQTTPacket.c
    ${PAHO_ROOT}/MQTTPacket/src/MQTTConnectClient.c
    ${PAHO_ROOT}/MQTTPacket/src/MQTTSubscribeClient.c
    ${PAHO_ROOT}/MQTTPacket/src/MQTTUnsubscribeClient.c
    ${PAHO_ROOT}/MQTTPacket/src/MQTTSerializePublish.c
    ${PAHO_ROOT}/MQTTPacket/src/MQTTDeserializePublish.c
    ${PAHO_ROOT}/MQTTPacket/src/MQTTFormat.c
)
add_library(paho_mqtt_static STATIC ${PAHO_PACKET_SOURCES} ${PAHO_ROOT}/MQTTClient-C/src/MQTTClient.c)
target_include_directories(paho_mqtt_static PUBLIC
    ${PAHO_ROOT}/MQTTPacket/src
    ${PAHO_ROOT}/MQTTClient-C/src
    ${CMAKE_SOURCE_DIR}/src/mqtt
)
target_compile_definitions(paho_mqtt_static PUBLIC
    MQTTCLIENT_PLATFORM_HEADER=paho_platform.h
    MQTTCLIENT_QOS1=1
)
# ⚠️ MQTTClient.h 用宏 include（#include xstr(MQTTCLIENT_PLATFORM_HEADER)）引入
# paho_platform.h，CMake 依赖扫描器跟踪不到 → paho_platform.h 变化（如 Network
# 结构加字段）不会触发 Paho 库重编 → 新旧布局错位，Paho 把字段当函数指针调用
# → SIGSEGV。显式声明依赖，防止再犯。
set_source_files_properties(${PAHO_ROOT}/MQTTClient-C/src/MQTTClient.c
    PROPERTIES OBJECT_DEPENDS "${CMAKE_SOURCE_DIR}/src/mqtt/paho_platform.h")
target_compile_options(paho_mqtt_static PRIVATE -Os -ffunction-sections -fdata-sections)

target_compile_definitions(camera_app PRIVATE
    CAMERA_APP_HAVE_EMBEDDED_VOICE_ASSETS=1
    MBEDTLS_SSL_DTLS_MAX_BUFFERING=32768
)
if(CAMERA_APP_HAVE_FRESH_METARTC_SOURCE)
    target_compile_definitions(camera_app PRIVATE CAMERA_APP_HAVE_FRESH_METARTC_SOURCE=1)
    target_include_directories(camera_app PRIVATE
        ${OLD_METARTC_ROOT}/include
        ${OLD_METARTC_ROOT}/thirdparty/user_include
    )
endif()
target_compile_definitions(camera_app PRIVATE CAMERA_APP_WEBRTC_DTLS_STACK="mbedtls+libsrtp")
if(CAMERA_APP_HAVE_METARTC_MBEDTLS_SRTP)
    target_compile_definitions(camera_app PRIVATE CAMERA_APP_HAVE_METARTC_MBEDTLS_SRTP=1)
    if(CAMERA_APP_BUILD_METARTC_FROM_SOURCE)
        # Use mbedTLS 2.28 headers when building from source
        target_include_directories(camera_app PRIVATE ${MBEDTLS2_ROOT}/include)
    else()
        target_include_directories(camera_app PRIVATE ${METARTC_DEPS_ROOT}/include)
    endif()
endif()
if(CAMERA_APP_HAVE_IMP_MEDIA)
    target_compile_definitions(camera_app PRIVATE
        CAMERA_APP_HAVE_IMP_MEDIA=1
        CAMERA_APP_HAVE_IMP_AUDIO=1
        CAMERA_APP_HAVE_QUIRC=1
    )
    target_include_directories(camera_app PRIVATE
        ${INGENIC_IMP_INCLUDE_DIR}
        ${CMAKE_SOURCE_DIR}/third_party/quirc
    )
    target_link_libraries(camera_app ${INGENIC_IMP_STATIC_LIBS})
    message(STATUS "IMP media enabled (static): ${INGENIC_IMP_STATIC_LIBS}")
endif()
if(CAMERA_APP_BUILD_METARTC_FROM_SOURCE)
    # Source-compiled metaRTC with mbedTLS 2.28 (fixes ctr_drbg_seed on T32/T33)
    target_compile_definitions(camera_app PRIVATE CAMERA_APP_HAVE_METARTC_LINKED=1)
    target_link_libraries(camera_app
        metartccore8_s
        mbedtls2_s
        ${SRTP2_MIPS_DIR}/libsrtp2.a
    )
elseif(CAMERA_APP_HAVE_METARTC_LINKED)
    target_compile_definitions(camera_app PRIVATE CAMERA_APP_HAVE_METARTC_LINKED=1)
    target_link_libraries(camera_app
        ${METARTC_LIB_ROOT}/libmetartccore8.a
        ${METARTC_LIB_ROOT}/libyangutil8.a
        ${METARTC_DEPS_ROOT}/lib/libsrtp2.a
        ${METARTC_DEPS_ROOT}/lib/libmbedtls.a
        ${METARTC_DEPS_ROOT}/lib/libmbedx509.a
        ${METARTC_DEPS_ROOT}/lib/libmbedcrypto.a
        ${METARTC_DEPS_ROOT}/lib/libp256m.a
        ${METARTC_DEPS_ROOT}/lib/libeverest.a
    )
endif()
# IMP audio is now part of the full media stack (CAMERA_APP_HAVE_IMP_MEDIA).
# Fallback: standalone IMP audio (dynamic linking) if full IMP media libs are absent.
if(NOT CAMERA_APP_HAVE_IMP_MEDIA AND CMAKE_CROSSCOMPILING AND
   EXISTS "${INGENIC_IMP_INCLUDE_DIR}/imp/imp_audio.h" AND
   EXISTS "${INGENIC_IMP_LIB_DIR}/libimp.so" AND
   EXISTS "${INGENIC_IMP_LIB_DIR}/libalog.so")
    target_compile_definitions(camera_app PRIVATE CAMERA_APP_HAVE_IMP_AUDIO=1)
    target_include_directories(camera_app PRIVATE ${INGENIC_IMP_INCLUDE_DIR})
    target_link_libraries(camera_app ${INGENIC_IMP_SHARED_LIBS})
    message(STATUS "IMP audio fallback (shared libs only)")
endif()
if(CAMERA_APP_HAVE_IMP_MEDIA AND EXISTS "${CAMERA_APP_TOOLCHAIN_USR_LIB}/libstdc++.a")
    target_link_libraries(camera_app ${CAMERA_APP_CXX_STATIC_LIBS})
endif()
target_link_libraries(camera_app paho_mqtt_static pthread m rt dl)

configure_file(
    ${CMAKE_SOURCE_DIR}/cmake/app_conf.in
    ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/app.conf
    COPYONLY
)
