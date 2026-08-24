#ifndef CAMERA_APP_EVENTS_H
#define CAMERA_APP_EVENTS_H

#include "core/runtime.h"

int app_publish_event(app_context_t *ctx, const char *json);
int app_publish_eventf(app_context_t *ctx, const char *fmt, ...);
void app_set_event_sink(app_context_t *ctx, app_event_sink_fn sink, void *userdata);

#endif
