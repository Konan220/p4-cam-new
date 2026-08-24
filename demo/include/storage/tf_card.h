#ifndef CAMERA_APP_TF_CARD_H
#define CAMERA_APP_TF_CARD_H

#include "core/runtime.h"

int tf_card_service_start(app_context_t *ctx);
void tf_card_service_stop(app_context_t *ctx);

/* return 1 if mounted, 0 otherwise */
int tf_card_is_mounted(app_context_t *ctx);

#endif
