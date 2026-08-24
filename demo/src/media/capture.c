#define _GNU_SOURCE
#include "media/capture.h"
#include "media/autoir.h"
#include "media/osd.h"
#include "core/log.h"
#include <imp/imp_common.h>
#include <imp/imp_encoder.h>
#include <imp/imp_framesource.h>
#include <imp/imp_isp.h>
#include <imp/imp_log.h>
#include <imp/imp_system.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>

#define TAG "CAPTURE"
#define MAX_FRAME_SIZE (1024 * 1024)

#define ENC_SLOT_H264  0
#define ENC_SLOT_H265  1
#define ENC_SLOT_COUNT 2

/* H.265 NAL 单元类型 */
#define HEVC_NAL_IDR_W_RADL  19
#define HEVC_NAL_IDR_N_LP    20
#define HEVC_NAL_CRA_NUT     21
#define HEVC_NAL_VPS_NUT     32
#define HEVC_NAL_SPS_NUT     33
#define HEVC_NAL_PPS_NUT     34

#define AUTOIR_THREAD_ENABLE 1

typedef struct {
    int use_h264;
    int group;
    int chn;
    pthread_t thread;
    volatile int running;
    int group_created;
    int chn_created;
    int registered;
    int bound;
    int started;
    volatile int idr_requested;
} encoder_slot_t;

/* ====== 模块状态 ====== */
static IMPSensorInfo     g_sensor_info;
static capture_config_t  g_cfg;
static capture_stream_cb g_stream_cb      = NULL;
static volatile int      g_stream_mask    = 0;
static encoder_slot_t    g_enc_slots[ENC_SLOT_COUNT];

static int g_system_inited     = 0;
static int g_isp_opened        = 0;
static int g_sensor_added      = 0;
static int g_sensor_enabled    = 0;
static int g_tuning_enabled    = 0;
static int g_fs_created        = 0;
static int g_fs_enabled        = 0;

static int g_raw_mode          = 0;
static int g_raw_outw          = 0;
static int g_raw_outh          = 0;
static IMPFrameInfo *g_raw_last_frame  = NULL;

static int g_snap_depth_set    = 0;
static IMPFrameInfo *g_snap_last_frame = NULL;

/* ====== jffs2 校准文件预热 ====== */

static void prewarm_isp_calibration_files(const char *sensor_name)
{
    const char *modes[] = { "day", "night", NULL };
    int i;
    for (i = 0; modes[i]; i++) {
        char path[256];
        char buf[4096];
        int  fd;
        snprintf(path, sizeof(path), "/system/etc/sensor/%s-PRJ007-%s.bin",
                 sensor_name, modes[i]);
        fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        while (read(fd, buf, sizeof(buf)) > 0) {}
        close(fd);
        LOG_INFO(TAG, "Pre-warmed jffs2 cache: %s", path);
    }
}

static const char *codec_label(int use_h264)
{
    return use_h264 ? "H.264" : "H.265";
}

static void init_encoder_slots(void)
{
    memset(g_enc_slots, 0, sizeof(g_enc_slots));
    g_enc_slots[ENC_SLOT_H264].use_h264 = 1;
    g_enc_slots[ENC_SLOT_H264].group    = g_cfg.enc_chn;
    g_enc_slots[ENC_SLOT_H264].chn      = g_cfg.enc_chn;

    g_enc_slots[ENC_SLOT_H265].use_h264 = 0;
    g_enc_slots[ENC_SLOT_H265].group    = g_cfg.enc_chn + 1;
    g_enc_slots[ENC_SLOT_H265].chn      = g_cfg.enc_chn + 1;
}

static int slot_stream_mask(const encoder_slot_t *slot)
{
    return slot->use_h264 ? CAPTURE_STREAM_H264 : CAPTURE_STREAM_H265;
}

/* ====== 推流线程 ====== */

