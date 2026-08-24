#include "core/services.h"
#include "core/log.h"
#include "core/runtime.h"
#include "core/config.h"
#include "media/capture.h"
#include "media/audio.h"
#include "webrtc/webrtc_adapter.h"
#include <stdio.h>
#include <string.h>

#define TAG "MEDIA_SVC"

static int g_video_playback_active;
static int g_video_use_h264;

static void on_video_frame(int use_h264, void *payload, int len, int is_keyframe, uint64_t ts)
{
    if (!g_video_playback_active || g_video_use_h264 != (use_h264 ? 1 : 0)) return;
    webrtc_adapter_push_video((const unsigned char *)payload, len, is_keyframe, ts);
}

static void on_audio_pcmu(const unsigned char *pcmu, int len)
{
    webrtc_adapter_push_audio_pcmu(pcmu, len);
}

void media_service_stop_video(void)
{
    if (!g_video_playback_active) return;
    g_video_playback_active = 0;
    capture_set_stream_mask(0);
    LOG_INFO(TAG, "Playback closed: encoders keep running");
}

int media_service_start_video(int use_h264)
{
    use_h264 = use_h264 ? 1 : 0;
    g_video_use_h264 = use_h264;
    g_video_playback_active = 1;
    capture_set_stream_mask(use_h264 ? CAPTURE_STREAM_H264 : CAPTURE_STREAM_H265);
    capture_request_idr();
    LOG_INFO(TAG, "Playback start: send %s stream", use_h264 ? "H.264" : "H.265");
    return 0;
}

void media_service_request_video_keyframe(void)
{
    if (!g_video_playback_active) return;
    capture_request_idr();
}

int media_service_start(app_context_t *ctx)
{
    app_config_t *cfg = &ctx->config;

    if (!cfg->media_enabled) {
        LOG_INFO(TAG, "Media disabled in config, skipping");
        return 0;
    }

    capture_config_t ccfg;
    memset(&ccfg, 0, sizeof(ccfg));
    snprintf(ccfg.sensor_name, sizeof(ccfg.sensor_name), "%s", cfg->sensor_name);
    ccfg.sensor_i2c_addr = cfg->sensor_i2c_addr;
    ccfg.width           = cfg->video_width;
    ccfg.height          = cfg->video_height;
    ccfg.fps_num         = cfg->video_fps_num;
    ccfg.fps_den         = cfg->video_fps_den;
    ccfg.bitrate_kbps    = cfg->video_bitrate_kbps;
    ccfg.fs_chn          = cfg->video_fs_chn;
    ccfg.enc_chn         = cfg->video_enc_chn;
    ccfg.use_h264        = cfg->video_use_h264;

    if (capture_init(&ccfg) < 0) {
        LOG_ERROR(TAG, "capture_init failed");
        return -1;
    }

    if (capture_start_stream(on_video_frame) < 0) {
        LOG_ERROR(TAG, "capture_start_stream failed");
        capture_deinit();
        return -1;
    }
    capture_set_stream_mask(0);

    if (cfg->audio_enabled) {
        if (audio_init(cfg->audio_dev, cfg->audio_chn,
                       cfg->audio_sample_rate, 1) == 0) {
            if (audio_start(on_audio_pcmu) < 0)
                LOG_WARN(TAG, "audio_start failed (non-fatal)");
        } else {
            LOG_WARN(TAG, "audio_init failed (non-fatal)");
        }
    }

    LOG_INFO(TAG, "Media service started (%dx%d @%d/%d fps, H.264/H.265 encoders always-on, %d kbps)",
             ccfg.width, ccfg.height,
             ccfg.fps_num, ccfg.fps_den,
             ccfg.bitrate_kbps);
    return 0;
}

void media_service_stop(app_context_t *ctx)
{
    (void)ctx;
    audio_stop();
    audio_deinit();
    media_service_stop_video();
    capture_set_stream_mask(0);
    capture_deinit();
    g_video_playback_active = 0;
    LOG_INFO(TAG, "Media service stopped");
}
