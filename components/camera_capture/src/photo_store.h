/**
 * @file photo_store.h
 * @brief 抓拍结果分发（camera_capture 组件内部模块）
 *
 * photo_store_init() 把自身注册为抓拍回调：
 *   JPEG → MQTT photo 事件上报 ({"type":"photo","event":"captured","file","size","scene"})
 *         + 分片回传 device/{no}/photo（网页重组显示; 不留存本地）
 *         + COS 直传（uploaded/upload_failed 事件同样带 scene）
 */
#pragma once

/* 注册抓拍消费端（camera_capture_init 内部调用; 也可被 set_callback 覆盖） */
void photo_store_init(void);
