/*
 * capture_stub.c - No-op stub for host (non-IMP) builds
 */
#include "media/capture.h"

int  capture_init(const capture_config_t *cfg)                                    { (void)cfg; return -1; }
int  capture_start_stream(capture_stream_cb cb)                                   { (void)cb; return -1; }
void capture_set_stream_callback(capture_stream_cb cb)                            { (void)cb; }
void capture_set_stream_mask(int mask)                                            { (void)mask; }
int  capture_stop_stream(void)                                                    { return 0; }
int  capture_deinit(void)                                                         { return 0; }
int  capture_init_raw_nv12(const capture_config_t *cfg, int ow, int oh)           { (void)cfg; (void)ow; (void)oh; return -1; }
int  capture_snap_y(void **y_virt, int *width, int *height)                       { (void)y_virt; (void)width; (void)height; return -1; }
int  capture_snap_release(void)                                                   { return 0; }
void capture_request_idr(void)                                                    {}