static void *stream_thread_func(void *arg)
{
    encoder_slot_t *slot = (encoder_slot_t *)arg;
    IMPEncoderStream stream;
    uint8_t  *frame_buf    = (uint8_t *)malloc(MAX_FRAME_SIZE);
    uint64_t  last_stat_ts = 0;
    int       frame_count  = 0;
    uint64_t  total_bytes  = 0;

    if (!frame_buf) {
        LOG_ERROR(TAG, "malloc frame buffer failed");
        return NULL;
    }

    while (slot->running) {
        /* 200ms 超时：slot->running=0 后 PollingStream 超时返回 -1，
         * 线程从循环顶 while(slot->running) 正常退出，不留悬空帧。
         * ★ 不在此处 break：PollingStream 返回成功后必须调 GetStream/ReleaseStream，
         *   否则留下 polled-but-not-gotten 帧，导致 StopRecvPic 永久挂起。 */
        if (IMP_Encoder_PollingStream(slot->chn, 200) < 0) {
            continue;
        }
        if (IMP_Encoder_GetStream(slot->chn, &stream, 1) < 0) {
            usleep(5000);
            continue;
        }

        size_t   frame_size  = 0;
        int      is_keyframe = 0;
        uint64_t ts          = 0;
        int      i;
        int      should_copy;

        /* 处理 IDR 请求 */
        if (slot->idr_requested) {
            slot->idr_requested = 0;
            IMP_Encoder_RequestIDR(slot->chn);
        }

        should_copy = (g_stream_cb != NULL) && ((g_stream_mask & slot_stream_mask(slot)) != 0);
        if (!should_copy) {
            IMP_Encoder_ReleaseStream(slot->chn, &stream);
            continue;
        }

        for (i = 0; i < stream.packCount; ++i) {
            IMPEncoderPack *pack = &stream.pack[i];
            if (pack->length == 0 || pack->virAddr == 0) continue;

            if (slot->use_h264) {
                if (pack->dataType.h264Type == IMP_H264_NAL_SLICE_IDR ||
                    pack->dataType.h264Type == IMP_H264_NAL_SPS ||
                    pack->dataType.h264Type == IMP_H264_NAL_PPS)
                    is_keyframe = 1;
            } else {
                if (pack->dataType.h265Type == HEVC_NAL_IDR_W_RADL ||
                    pack->dataType.h265Type == HEVC_NAL_IDR_N_LP   ||
                    pack->dataType.h265Type == HEVC_NAL_CRA_NUT    ||
                    pack->dataType.h265Type == HEVC_NAL_VPS_NUT    ||
                    pack->dataType.h265Type == HEVC_NAL_SPS_NUT    ||
                    pack->dataType.h265Type == HEVC_NAL_PPS_NUT)
                    is_keyframe = 1;
            }

            if (pack->length <= (size_t)MAX_FRAME_SIZE - frame_size) {
                memcpy(frame_buf + frame_size,
                       (void *)(uintptr_t)pack->virAddr, pack->length);
                frame_size += pack->length;
            } else {
                LOG_ERROR(TAG, "Frame overflow: cur=%zu pkt=%u", frame_size, pack->length);
                frame_size = 0;
                break;
            }
            ts = pack->timestamp;
        }

        if (g_stream_cb && frame_size > 0)
            g_stream_cb(slot->use_h264, frame_buf, (int)frame_size, is_keyframe, ts);

        frame_count++;
        total_bytes += frame_size;
        if (last_stat_ts == 0) last_stat_ts = ts;
        if (ts - last_stat_ts >= 1000000) {
            uint64_t elapsed = ts - last_stat_ts;
            int fps_i = (elapsed > 0) ? (int)((uint64_t)frame_count * 1000000ULL / elapsed) : 0;
            int bps_i = (elapsed > 0) ? (int)((uint64_t)total_bytes * 8000ULL   / elapsed) : 0;
            osd_update_stats(fps_i, bps_i);
            LOG_DEBUG(TAG, "帧率: %d fps, 码率: %d kbps", fps_i, bps_i);
            frame_count  = 0;
            total_bytes  = 0;
            last_stat_ts = ts;
        }

        IMP_Encoder_ReleaseStream(slot->chn, &stream);
    }

    free(frame_buf);
    return NULL;
}

/* ====== 编码器排空等待（替代固定 usleep） ======
 * 文档规定: "用户可以使用 IMP_Encoder_Query 接口来查询编码 Channel 码流 buffer 状态,
 * 确认码流 buffer 里的码流取完之后再反注册 Channel"。
 * 本函数在 StopRecvPic 之后调用, 轮询直到 work_done=1 且 leftPics=0 且 leftStreamFrames=0,
 * 或超过 timeout_ms 毫秒。轮询间隔 5ms。 */
