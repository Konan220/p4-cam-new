# The following five lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.22)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# IDF 6.x 不再把 CONFIG_ESP32P4_REV_MIN_FULL 注册为 build property，
# 导致官方 esp_h264 CMakeLists 的 idf_build_get_property 读到空值 -> 回退 hw_ver1 -> OUEV 绿屏。
# 这里项目级预置属性，让官方 esp_h264 正确选 hw_ver3（P4X-EYE 芯片 rev3.1）。
# 仅影响构建时组件版本选择，不改任何组件代码。
idf_build_set_property(CONFIG_ESP32P4_REV_MIN_FULL 301)

project(ESP_P4_CAT)
