#ifndef CAMERA_APP_WEBRTC_ADAPTER_H
#define CAMERA_APP_WEBRTC_ADAPTER_H

#include "core/runtime.h"
#include <stdint.h>

typedef void (*webrtc_audio_rx_cb_t)(const unsigned char *pcmu, int len);

int webrtc_adapter_init(app_context_t *ctx);
void webrtc_adapter_deinit(void);
int webrtc_adapter_handle_offer(app_context_t *ctx, const char *json);
int webrtc_adapter_handle_candidate(app_context_t *ctx, const char *json);
int webrtc_adapter_handle_bye(app_context_t *ctx);
int webrtc_adapter_push_audio_pcmu(const unsigned char *pcmu, int len);
int webrtc_adapter_push_video(const unsigned char *data, int len,
                              int is_keyframe, uint64_t timestamp_us);
/* Request the encoder produce an IDR/keyframe on the next frame */
void webrtc_adapter_request_keyframe(void);
void webrtc_adapter_set_audio_rx_callback(webrtc_audio_rx_cb_t cb);
int webrtc_adapter_is_available(void);
const char *webrtc_adapter_backend(void);

#endif
