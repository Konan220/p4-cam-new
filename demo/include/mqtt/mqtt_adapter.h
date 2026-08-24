#ifndef CAMERA_APP_MQTT_ADAPTER_H
#define CAMERA_APP_MQTT_ADAPTER_H

#include "core/runtime.h"

int mqtt_adapter_start(app_context_t *ctx);
void mqtt_adapter_stop(void);
int mqtt_adapter_publish_event(const char *json);
/* 指定 QoS 发布事件（camera_bind 等建议 QoS=1） */
int mqtt_adapter_publish_event_qos(const char *json, int qos);
int mqtt_adapter_publish_uart(const unsigned char *data, size_t len);
int mqtt_adapter_is_connected(void);

#endif