static int wait_encoder_drained(int enc_chn, int timeout_ms)
{
    int waited_ms = 0;
    while (waited_ms < timeout_ms) {
        IMPEncoderCHNStat stat;
        memset(&stat, 0, sizeof(stat));
        if (IMP_Encoder_Query(enc_chn, &stat) == 0) {
            if (stat.work_done == 1 &&
                stat.leftPics == 0 &&
                stat.leftStreamFrames == 0) {
                LOG_INFO(TAG, "Encoder drained after %dms (leftPics=0, leftStreamFrames=0)",
                         waited_ms);
                return 0;
            }
            /* 还有未编码或未取走的帧 -> 取走丢弃，加速排空 */
            if (stat.leftStreamFrames > 0) {
                IMPEncoderStream s;
                if (IMP_Encoder_GetStream(enc_chn, &s, 0) == 0)
                    IMP_Encoder_ReleaseStream(enc_chn, &s);
            }
        }
        usleep(5000);
        waited_ms += 5;
    }
    LOG_WARN(TAG, "wait_encoder_drained timeout (%dms)", timeout_ms);
    return -1;
}

/* ====== 编码器参数填充 ====== */

static void fill_encoder_attr(IMPEncoderCHNAttr *enc, int use_h264)
{
    memset(enc, 0, sizeof(*enc));
    if (use_h264) {
        enc->encAttr.enType  = PT_H264;
        enc->encAttr.profile = 2; /* High profile — matches old app, browser accepts it */
    } else {
        enc->encAttr.enType  = PT_H265;
        enc->encAttr.profile = 1;
    }
    enc->encAttr.picWidth  = g_cfg.width;
    enc->encAttr.picHeight = g_cfg.height;
    enc->rcAttr.outFrmRate.frmRateNum = g_cfg.fps_num;
    enc->rcAttr.outFrmRate.frmRateDen = g_cfg.fps_den;
    enc->rcAttr.maxGop   = g_cfg.fps_num * 2;
    enc->rcAttr.attrRcMode.rcMode = ENC_RC_MODE_SMART;
    if (use_h264) {
        enc->rcAttr.attrRcMode.attrH264Smart.maxQp             = 45;
        enc->rcAttr.attrRcMode.attrH264Smart.minQp             = 15;
        enc->rcAttr.attrRcMode.attrH264Smart.blkQpEn           = 0;
        enc->rcAttr.attrRcMode.attrH264Smart.initialQp         = 35;
        enc->rcAttr.attrRcMode.attrH264Smart.maxIQp            = 45;
        enc->rcAttr.attrRcMode.attrH264Smart.minIQp            = 15;
        enc->rcAttr.attrRcMode.attrH264Smart.maxBitRate        = g_cfg.bitrate_kbps;
        enc->rcAttr.attrRcMode.attrH264Smart.iBiasLvl          = 0;
        enc->rcAttr.attrRcMode.attrH264Smart.changePos         = 80;
        enc->rcAttr.attrRcMode.attrH264Smart.staticTime        = 2;
        enc->rcAttr.attrRcMode.attrH264Smart.qualityLvl        = 6;
        enc->rcAttr.attrRcMode.attrH264Smart.maxIprop          = 100;
        enc->rcAttr.attrRcMode.attrH264Smart.minIprop          = 1;
        enc->rcAttr.attrRcMode.attrH264Smart.minStillRate      = 25;
        enc->rcAttr.attrRcMode.attrH264Smart.maxStillQp        = 35;
        enc->rcAttr.attrRcMode.attrH264Smart.superSmartEn      = 0;
        enc->rcAttr.attrRcMode.attrH264Smart.supSmtStillLvl    = 5;
        enc->rcAttr.attrRcMode.attrH264Smart.supSmtStillRateLvl = 2;
        enc->rcAttr.attrRcMode.attrH264Smart.maxSupSmtStillRate = 20;
        enc->rcAttr.attrRcMode.attrH264Smart.maxIPictureSize   = g_cfg.bitrate_kbps * 6 / 5;
        enc->rcAttr.attrRcMode.attrH264Smart.maxPPictureSize   = g_cfg.bitrate_kbps * 3 / 5;
    } else {
        enc->rcAttr.attrRcMode.attrH265Smart.maxQp             = 45;
        enc->rcAttr.attrRcMode.attrH265Smart.minQp             = 15;
        enc->rcAttr.attrRcMode.attrH265Smart.blkQpEn           = 0;
        enc->rcAttr.attrRcMode.attrH265Smart.initialQp         = 35;
        enc->rcAttr.attrRcMode.attrH265Smart.maxIQp            = 45;
        enc->rcAttr.attrRcMode.attrH265Smart.minIQp            = 15;
        enc->rcAttr.attrRcMode.attrH265Smart.maxBitRate        = g_cfg.bitrate_kbps;
        enc->rcAttr.attrRcMode.attrH265Smart.iBiasLvl          = 0;
        enc->rcAttr.attrRcMode.attrH265Smart.changePos         = 80;
        enc->rcAttr.attrRcMode.attrH265Smart.staticTime        = 2;
        enc->rcAttr.attrRcMode.attrH265Smart.qualityLvl        = 6;
        enc->rcAttr.attrRcMode.attrH265Smart.maxIprop          = 100;
        enc->rcAttr.attrRcMode.attrH265Smart.minIprop          = 1;
        enc->rcAttr.attrRcMode.attrH265Smart.minStillRate      = 25;
        enc->rcAttr.attrRcMode.attrH265Smart.maxStillQp        = 35;
        enc->rcAttr.attrRcMode.attrH265Smart.superSmartEn      = 0;
        enc->rcAttr.attrRcMode.attrH265Smart.supSmtStillLvl    = 5;
        enc->rcAttr.attrRcMode.attrH265Smart.supSmtStillRateLvl = 2;
        enc->rcAttr.attrRcMode.attrH265Smart.maxSupSmtStillRate = 20;
        enc->rcAttr.attrRcMode.attrH265Smart.maxIPictureSize   = g_cfg.bitrate_kbps * 6 / 5;
        enc->rcAttr.attrRcMode.attrH265Smart.maxPPictureSize   = g_cfg.bitrate_kbps * 3 / 5;
    }
}

