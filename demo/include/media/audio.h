/*
 * audio.h - IMP audio input (AI) capture API
 *
 * Captures PCM from the onboard microphone and converts to G.711 u-law
 * (PCMU) suitable for WebRTC audio push.
 */
#ifndef CAMERA_APP_AUDIO_H
#define CAMERA_APP_AUDIO_H

/*
 * Callback invoked (in the audio capture thread) with each 20 ms PCMU frame.
 * pcmu - G.711 u-law encoded samples, 8 kHz mono, 160 bytes
 * len  - byte count (always 160 for standard 20 ms frames)
 */
typedef void (*audio_pcmu_cb)(const unsigned char *pcmu, int len);

/*
 * Initialise the IMP AI device.
 * dev         - AI device index (typically 1 for the primary mic)
 * chn         - AI channel index (0)
 * sample_rate - capture sample rate in Hz (8000 recommended for WebRTC)
 * channels    - number of channels (1 = mono)
 */
int  audio_init(int dev, int chn, int sample_rate, int channels);

/*
 * Start the capture thread.  cb is called with each encoded PCMU frame.
 */
int  audio_start(audio_pcmu_cb cb);

/* Stop the capture thread. */
void audio_stop(void);

/* Release IMP AI resources (call after audio_stop). */
void audio_deinit(void);

#endif /* CAMERA_APP_AUDIO_H */
