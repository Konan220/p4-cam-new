#define _GNU_SOURCE
#include "media/osd.h"
#include "core/log.h"
#include <imp/imp_isp.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define TAG "OSD"

#define OSD_LETTER_NUM    28
#define OSD_REGION_WIDTH  16
#define OSD_REGION_HEIGHT 34

/* 来自 bgramapinfo.c 的字体位图数据 */
extern const int gBgramapHight;
extern const int gBgramapWidthMax;
typedef struct {
    uint32_t  width;
    uint32_t *pdata;
} bitgrmapinfo_t;
extern bitgrmapinfo_t gBgramap[];

/* ====== 模块状态 ====== */
static int       g_osd_time_handle  = -1;
static uint32_t *g_osd_buf          = NULL;
static int       g_osd_attr_applied = 0;

static int g_osd_fps     = 0;
static int g_osd_bitrate = 0;
static pthread_mutex_t g_osd_mutex = PTHREAD_MUTEX_INITIALIZER;

static pthread_t    g_osd_thread_id;
static volatile int g_osd_running = 0;

/* ====== 渲染 ====== */

static void draw_timestamp(int fps, int bitrate_kbps)
{
    if (!g_osd_buf || g_osd_time_handle < 0) return;

    char time_str[32];
    char osd_str[64];
    time_t now;
    struct tm tm_now;
    int width = OSD_REGION_WIDTH * OSD_LETTER_NUM;
    int pen = 0, i, j;

    memset(g_osd_buf, 0, (size_t)(width * OSD_REGION_HEIGHT) * sizeof(uint32_t));
    time(&now);
    if (localtime_r(&now, &tm_now) == NULL) return;
    strftime(time_str, sizeof(time_str), "%Y-%m-%d %H:%M:%S", &tm_now);

    if (fps < 0)             fps = 0;
    if (fps > 999)           fps = 999;
    if (bitrate_kbps < 0)   bitrate_kbps = 0;
    if (bitrate_kbps > 9999) bitrate_kbps = 9999;

    snprintf(osd_str, sizeof(osd_str), "%s %03d %04d", time_str, fps, bitrate_kbps);

    for (i = 0; i < OSD_LETTER_NUM && osd_str[i] != '\0'; i++) {
        int idx = -1;
        if (osd_str[i] >= '0' && osd_str[i] <= '9') idx = osd_str[i] - '0';
        else if (osd_str[i] == '-') idx = 10;
        else if (osd_str[i] == ' ') idx = 11;
        else if (osd_str[i] == ':') idx = 12;
        if (idx < 0 || idx >= 13) continue;

        uint32_t *date_data = gBgramap[idx].pdata;
        int font_adv = (int)gBgramap[idx].width;
        if (!date_data || font_adv <= 0) continue;
        if (pen + font_adv > width) break;

        for (j = 0; j < OSD_REGION_HEIGHT; j++)
            memcpy(g_osd_buf + j * width + pen,
                   date_data + j * OSD_REGION_WIDTH,
                   (size_t)font_adv * sizeof(uint32_t));
        pen += font_adv;
    }
}