/* ====== 编码器生命周期（内部辅助，与 FS/ISP 生命周期独立） ====== */

static void encoder_destroy_slot(encoder_slot_t *slot)
{
    if (slot->bound) {
        IMPCell fs_cell  = { DEV_ID_FS,  g_cfg.fs_chn,  0 };
        IMPCell enc_cell = { DEV_ID_ENC, slot->group, 0 };
        IMP_System_UnBind(&fs_cell, &enc_cell);
        slot->bound = 0;
        LOG_INFO(TAG, "encoder_destroy_%s: UnBind done", codec_label(slot->use_h264));
    }
    if (slot->registered)    { IMP_Encoder_UnRegisterChn(slot->chn);  slot->registered    = 0; }
    if (slot->chn_created)   { IMP_Encoder_DestroyChn(slot->chn);     slot->chn_created   = 0; }
    if (slot->group_created) { IMP_Encoder_DestroyGroup(slot->group); slot->group_created = 0; }
    LOG_INFO(TAG, "encoder_destroy_%s: done", codec_label(slot->use_h264));
}

static int encoder_create_slot(encoder_slot_t *slot)
{
    IMPEncoderCHNAttr enc;
    LOG_INFO(TAG, "encoder_create_%s: CreateGroup(group=%d chn=%d)",
             codec_label(slot->use_h264), slot->group, slot->chn);
    if (IMP_Encoder_CreateGroup(slot->group) < 0) goto fail;
    slot->group_created = 1;
    fill_encoder_attr(&enc, slot->use_h264);
    if (IMP_Encoder_CreateChn(slot->chn, &enc) < 0) goto fail;
    slot->chn_created = 1;
    if (IMP_Encoder_RegisterChn(slot->group, slot->chn) < 0) goto fail;
    slot->registered = 1;
    {
        IMPCell fs_cell  = { DEV_ID_FS,  g_cfg.fs_chn,  0 };
        IMPCell enc_cell = { DEV_ID_ENC, slot->group, 0 };
        if (IMP_System_Bind(&fs_cell, &enc_cell) < 0) goto fail;
        slot->bound = 1;
    }
    LOG_INFO(TAG, "encoder_create_%s: ready", codec_label(slot->use_h264));
    return 0;
fail:
    encoder_destroy_slot(slot);
    return -1;
}

static int encoder_create_all(void)
{
    int i;
    for (i = 0; i < ENC_SLOT_COUNT; i++) {
        if (encoder_create_slot(&g_enc_slots[i]) < 0) {
            int j;
            for (j = i - 1; j >= 0; j--)
                encoder_destroy_slot(&g_enc_slots[j]);
            return -1;
        }
    }
    return 0;
}

/* ====== 对外接口 ====== */

