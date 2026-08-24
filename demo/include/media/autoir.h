/*
 * autoir.h - AutoIR day/night switching and IR-cut GPIO control
 */
#ifndef CAMERA_APP_AUTOIR_H
#define CAMERA_APP_AUTOIR_H

#ifdef CAMERA_APP_HAVE_IMP_MEDIA
#include <imp/imp_isp.h>
#endif

/* Start the AutoIR background thread.  Call after ISP tuning is enabled. */
int  autoir_start(void);

/* Stop the AutoIR thread and release GPIO resources. */
void autoir_stop(void);

#ifdef CAMERA_APP_HAVE_IMP_MEDIA
/*
 * Return the Client AWB callback struct for registration with
 * IMP_ISP_SetAwbAlgoFunc().  Must be called BEFORE IMP_ISP_EnableSensor().
 *
 * Implements a gray-world auto-white-balance in user-space, bypassing the
 * firmware tisp_awb_ct_detect_simd_3 path that triggers a BNEL (MIPS32r2)
 * crash on the T32/T33 XBurst core.
 */
IMPISPAwbAlgoFunc *autoir_get_client_awb_func(void);

/*
 * Silence the Client AWB handle (force change=0 on all future callbacks).
 * MUST be called before IMP_ISP_DisableTuning() during capture teardown to
 * prevent tisp_s_awb_attr writing into a partially-destroyed ISP context.
 */
void autoir_stop_client_awb(void);
#endif /* CAMERA_APP_HAVE_IMP_MEDIA */

#endif /* CAMERA_APP_AUTOIR_H */
