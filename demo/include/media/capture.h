/*
 * capture.h - IMP video capture API
 *
 * Supports two modes:
 *   1. Encoded stream: H.264 or H.265 NAL units via stream callback
 *   2. Raw NV12: single-frame Y-plane snap for QR code scanning
 */
#ifndef CAMERA_APP_CAPTURE_H
#define CAMERA_APP_CAPTURE_H

#include <stdint.h>

#define CAPTURE_STREAM_H264 0x01
#define CAPTURE_STREAM_H265 0x02

/*
 * capture_config_t - parameters built from app_config_t media fields.
 */
typedef struct {
    char sensor_name[32];   /* e.g. "gc2053" */
    int  sensor_i2c_addr;   /* e.g. 0x37 */
    int  width;             /* encoded/raw width,  e.g. 1920 */
    int  height;            /* encoded/raw height, e.g. 1080 */
    int  fps_num;           /* fps numerator, e.g. 15 */
    int  fps_den;           /* fps denominator, e.g. 1 */
    int  bitrate_kbps;      /* encoder bitrate kbps */
    int  fs_chn;            /* IMP FrameSource channel (0) */
    int  enc_chn;           /* IMP Encoder channel (0) */
    int  use_h264;          /* 0 = H.265 (default), 1 = H.264 */
} capture_config_t;

/*
 * Stream callback: called in encoder poll thread with each encoded frame.
 * payload  - NAL data (Annex-B, may contain 3- or 4-byte start codes)
 * len      - byte count
 * is_keyframe - non-zero for IDR/keyframe
 * timestamp   - PTS in microseconds
 */
typedef void (*capture_stream_cb)(int use_h264, void *payload, int len,
                                  int is_keyframe, uint64_t timestamp);

/* --- Encoded stream mode --- */
int  capture_init(const capture_config_t *cfg);
int  capture_start_stream(capture_stream_cb cb);
void capture_set_stream_callback(capture_stream_cb cb);
void capture_set_stream_mask(int mask);
int  capture_stop_stream(void);
int  capture_deinit(void);

/* --- Raw NV12 snap mode (for QR scanning) ---
 * Call capture_init_raw_nv12() instead of capture_init(); do NOT call
 * capture_start_stream().  Use capture_snap_y() to get one Y-plane frame.
 */
int  capture_init_raw_nv12(const capture_config_t *cfg, int out_w, int out_h);

/*
 * Grab one Y-plane (luma only).  *y_virt points into an IMP pool buffer;
 * *width/*height are updated to the actual frame dimensions.
 * Returns 0 on success, negative on error.
 * MUST call capture_snap_release() after use.
 */
int  capture_snap_y(void **y_virt, int *width, int *height);
int  capture_snap_release(void);

/* Request the encoder to output an IDR frame on the next poll cycle.
 * Called from webrtc_adapter when a remote peer needs a keyframe. */
void capture_request_idr(void);

/* Returns 1 if the ISP/FrameSource pipeline is already initialized (streaming
 * or raw mode), 0 otherwise.  Safe to call at any time. */
int capture_is_initialized(void);

/* Get current frame resolution into *width / *height.
 * Returns 0 on success, -1 if not initialized. */
int capture_get_size(int *width, int *height);

#endif /* CAMERA_APP_CAPTURE_H */
