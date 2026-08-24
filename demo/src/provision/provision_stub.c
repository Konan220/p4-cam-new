/*
 * provision_stub.c - No-op stub for host (non-IMP) builds
 */
#include "provision/provision.h"
#include <string.h>

int provision_wifi_configured(void)                                  { return 1; }
int provision_apply_wifi(const provision_wifi_t *w)                  { (void)w; return -1; }
int provision_reset_wifi(void)                                       { return 0; }
int provision_factory_reset(void)                                    { return 0; }
int provision_apply_device_id(const char *id)                        { (void)id; return 0; }
int provision_scan_qr_wifi(const capture_config_t *cfg,
                            int sw, int sh, int timeout,
                            provision_wifi_t *out)
{
    (void)cfg; (void)sw; (void)sh; (void)timeout; (void)out;
    return -1;
}
