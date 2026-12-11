/**
 * @file video_fps.c
 * @brief 编码目标帧率的运行时状态 (两条编码路径共用)
 *
 * h264_direct.c 与 v4l2_m2m.c 二选一编译, 但 ABR / 业务侧都通过同一组
 * v4l2_m2m_get_fps()/set_fps() 改档, 所以状态和夹紧规则放在这个共用文件里。
 * 目标帧率限定 [M2M_FPS_MIN, M2M_FPS_MAX], 默认 M2M_FPS_DEFAULT(22)。
 */
#include "v4l2_m2m.h"

#include <stdatomic.h>

#include "esp_log.h"

static const char *TAG = "VIDFPS";

static _Atomic int s_fps_target = M2M_FPS_DEFAULT;

/* 弱符号默认实现: 帧率只影响抽帧比例。直连 esp_h264 路径覆盖它, 把新 fps
 * 写进码控 (rc_set_bt_fps) 与 SPS, 这样单帧预算 = bitrate/fps 真正变大。 */
__attribute__((weak)) void v4l2_m2m_fps_changed(int fps)
{
    (void)fps;
}

int v4l2_m2m_get_fps(void)
{
    int fps = atomic_load(&s_fps_target);
    if (fps < M2M_FPS_MIN) {
        return M2M_FPS_MIN;
    }
    if (fps > M2M_FPS_MAX) {
        return M2M_FPS_MAX;
    }
    return fps;
}

int v4l2_m2m_set_fps(int fps)
{
    if (fps < M2M_FPS_MIN) {
        fps = M2M_FPS_MIN;
    }
    if (fps > M2M_FPS_MAX) {
        fps = M2M_FPS_MAX;
    }
    int old = atomic_exchange(&s_fps_target, fps);
    if (old != fps) {
        ESP_LOGI(TAG, "target fps %d -> %d (src=%d)", old, fps, M2M_SRC_FPS);
        v4l2_m2m_fps_changed(fps);
    }
    return fps;
}