static int osd_apply_attr(void)
{
    if (!g_osd_buf || g_osd_time_handle < 0) return -1;

    int width = OSD_REGION_WIDTH * OSD_LETTER_NUM;
    IMPIspOsdAttrAsm asm_attr;
    memset(&asm_attr, 0, sizeof(asm_attr));
    asm_attr.type = ISP_OSD_REG_PIC;
    asm_attr.stsinglepicAttr.chnOSDAttr.osd_type                = IMP_ISP_PIC_ARGB_8888;
    asm_attr.stsinglepicAttr.chnOSDAttr.osd_argb_type           = IMP_ISP_ARGB_TYPE_BGRA;
    asm_attr.stsinglepicAttr.chnOSDAttr.osd_pixel_alpha_disable = IMPISP_TUNING_OPS_MODE_DISABLE;
    asm_attr.stsinglepicAttr.chnOSDAttr.osd_group               = 0;
    asm_attr.stsinglepicAttr.pic.pinum      = g_osd_time_handle;
    asm_attr.stsinglepicAttr.pic.osd_enable = 1;
    asm_attr.stsinglepicAttr.pic.osd_left   = 10;
    asm_attr.stsinglepicAttr.pic.osd_top    = 10;
    asm_attr.stsinglepicAttr.pic.osd_width  = width;
    asm_attr.stsinglepicAttr.pic.osd_height = OSD_REGION_HEIGHT;
    asm_attr.stsinglepicAttr.pic.osd_image  = (char *)g_osd_buf;
    asm_attr.stsinglepicAttr.pic.osd_stride = width * 4;

    if (IMP_ISP_Tuning_SetOsdRgnAttr(0, g_osd_time_handle, &asm_attr) < 0) {
        LOG_ERROR(TAG, "SetOsdRgnAttr failed, handle=%d", g_osd_time_handle);
        return -1;
    }
    if (!g_osd_attr_applied) {
        if (IMP_ISP_Tuning_ShowOsdRgn(0, g_osd_time_handle, 1) < 0) {
            LOG_ERROR(TAG, "ShowOsdRgn failed");
            return -1;
        }
        g_osd_attr_applied = 1;
    }
    return 0;
}

/* ====== 线程 ====== */

static void *osd_thread_func(void *arg)
{
    (void)arg;
    while (g_osd_running) {
        int fps, bitrate;
        pthread_mutex_lock(&g_osd_mutex);
        fps     = g_osd_fps;
        bitrate = g_osd_bitrate;
        pthread_mutex_unlock(&g_osd_mutex);

        if (g_osd_buf && g_osd_time_handle >= 0) {
            draw_timestamp(fps, bitrate);
            osd_apply_attr();
        }
        sleep(1);
    }
    return NULL;
}

/* ====== 对外接口 ====== */

int osd_init(void)
{
    int width = OSD_REGION_WIDTH * OSD_LETTER_NUM;
    if (g_osd_buf) return 0;

    g_osd_buf = (uint32_t *)calloc((size_t)(width * OSD_REGION_HEIGHT), sizeof(uint32_t));
    if (!g_osd_buf) {
        LOG_ERROR(TAG, "calloc OSD buffer failed");
        return -1;
    }
    g_osd_attr_applied = 0;

    g_osd_time_handle = IMP_ISP_Tuning_CreateOsdRgn(0, NULL);
    if (g_osd_time_handle < 0) {
        LOG_ERROR(TAG, "CreateOsdRgn failed");
        free(g_osd_buf);
        g_osd_buf = NULL;
        return -1;
    }
    LOG_INFO(TAG, "OSD region created: handle=%d", g_osd_time_handle);
    return 0;
}

void osd_deinit(void)
{
    if (g_osd_time_handle >= 0) {
        IMP_ISP_Tuning_ShowOsdRgn(0, g_osd_time_handle, 0);
        IMP_ISP_Tuning_DestroyOsdRgn(0, g_osd_time_handle);
        g_osd_time_handle = -1;
    }
    g_osd_attr_applied = 0;
    free(g_osd_buf);
    g_osd_buf = NULL;
}

int osd_start_thread(void)
{
    if (osd_init() < 0) {
        LOG_WARN(TAG, "osd_init failed, OSD disabled");
        return 0;  /* non-fatal */
    }
    g_osd_running = 1;
    if (pthread_create(&g_osd_thread_id, NULL, osd_thread_func, NULL) != 0) {
        LOG_ERROR(TAG, "pthread_create OSD thread failed");
        g_osd_running = 0;
        osd_deinit();
        return -1;
    }
    return 0;
}

void osd_stop_thread(void)
{
    if (g_osd_running) {
        g_osd_running = 0;
        pthread_join(g_osd_thread_id, NULL);
    }
    osd_deinit();
}

void osd_update_stats(int fps, int bitrate_kbps)
{
    pthread_mutex_lock(&g_osd_mutex);
    g_osd_fps     = fps;
    g_osd_bitrate = bitrate_kbps;
    pthread_mutex_unlock(&g_osd_mutex);
}
