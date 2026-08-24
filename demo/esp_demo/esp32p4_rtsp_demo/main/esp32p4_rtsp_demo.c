/* RTSP Example

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/

#include <esp_event.h>
#include <mdns.h>
#include <protocol_examples_common.h>
#include <lwip/apps/netbiosns.h>

#include "nvs_flash.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "rtsp_service.h"

#include "video_dev.h"

#define EXAMPLE_MDNS_HOST_NAME "esp32p4-rtsp"

#define TAG         "ESP_RTSP_Demo"

static esp_rtsp_handle_t esp_rtsp;
static camera_context g_camera_context;

static void net_connect(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        // NVS partition was truncated and needs to be erased
        // Retry nvs_flash_init
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    netbiosns_init();
    netbiosns_set_name(EXAMPLE_MDNS_HOST_NAME);
    mdns_init();
    mdns_hostname_set(EXAMPLE_MDNS_HOST_NAME);
    mdns_instance_name_set("esp32p4-rtsp");

    // 定义RTSP服务的TXT记录，提供关于流的基本信息
    mdns_txt_item_t serviceTxtData[] = {
        {"stream", "h264"} // 描述流类型，例如 MJPEG, H264
    };

    ESP_ERROR_CHECK(mdns_service_add(EXAMPLE_MDNS_HOST_NAME, "_rtsp", "_tcp", RTSP_SERVER_PORT, serviceTxtData,
                                     sizeof(serviceTxtData) / sizeof(serviceTxtData[0])));
    ESP_ERROR_CHECK(example_connect());
}

void app_main()
{
    net_connect();

    ESP_LOGI(TAG, "[ 1 ] Initialize av stream");
    video_dev_init(&g_camera_context);

    ESP_LOGI(TAG, "[ 2 ] Initialize rtsp_service_start");
    esp_rtsp = rtsp_service_start(&g_camera_context);
}