int capture_init(const capture_config_t *cfg)
{
    if (!cfg) return -1;

    g_cfg = *cfg;
    init_encoder_slots();

    prewarm_isp_calibration_files(g_cfg.sensor_name);

    memset(&g_sensor_info, 0, sizeof(g_sensor_info));
    snprintf(g_sensor_info.name,     sizeof(g_sensor_info.name),     "%s", g_cfg.sensor_name);
    snprintf(g_sensor_info.i2c.type, sizeof(g_sensor_info.i2c.type), "%s", g_cfg.sensor_name);
    g_sensor_info.cbus_type          = TX_SENSOR_CONTROL_INTERFACE_I2C;
    g_sensor_info.i2c.addr           = g_cfg.sensor_i2c_addr;
    g_sensor_info.i2c.i2c_adapter_id = 0;
    g_sensor_info.rst_gpio           = -1;
    g_sensor_info.pwdn_gpio          = -1;
    g_sensor_info.power_gpio         = -1;
    g_sensor_info.switch_gpio        = -1;
    g_sensor_info.switch_gpio_state  = -1;
    g_sensor_info.sensor_id          = 0;
    g_sensor_info.video_interface    = IMPISP_SENSOR_VI_MIPI_CSI0;
    g_sensor_info.mclk               = IMPISP_SENSOR_MCLK0;
    g_sensor_info.default_boot       = 0;
    g_sensor_info.fps.num            = (uint32_t)g_cfg.fps_num;
    g_sensor_info.fps.den            = (uint32_t)g_cfg.fps_den;

    /* OSD 内存池必须在 IMP_ISP_Open 之前设置 */
    if (IMP_ISP_Tuning_SetOsdPoolSize(512 * 1024) < 0)
        LOG_WARN(TAG, "SetOsdPoolSize failed (non-fatal)");

    if (IMP_ISP_Open() < 0) goto fail;
    g_isp_opened = 1;

    /* 注册日夜模式校准 bin 路径（必须在 AddSensor 之前） */
    {
        IMPISPDefaultBinAttr bin;
        memset(&bin, 0, sizeof(bin));

        bin.mode = IMPISP_BIN_MODE_DAY;
        snprintf(bin.bname, sizeof(bin.bname),
                 "/system/etc/sensor/%s-PRJ007-day.bin", g_cfg.sensor_name);
        if (IMP_ISP_SetDefaultBinPath(IMPVI_MAIN, &bin) < 0)
            LOG_WARN(TAG, "SetDefaultBinPath(day) failed");

        bin.mode = IMPISP_BIN_MODE_NIGHT;
        snprintf(bin.bname, sizeof(bin.bname),
                 "/system/etc/sensor/%s-PRJ007-night.bin", g_cfg.sensor_name);
        if (IMP_ISP_SetDefaultBinPath(IMPVI_MAIN, &bin) < 0)
            LOG_WARN(TAG, "SetDefaultBinPath(night) failed");
    }

    if (IMP_ISP_AddSensor(IMPVI_MAIN, &g_sensor_info) < 0) goto fail;
    g_sensor_added = 1;

    /* 注册客户端 AWB 回调（必须在 EnableSensor 之前）以绕开 BNEL 崩溃 */
    if (IMP_ISP_SetAwbAlgoFunc(IMPVI_MAIN, autoir_get_client_awb_func()) != 0)
        LOG_WARN(TAG, "SetAwbAlgoFunc failed (non-fatal, AWB may crash)");
    else
        LOG_INFO(TAG, "Client AWB registered (gray-world, bypasses SIMD AWB)");

    if (IMP_ISP_EnableSensor(IMPVI_MAIN, &g_sensor_info) < 0) goto fail;
    g_sensor_enabled = 1;

    if (IMP_System_Init() < 0) goto fail;
    g_system_inited = 1;

    if (IMP_ISP_EnableTuning() < 0) {
        LOG_ERROR(TAG, "IMP_ISP_EnableTuning failed");
        goto fail;
    }
    g_tuning_enabled = 1;

    {
        unsigned char value = 128;
        IMP_ISP_Tuning_SetContrast(IMPVI_MAIN, &value);
        IMP_ISP_Tuning_SetSharpness(IMPVI_MAIN, &value);
        IMP_ISP_Tuning_SetSaturation(IMPVI_MAIN, &value);
        IMP_ISP_Tuning_SetBrightness(IMPVI_MAIN, &value);
    }

    {
        IMPISPSensorFps fps = { (uint32_t)g_cfg.fps_num, (uint32_t)g_cfg.fps_den };
        if (IMP_ISP_Tuning_SetSensorFPS(IMPVI_MAIN, &fps) < 0) {
            LOG_ERROR(TAG, "SetSensorFPS failed");
            goto fail;
        }
    }

    /* ---- 锁定帧率: 限制 AE 最大曝光时间, 防止低光照下 sensor 自动降帧 ----
     * 仅在正常推流模式下生效；raw/QR 扫码模式跳过，保留 AE 全自动，
     * 否则室内暗光下图像过暗，quirc 找不到二维码。 */
    if (!g_raw_mode) {
        IMPISPAEExprInfo ae;
        memset(&ae, 0, sizeof(ae));
        if (IMP_ISP_Tuning_GetAeExprInfo(IMPVI_MAIN, &ae) == 0) {
            uint32_t frame_us = (g_cfg.fps_num > 0)
                ? (uint32_t)(1000000ULL * (uint64_t)g_cfg.fps_den / (uint64_t)g_cfg.fps_num)
                : 33333u;
            uint32_t max_exp_us = (frame_us * 9) / 10; /* 90% of frame period */
            ae.AeIntegrationTimeUnit       = ISP_CORE_EXPR_UNIT_US;
            ae.AeMaxIntegrationTimeMode    = IMPISP_TUNING_OPS_TYPE_MANUAL;
            ae.AeMaxIntegrationTime        = max_exp_us;
            if (IMP_ISP_Tuning_SetAeExprInfo(IMPVI_MAIN, &ae) < 0)
                LOG_WARN(TAG, "SetAeExprInfo (MaxIntegrationTime=%uus) failed", max_exp_us);
            else
                LOG_INFO(TAG, "AeMaxIntegrationTime locked to %uus (fps=%d/%d)",
                         max_exp_us, g_cfg.fps_num, g_cfg.fps_den);
        } else {
            LOG_WARN(TAG, "GetAeExprInfo failed (non-fatal, fps may drop in low light)");
        }
    } else {
        LOG_INFO(TAG, "raw/QR mode: AE fully automatic (no integration time limit)");
    }

    LOG_INFO(TAG, "ISP ready, fps=%d/%d", g_cfg.fps_num, g_cfg.fps_den);

    {
        IMPFSChnAttr fs;
        memset(&fs, 0, sizeof(fs));
        fs.pixFmt        = PIX_FMT_NV12;
        fs.outFrmRateNum = g_cfg.fps_num;
        fs.outFrmRateDen = g_cfg.fps_den;
        fs.nrVBs         = 2;
        fs.type          = FS_PHY_CHANNEL;
        fs.crop.enable   = 0;
        fs.scaler.enable = 0;
        fs.picWidth      = g_cfg.width;
        fs.picHeight     = g_cfg.height;

        if (g_raw_mode && g_raw_outw > 0 && g_raw_outh > 0 &&
            (g_raw_outw != g_cfg.width || g_raw_outh != g_cfg.height)) {
            fs.scaler.enable    = 1;
            fs.scaler.outwidth  = g_raw_outw;
            fs.scaler.outheight = g_raw_outh;
        }
        if (IMP_FrameSource_CreateChn(g_cfg.fs_chn, &fs) < 0) goto fail;
        g_fs_created = 1;
    }

    if (g_raw_mode) {
        if (IMP_FrameSource_EnableChn(g_cfg.fs_chn) < 0) goto fail;
        g_fs_enabled = 1;
        int depth = 2;
        if (IMP_FrameSource_SetFrameDepth(g_cfg.fs_chn, depth) < 0)
            LOG_WARN(TAG, "SetFrameDepth(%d) failed", depth);
        LOG_INFO(TAG, "raw NV12 capture ready (fs_chn=%d)", g_cfg.fs_chn);
        return 0;
    }

    /* FS 在 init 时立即启动，全生命周期常驻（仅 capture_deinit 时销毁）
     * 编码器在 capture_start_stream 时按 codec 配置按需创建 */
    if (IMP_FrameSource_EnableChn(g_cfg.fs_chn) < 0) goto fail;
    g_fs_enabled = 1;
    LOG_INFO(TAG, "capture_init: FS enabled (video stream always running)");
    return 0;
fail:
    capture_deinit();
    return -1;
}

