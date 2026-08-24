#ifndef CAMERA_APP_VOICE_ASSETS_H
#define CAMERA_APP_VOICE_ASSETS_H

#include <stddef.h>

typedef struct {
    const char *name;
    const unsigned char *data;
    size_t size;
} app_voice_asset_t;

const app_voice_asset_t *voice_assets_get(size_t *count);

#endif