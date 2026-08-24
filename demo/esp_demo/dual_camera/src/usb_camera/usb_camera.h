//
// Created by immor on 2024/7/18.
//

#ifndef USB_CAMERA_USB_CAMERA_H
#define USB_CAMERA_USB_CAMERA_H

#include <Arduino.h>
#include "libuvc_def.h"

#ifdef __cplusplus
extern "C" {
#endif
void usb_camera_start();
void usb_camera_frame_cb(uvc_frame_t *frame, void *ptr);
#ifdef __cplusplus
}
#endif
#endif //USB_CAMERA_USB_CAMERA_H
