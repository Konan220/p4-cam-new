# camera_app clean rebuild

This project is a clean replacement for the original camera application. The old tree was moved to `bak/legacy-20260514-144942/` and is not compiled into the new application.

## Current status

Implemented from the clean tree:

- Process lifecycle, config load/save, logging, command dispatch, event output, watchdog, OTA helper handoff, snapshot placeholder, voice prompt playback, camera service, provisioning service, MQTT TCP signaling, browser console, and WebRTC/metaRTC boundary.
- Fresh metaRTC source under `third_party/metaRTC`, linked through freshly built mbedTLS and libsrtp archives.
- H.264 and H.265 media selection. The current clean camera boundary reads Annex-B encoded frames from `video_input_path` and pushes them to metaRTC when a peer is active.
- Camera-scan provisioning. The browser generates a Wi-Fi QR payload, the device polls `qr_frame_path`, and quirc decodes grayscale QR frames when `third_party/quirc` is present.
- Startup follows the legacy product flow: base services wait for provisioning and successful network bringup; MQTT/WebRTC/snapshot/OTA command services start only after networking is ready. Reset/factory-reset remains part of the always-on platform layer.
- Voice PCM prompts and the `camera_ota` helper are embedded in `camera_app`; runtime restores missing or mismatched files under `/system/bin/AudioFile` and `/system/bin/camera_ota`.

## Build

Daily app build from the application root:

```sh
make clean
make
```

`make` builds the MIPS application and deploys it into the 2.2.0 SDK rootfs `system/` template
(`<SDK>/resource/rootfs/zeratul/5.4.0/glibc/system/bin`), so the app lands in the system partition image.
`<SDK>` = `/home/chunlin/sdk220/board/Ingenic-SDK-T32╱T33`.
Use `make build` only when you want to compile without copying deployment outputs.
Override the deploy target with `make DEPLOY_DST=<dir> deploy` if needed.

Full third-party dependency rebuild:

```sh
make deps
make metartc
make
```

`make deps` builds mbedTLS from `https://github.com/Mbed-TLS/mbedtls.git` and libsrtp from `https://github.com/cisco/libsrtp.git` for the MIPS toolchain. `make metartc` builds the metaRTC core archives.

> Note: prebuilt `libsrtp2.a` (MIPS) and mbedTLS 2.28 libs are already present under
> `third_party/` (ported from the 2.1.0 tree); a plain `make` works without `make deps`.

## Deploy

```sh
make deploy
```

Deployment copies:

- `build-mips/system/bin/camera_app` to `<SDK>/resource/rootfs/zeratul/5.4.0/glibc/system/bin/camera_app`
- `build-mips/system/bin/app.conf` to `<SDK>/resource/rootfs/zeratul/5.4.0/glibc/system/bin/app.conf`

`camera_ota` and `AudioFile/*.pcm` are build inputs embedded into `camera_app`. They do not need to be separately deployed; the app restores them at runtime when missing or version/size mismatched.

## Runtime control

Commands can be sent through MQTT topic `device/{device_id}/command` or the local FIFO `/tmp/camera_app_command`:

```sh
echo '{"type":"device_info"}' > /tmp/camera_app_command
echo '{"type":"offer","sdp":"v=0...","video_codec":"h264"}' > /tmp/camera_app_command
echo '{"type":"qr_scan"}' > /tmp/camera_app_command
echo '{"type":"provision","payload":"{\"type\":\"camera_provision\",\"ssid\":\"WiFi\",\"password\":\"secret\"}"}' > /tmp/camera_app_command
echo '{"type":"snapshot"}' > /tmp/camera_app_command
echo '{"type":"ota","url":"https://example.invalid/camera_app.bin"}' > /tmp/camera_app_command
echo '{"type":"stop"}' > /tmp/camera_app_command
```

Events are appended to `/tmp/camera_app_events.log` and published to MQTT topic `device/{device_id}/event` when the MQTT adapter is connected.

MQTT TCP login uses `device_id` for all three broker identity fields: client ID, username, and password.

## Key config

Important keys in `app.conf`:

- `video_width=1920`, `video_height=1080`, `video_fps_num=15`, `video_fps_den=1`
- `video_bitrate_kbps=2000`
- H.264/H.265 encoders are always on; select playback codec per `offer.video_codec`
- `qr_scan_enabled=1`
- `qr_frame_path=/tmp/camera_app_qr_frame.gray`
- `qr_frame_width=640`
- `qr_frame_height=360`
- `mqtt_host`, `mqtt_port`, `turn_host`, `turn_port`
- `voice_audio_dir=/system/bin/AudioFile`
- `wpa_config_path=/system/bin/wpa_supplicant.conf`

Wi-Fi provisioning and network bringup are handled inside `camera_app`: QR provisioning writes `wpa_config_path`, then `platform_service` brings up `wlan0` with `wpa_supplicant` and `udhcpc`. `app_init.sh` only pre-warms ISP calibration files, handles OTA recovery, and starts `/system/bin/camera_app /system/bin/app.conf`.

## Documentation

- Overview: `docs/文档总览.md`
- Deployment and runtime: `docs/部署联调.md`
- Command protocol: `docs/命令接口与地址.md`
- Browser/cloud integration: `docs/浏览器云端对接.md`
- Legacy feature parity checklist: `docs/FEATURE_PARITY.md`

`index.html` is a test console only. Production integration should use the MQTT/FIFO command protocol documented above.
