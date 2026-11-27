# cos_upload: 拍照后 COS 云端直传（临时密钥 → q-sign-algorithm=sha1 签名 → HTTPS PUT）
# 链路: camera_capture 抓拍完成 → cos_upload_submit()
#   → 无有效密钥时 MQTT 上行 device/{no}/event {"type":"tempkey"}
#   → 服务端下发 device/{no}/cmd {tmpSecretId,...} → msg_handler 调 cos_upload_on_tempkey()
#   → 签名直传 COS → MQTT 上报 {"type":"photo","event":"uploaded",...}
idf_component_register(
    SRCS "src/cos_upload.c" "src/cos_sign.c" "src/sha1.c"
    INCLUDE_DIRS "include"
    REQUIRES mqttClient bles cjson mbedtls esp_http_client
)