int capture_start_stream(capture_stream_cb cb)
{
    int i;
    int already_started = 0;

    g_stream_cb = cb;

    for (i = 0; i < ENC_SLOT_COUNT; i++) {
        if (g_enc_slots[i].started || g_enc_slots[i].thread) {
            already_started = 1;
            break;
        }
    }
    if (already_started) return 0;

    /* H.264/H.265 双编码器常驻：播放只选择发送哪一路码流 */
    if (encoder_create_all() < 0) return -1;

    if (!g_fs_enabled) {
        if (IMP_FrameSource_EnableChn(g_cfg.fs_chn) < 0) return -1;
        g_fs_enabled = 1;
    }

    for (i = 0; i < ENC_SLOT_COUNT; i++) {
        encoder_slot_t *slot = &g_enc_slots[i];
        if (IMP_Encoder_StartRecvPic(slot->chn) < 0) {
            capture_stop_stream();
            return -1;
        }
        slot->started = 1;
    }

    osd_start_thread();

    for (i = 0; i < ENC_SLOT_COUNT; i++) {
        encoder_slot_t *slot = &g_enc_slots[i];
        slot->running = 1;
        if (pthread_create(&slot->thread, NULL, stream_thread_func, slot) != 0) {
            slot->running = 0;
            capture_stop_stream();
            return -1;
        }
    }

#if AUTOIR_THREAD_ENABLE
    if (autoir_start() != 0)
        LOG_WARN(TAG, "autoir_start failed (non-fatal)");
#endif

    LOG_INFO(TAG, "dual encoders running: H.264 chn=%d, H.265 chn=%d",
             g_enc_slots[ENC_SLOT_H264].chn, g_enc_slots[ENC_SLOT_H265].chn);
    return 0;
}

