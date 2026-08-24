#ifndef CAMERA_APP_MEDIA_H
#define CAMERA_APP_MEDIA_H

/* Video codec types kept for WebRTC SDP negotiation / answer logging.
 * All video capture/push functionality has been removed. */
typedef enum {
    APP_VIDEO_CODEC_UNKNOWN = 0,
    APP_VIDEO_CODEC_H264,
    APP_VIDEO_CODEC_H265
} app_video_codec_t;

const char *app_video_codec_name(app_video_codec_t codec);
app_video_codec_t app_video_codec_from_string(const char *text);

#endif
