# esp32p4 h.264 rtsp 例程

使用esp32p4驱动csi摄像头并使用h.264硬件编码器编码，作为rtsp服务端提供视频流

已采用微雪的esp32p4 nano和鱼鹰电光的esp32p4开发板验证
## 硬件

### 摄像头
这里配置了两种mipi csi摄像头 
* ov5647(可以搜索树莓派3b摄像头，便宜的参考价格在13元左右，镜头好一点的会更贵，微雪的esp32p4也是这个摄像头，微雪比较贵)
选择此编译需要修改根目录CMakeLists.txt的SDKCONFIG_DEFAULTS设置
```cmake
#set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.defaults.SC2336")
set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.defaults.ov5647")
```

* sc2336 这里采用乐鑫esp32p4功能验证开发板的配套的sc2336 csi摄像头
选择此编译需要确保根目录CMakeLists.txt的SDKCONFIG_DEFAULTS设置
* ![clion_profile](clion_profile.png)
```cmake
set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.defaults.SC2336")
#set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.defaults.ov5647")
```

更多摄像头参考乐鑫的 [esp_cam_sensor组件](https://github.com/espressif/esp-video-components/tree/master/esp_cam_sensor)支持的摄像头

或者使用usb摄像头连接到otg对应的usb
>注意正点原子esp32p4的最小板otg未引出为usb,其标识usb的typec口为jtag cdc和otg外设使用不同的io。

本代码已经写死使用csi，如需dvp可参考[esp_video组件的uvc例程](https://github.com/espressif/esp-video-components/tree/master/esp_video/examples/uvc)

## 网络连接

推荐使用以太网，当前代码在1080p情况下，实测带宽占用10~12M,通过sdio 连接c6只能瞬间网速满足要求，无法稳定满足
，尝试降低码率暂未生效
### 以太网

微雪esp32p4 nano和乐鑫官方esp32p4 功能验证板均有以太网接口
`Example Connection Configuration -> connect using Ethernet interface`
p4以太网默认参数如下
![eth.png](eth.png)

**注意rtsp的地址在以太网下不对，ip需要改为日志`example_netif_eth ip:`后打印的ip**

### wifi
这里默认配置就是wifi依赖了wifi-remote组件,默认配置为esp32c6作为sdio 从机提供wifi。
如果使用鱼鹰电光的esp32p4可能出厂的esp32c6模组不带固件，需要自己编译烧录[esp-hosted-mcu从机的固件](https://github.com/espressif/esp-hosted-mcu/tree/main/slave)

微雪的esp32p4 nano和鱼鹰电光的esp32p4开发板和乐鑫官方esp32p4 功能验证板的sdio 引脚配置一致

只需要选中从机芯片类型:CONFIG_SLAVE_IDF_TARGET_ESP32C6=y，其他采用默认值即可，在sdkconfig.defaults已设置。

然后修改ssid和密码
`Example Connection Configuration->connect using WiFi interface`


### mdns
可以在局域网使用mdns域名访问:rtsp://esp32p4-rtsp.local:8554，从而忽略ip的变化
![mdns](mdns.png)

如果使用代理需要在系统配置中放行`*.local`这个配置。


## 播放

### ffplay和vlc



使用ffmpeg的ffplay 延时略大可以考虑优化参数
```shell
ffplay -fflags nobuffer -flags low_delay -analyzeduration 1000000 rtsp://esp32p4-rtsp.local:8554
```
>如果代理未放行或者其他原因无法使用mdns找到ip,需要替换esp32p4-rtsp.local为实际ip.

也可使用vlc这里未验证



### webrtc-streamer

使用webrtc-streamer的默认参数拉取rtsp并播放比ffplay优化参数可能延时更低
[webrtc-streamer](https://github.com/mpromonet/webrtc-streamer)

下载具体操作系统的releaser然后解压，进入bin目录使用命令行执行

使用浏览器访问
http://127.0.0.1:8000/webrtcstreamer.html?video=rtsp://esp32p4-rtsp.local:8554

>如果代理未放行或者其他原因无法使用mdns找到ip,需要替换esp32p4-rtsp.local为实际ip.

其他参考可以访问

http://127.0.0.1:8000/help.html