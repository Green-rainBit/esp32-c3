// 应用配置：WiFi 账号与 WebSocket 服务器地址。
// 可通过 platformio.ini 的 build_flags 覆盖，例如：
//   build_flags = -DWIFI_SSID=\"my-ssid\" -DWIFI_PASSWORD=\"my-password\"
#pragma once

#ifndef WIFI_SSID
#define WIFI_SSID "建享云"
#endif

#ifndef WIFI_PASSWORD
#define WIFI_PASSWORD "Jxy@100%"
#endif

// 服务器地址，例如 ws://192.168.9.21:8888/connect（esp_websocket_client 也支持 wss://）
#ifndef WS_SERVER_URI
#define WS_SERVER_URI "ws://192.168.9.21:8888/connect"
#endif
