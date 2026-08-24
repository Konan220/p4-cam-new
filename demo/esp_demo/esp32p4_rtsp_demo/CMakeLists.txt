# The following five lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.16)

message("build ${APP}")

# 不使用clion普通用户可以释放下面一行切换到sc2336，否则每个idf.py命令需要带 -DAPP=sc2336
#set(APP "sc2336")

if (NOT DEFINED APP)
    message("not define APP use default ov5647")
    set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.defaults.ov5647")
elseif ("ov5647" STREQUAL ${APP})
    set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.defaults.ov5647")
elseif ("sc2336" STREQUAL ${APP})
    message("set SDKCONFIG_DEFAULTS sc2336" )
    set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.defaults.SC2336")
    set(SDKCONFIG sdkconfig.SC2336)
else ()
    set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.defaults.ov5647")
endif ()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esp32p4_rtsp_demo)