void capture_set_stream_callback(capture_stream_cb cb)
{
    g_stream_cb = cb;
    __sync_synchronize();
}

void capture_set_stream_mask(int mask)
{
    g_stream_mask = mask & (CAPTURE_STREAM_H264 | CAPTURE_STREAM_H265);
    __sync_synchronize();
}

int capture_stop_stream(void)
{
    int i;
    int had_encoder = 0;

    for (i = 0; i < ENC_SLOT_COUNT; i++) {
        encoder_slot_t *slot = &g_enc_slots[i];
        if (slot->started || slot->thread || slot->bound || slot->registered ||
            slot->chn_created || slot->group_created) {
            had_encoder = 1;
            break;
        }
    }

#if AUTOIR_THREAD_ENABLE
    if (had_encoder) autoir_stop();
#endif

    g_stream_cb = NULL;
    g_stream_mask = 0;
    __sync_synchronize();

    if (!had_encoder) return 0;

    /* 硬停止只允许在 capture_deinit/关机路径执行。播放关闭不进入这里。 */

    /* Step 1: OSD cleanup（binding 仍存在，ISP channel 仍有效） */
    osd_stop_thread();

    /* Step 2: StopRecvPic FIRST，然后 join */
    for (i = 0; i < ENC_SLOT_COUNT; i++)
        g_enc_slots[i].running = 0;
    __sync_synchronize();

    for (i = 0; i < ENC_SLOT_COUNT; i++) {
        encoder_slot_t *slot = &g_enc_slots[i];
        if (slot->started) {
            LOG_INFO(TAG, "stop_stream_%s: StopRecvPic", codec_label(slot->use_h264));
            IMP_Encoder_StopRecvPic(slot->chn);
            slot->started = 0;
            LOG_INFO(TAG, "stop_stream_%s: StopRecvPic done", codec_label(slot->use_h264));
        }
    }

    for (i = 0; i < ENC_SLOT_COUNT; i++) {
        encoder_slot_t *slot = &g_enc_slots[i];
        if (slot->thread) {
            struct timespec deadline;
            int jr;
            clock_gettime(CLOCK_REALTIME, &deadline);
            deadline.tv_sec += 2;
            LOG_INFO(TAG, "stop_stream_%s: joining enc thread...", codec_label(slot->use_h264));
            jr = pthread_timedjoin_np(slot->thread, NULL, &deadline);
            if (jr == 0)
                LOG_INFO(TAG, "stop_stream_%s: enc thread joined", codec_label(slot->use_h264));
            else
                LOG_WARN(TAG, "stop_stream_%s: enc thread join timeout (err=%d)",
                         codec_label(slot->use_h264), jr);
            slot->thread = 0;
        }
    }

    /* Step 3: 等待编码器完全排空（work_done=1, leftPics=0, leftStreamFrames=0） */
    for (i = 0; i < ENC_SLOT_COUNT; i++)
        wait_encoder_drained(g_enc_slots[i].chn, 1000);

    for (i = ENC_SLOT_COUNT - 1; i >= 0; i--)
        encoder_destroy_slot(&g_enc_slots[i]);
    LOG_INFO(TAG, "stop_stream: dual encoders destroyed");

    return 0;
}

