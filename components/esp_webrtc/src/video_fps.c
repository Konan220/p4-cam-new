/**
 * @file video_fps.c
 * @brief 编码目标帧率的运行时状态 (两条编码路径共用)
 *
 * h264_direct.c 与 v4l2_m2m.c 二选一编译, 但 ABR / 业务侧都通过同一组
 * v4l2_m2m_get_fps()/set_fps() 改档, 所以状态和夹紧规则放在这个共用文件里。
 * 目标帧率限定 [M2M_FPS_MIN(15), M2M_FPS_MAX(25)], 默认 M2M_FPS_DEFAULT(20)。
 *
 * 手动优先: 外部调用 v4l2_m2m_set_fps() 进入 MANUAL 模式, 之后 ABR 的
 * v4l2_m2m_set_fps_auto() 不再覆盖 (会话/重连都保持), 直到显式 clear。
 */
#include "v4l2_m2m.h"

#include <stdatomic.h>
#include <stdbool.h>

#include "esp_log.h"

static const char *TAG = "VIDFPS";

static _Atomic int  s_fps_target = M2M_FPS_DEFAULT;
static _Atomic bool s_manual     = false;

/* 弱符号默认实现: 帧率只影响抽帧比例。直连 esp_h264 路径覆盖它, 把新 fps
 * 写进码控 (rc_set_bt_fps), 这样单帧预算 = bitrate/fps 真正变大。 */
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

bool v4l2_m2m_fps_is_manual(void)
{
    return atomic_load(&s_manual);
}

void v4l2_m2m_fps_clear_manual(void)
{
    atomic_store(&s_manual, false);
}

static int fps_apply(int fps, bool manual, const char *src)
{
    if (fps < M2M_FPS_MIN) {
        fps = M2M_FPS_MIN;
    }
    if (fps > M2M_FPS_MAX) {
        fps = M2M_FPS_MAX;
    }
    atomic_store(&s_manual, manual);
    int old = atomic_exchange(&s_fps_target, fps);
    if (old != fps) {
        ESP_LOGI(TAG, "target fps %d -> %d (%s, src=%d)", old, fps, src, M2M_SRC_FPS);
        v4l2_m2m_fps_changed(fps);
    }
    return fps;
}

/* 外部手动设置: 进入 MANUAL, 优先于自动控制 */
int v4l2_m2m_set_fps(int fps)
{
    return fps_apply(fps, true, "manual");
}

/* ABR 自动设置: 手动模式下不生效; 自动范围 [MIN, AUTO_MAX] */
int v4l2_m2m_set_fps_auto(int fps)
{
    if (atomic_load(&s_manual)) {
        return v4l2_m2m_get_fps();
    }
    if (fps > M2M_FPS_AUTO_MAX) {
        fps = M2M_FPS_AUTO_MAX;
    }
    return fps_apply(fps, false, "auto");
}
