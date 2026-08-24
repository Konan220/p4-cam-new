/*
 * audio_stub.c - No-op stub for host (non-IMP) builds
 */
#include "media/audio.h"

int  audio_init(int dev, int chn, int sample_rate, int channels) { (void)dev; (void)chn; (void)sample_rate; (void)channels; return -1; }
int  audio_start(audio_pcmu_cb cb)                               { (void)cb; return -1; }
void audio_stop(void)                                            {}
void audio_deinit(void)                                          {}
