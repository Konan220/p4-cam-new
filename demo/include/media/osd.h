/*
 * osd.h - On-Screen Display: timestamp and stream-stats overlay
 */
#ifndef CAMERA_APP_OSD_H
#define CAMERA_APP_OSD_H

/* Allocate OSD buffers and create the ISP OSD region. Call after EnableTuning. */
int  osd_init(void);

/* Destroy the ISP OSD region and free buffers. */
void osd_deinit(void);

/* Start the OSD refresh thread (calls osd_init internally if not yet done). */
int  osd_start_thread(void);

/* Stop the OSD refresh thread. */
void osd_stop_thread(void);

/* Update fps/bitrate stats shown in the OSD overlay (thread-safe). */
void osd_update_stats(int fps, int bitrate_kbps);

#endif /* CAMERA_APP_OSD_H */
