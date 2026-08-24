#ifndef CAMERA_APP_SERVICE_H
#define CAMERA_APP_SERVICE_H

#include "core/runtime.h"

typedef struct {
    const char *name;
    int (*start)(app_context_t *ctx);
    void (*stop)(app_context_t *ctx);
} app_service_t;

#endif
