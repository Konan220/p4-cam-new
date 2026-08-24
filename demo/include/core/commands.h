#ifndef CAMERA_APP_COMMANDS_H
#define CAMERA_APP_COMMANDS_H

#include "core/runtime.h"

int app_command_handle_json(app_context_t *ctx, const char *json);
int app_command_publish_device_info(app_context_t *ctx);

#endif