int capture_deinit(void)
{
    capture_stop_stream();

    if (g_snap_last_frame) {
        IMP_FrameSource_ReleaseFrame(g_cfg.fs_chn, g_snap_last_frame);
        g_snap_last_frame = NULL;
    }
    if (g_snap_depth_set && g_fs_enabled) {
        IMP_FrameSource_SetFrameDepth(g_cfg.fs_chn, 0);
        g_snap_depth_set = 0;
    }

    if (g_raw_last_frame) {
        IMP_FrameSource_ReleaseFrame(g_cfg.fs_chn, g_raw_last_frame);
        g_raw_last_frame = NULL;
    }
    if (g_raw_mode && g_fs_enabled) {
        IMP_FrameSource_DisableChn(g_cfg.fs_chn);
        g_fs_enabled = 0;
    }
    /* FS 由 capture_init 启动，stop_stream 不调 DisableChn，此处是唯一调用点 */
    if (g_fs_enabled)        { IMP_FrameSource_DisableChn(g_cfg.fs_chn);     g_fs_enabled        = 0; }
    if (g_fs_created)        { IMP_FrameSource_DestroyChn(g_cfg.fs_chn);     g_fs_created        = 0; }
    autoir_stop_client_awb();
    if (g_tuning_enabled)    { IMP_ISP_DisableTuning();                       g_tuning_enabled    = 0; }
    if (g_system_inited)     { IMP_System_Exit();                             g_system_inited     = 0; }
    if (g_sensor_enabled)    { IMP_ISP_DisableSensor(IMPVI_MAIN);             g_sensor_enabled    = 0; }
    if (g_sensor_added)      { IMP_ISP_DelSensor(IMPVI_MAIN, &g_sensor_info); g_sensor_added      = 0; }
    if (g_isp_opened)        { IMP_ISP_Close();                               g_isp_opened        = 0; }

    g_raw_mode = 0;
    g_raw_outw = g_raw_outh = 0;

    return 0;
}

/* 供 webrtc_adapter 调用：请求编码器在下一个输出帧强制输出 IDR */
void capture_request_idr(void)
{
    int i;
    for (i = 0; i < ENC_SLOT_COUNT; i++)
        g_enc_slots[i].idr_requested = 1;
}

/* ====== Raw NV12 采集（扫码配网） ====== */

int capture_init_raw_nv12(const capture_config_t *cfg, int out_w, int out_h)
{
    g_raw_mode = 1;
    g_raw_outw = out_w;
    g_raw_outh = out_h;
    int rc = capture_init(cfg);
    if (rc != 0) {
        g_raw_mode = 0;
        g_raw_outw = g_raw_outh = 0;
    }
    return rc;
}

int capture_snap_y(void **y_virt, int *width, int *height)
{
    if (!g_fs_enabled) return -1;

    if (!g_snap_depth_set) {
        int rc = IMP_FrameSource_SetFrameDepth(g_cfg.fs_chn, 2);
        if (rc < 0) { LOG_ERROR(TAG, "SetFrameDepth(2) rc=%d", rc); return -1; }
        g_snap_depth_set = 1;
    }

    if (g_snap_last_frame) {
        IMP_FrameSource_ReleaseFrame(g_cfg.fs_chn, g_snap_last_frame);
        g_snap_last_frame = NULL;
    }

    IMPFrameInfo *frame = NULL;
    int rc = IMP_FrameSource_GetFrame(g_cfg.fs_chn, &frame);
    if (rc < 0 || !frame) {
        static int err_cnt = 0;
        if ((err_cnt++ % 30) == 0)
            LOG_WARN(TAG, "snap GetFrame rc=%d frame=%p (n=%d)", rc, (void *)frame, err_cnt);
        return -1;
    }
    g_snap_last_frame = frame;
    if (y_virt) *y_virt = (void *)(uintptr_t)frame->virAddr;
    if (width)  *width  = (int)frame->width;
    if (height) *height = (int)frame->height;
    return 0;
}

int capture_snap_release(void)
{
    if (g_snap_last_frame) {
        IMP_FrameSource_ReleaseFrame(g_cfg.fs_chn, g_snap_last_frame);
        g_snap_last_frame = NULL;
    }
    return 0;
}

int capture_is_initialized(void)
{
    return g_fs_enabled;
}

int capture_get_size(int *width, int *height)
{
    if (!g_fs_enabled) return -1;
    if (width)  *width  = g_cfg.width;
    if (height) *height = g_cfg.height;
    return 0;
}
