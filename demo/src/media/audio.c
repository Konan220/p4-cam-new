#define _GNU_SOURCE
#include "media/audio.h"
#include "core/log.h"
#include <imp/imp_audio.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TAG "AUDIO"

/* G.711 µ-law 参数 */
#define ULAW_BIAS    0x84
#define ULAW_CLIP    32635

/* IMP AI 设备/通道 */
static int g_dev_id     = 1;
static int g_chn_id     = 0;
static int g_inited     = 0;
static volatile int g_running = 0;
static pthread_t    g_thread;
static audio_pcmu_cb g_pcmu_cb = NULL;

/* ====== G.711 µ-law 编码 ====== */

static inline uint8_t pcm16_to_ulaw(int16_t pcm)
{
    int sign, exponent, mantissa, sample;
    uint8_t ulawbyte;
    static const int exp_lut[256] = {
        0,0,1,1,2,2,2,2,3,3,3,3,3,3,3,3,
        4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,
        5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,
        5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,
        6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,
        6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,
        6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,
        6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,
        7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,
        7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,
        7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,
        7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,
        7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,
        7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,
        7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,
        7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7
    };

    sample = (int)pcm;
    sign = (sample >> 8) & 0x80;
    if (sign) sample = -sample;
    if (sample > ULAW_CLIP) sample = ULAW_CLIP;
    sample += ULAW_BIAS;
    exponent = exp_lut[(sample >> 7) & 0xFF];
    mantissa = (sample >> (exponent + 3)) & 0x0F;
    ulawbyte = (uint8_t)(~(sign | (exponent << 4) | mantissa));
    return ulawbyte;
}

/* ====== 采集线程 ====== */

static void *audio_thread_func(void *arg)
{
    IMPAudioFrame  frame;
    int            rc;

    (void)arg;
    while (g_running) {
        rc = IMP_AI_PollingFrame(g_dev_id, g_chn_id, 1000);
        if (rc < 0) {
            usleep(5000);
            continue;
        }
        rc = IMP_AI_GetFrame(g_dev_id, g_chn_id, &frame, 1000);
        if (rc < 0) {
            usleep(5000);
            continue;
        }

        /* PCM16 → PCMU */
        int pcm_samples = frame.len / 2;
        uint8_t *pcmu_buf = (uint8_t *)malloc((size_t)pcm_samples);
        if (pcmu_buf) {
            int16_t *pcm16 = (int16_t *)(void *)frame.virAddr;
            int i;
            for (i = 0; i < pcm_samples; i++)
                pcmu_buf[i] = pcm16_to_ulaw(pcm16[i]);
            if (g_pcmu_cb)
                g_pcmu_cb(pcmu_buf, pcm_samples);
            free(pcmu_buf);
        }

        IMP_AI_ReleaseFrame(g_dev_id, g_chn_id, &frame);
    }
    return NULL;
}

/* ====== 对外接口 ====== */

int audio_init(int dev_id, int chn_id, int sample_rate, int channels)
{
    if (g_inited) return 0;

    g_dev_id = dev_id;
    g_chn_id = chn_id;

    IMPAudioIOAttr attr;
    memset(&attr, 0, sizeof(attr));
    attr.samplerate  = (IMPAudioSampleRate)sample_rate;
    attr.bitwidth    = AUDIO_BIT_WIDTH_16;
    attr.soundmode   = (channels > 1) ? AUDIO_SOUND_MODE_STEREO : AUDIO_SOUND_MODE_MONO;
    attr.frmNum      = 20;
    attr.numPerFrm   = (sample_rate / 1000) * 20;  /* 20ms frame */
    attr.chnCnt      = 1;

    if (IMP_AI_SetPubAttr(g_dev_id, &attr) < 0) {
        LOG_ERROR(TAG, "IMP_AI_SetPubAttr failed (dev=%d)", g_dev_id);
        return -1;
    }
    if (IMP_AI_Enable(g_dev_id) < 0) {
        LOG_ERROR(TAG, "IMP_AI_Enable failed (dev=%d)", g_dev_id);
        return -1;
    }
    {
        IMPAudioIChnParam chn_param;
        memset(&chn_param, 0, sizeof(chn_param));
        chn_param.usrFrmDepth = 20;
        if (IMP_AI_SetChnParam(g_dev_id, g_chn_id, &chn_param) < 0) {
            LOG_WARN(TAG, "IMP_AI_SetChnParam failed (non-fatal)");
        }
    }
    if (IMP_AI_EnableChn(g_dev_id, g_chn_id) < 0) {
        LOG_ERROR(TAG, "IMP_AI_EnableChn failed (dev=%d, chn=%d)", g_dev_id, g_chn_id);
        IMP_AI_Disable(g_dev_id);
        return -1;
    }
    if (IMP_AI_SetVol(g_dev_id, g_chn_id, 60) < 0)
        LOG_WARN(TAG, "IMP_AI_SetVol failed (non-fatal)");
    if (IMP_AI_SetGain(g_dev_id, g_chn_id, 28) < 0)
        LOG_WARN(TAG, "IMP_AI_SetGain failed (non-fatal)");

    g_inited = 1;
    LOG_INFO(TAG, "Audio init ok: dev=%d chn=%d rate=%d", g_dev_id, g_chn_id, sample_rate);
    return 0;
}

int audio_start(audio_pcmu_cb cb)
{
    if (!g_inited) return -1;
    g_pcmu_cb = cb;
    g_running = 1;
    if (pthread_create(&g_thread, NULL, audio_thread_func, NULL) != 0) {
        LOG_ERROR(TAG, "pthread_create audio thread failed");
        g_running = 0;
        return -1;
    }
    LOG_INFO(TAG, "Audio capture started");
    return 0;
}

void audio_stop(void)
{
    if (g_running) {
        g_running = 0;
        pthread_join(g_thread, NULL);
    }
    g_pcmu_cb = NULL;
}

void audio_deinit(void)
{
    audio_stop();
    if (g_inited) {
        IMP_AI_DisableChn(g_dev_id, g_chn_id);
        IMP_AI_Disable(g_dev_id);
        g_inited = 0;
    }
}
