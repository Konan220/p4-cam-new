/*
 * osd_stub.c - No-op stub for host (non-IMP) builds
 */
#include "media/osd.h"

int  osd_init(void)                              { return 0; }
void osd_deinit(void)                            {}
int  osd_start_thread(void)                      { return 0; }
void osd_stop_thread(void)                       {}
void osd_update_stats(int fps, int bps)          { (void)fps; (void)bps; }
