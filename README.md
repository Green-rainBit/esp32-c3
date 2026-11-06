# ESP32-C3 WebSocket Demo

基于 PlatformIO + Arduino 框架的 ESP32-C3 WebSocket 客户端示例：设备上电后连接 WiFi，
与服务器建立 WebSocket 连接，连接成功后发送登录报文，断线后自动重连。

## 硬件与环境

- 开发板：AIRM2M CORE ESP32-C3（`airm2m_core_esp32c3`）
- 框架：Arduino（PlatformIO `espressif32`，arduino-esp32 2.0.17 / ESP-IDF 4.4）
- 控制台：ESP32-C3 内置 USB Serial/JTAG（CDC），115200 8N1

## 目录结构

```
esp32-c3/
└── demo/                    PlatformIO 工程
    ├── platformio.ini       工程配置（板卡、框架、串口监视）
    ├── include/
    │   └── app_config.h     WiFi / WebSocket 服务器配置
    ├── src/
    │   └── main.cpp         程序入口：WiFi + WebSocket 客户端
    ├── lib/                 第三方库目录（当前为空）
    └── test/                测试目录（当前为空）
```

## 配置

编辑 [demo/include/app_config.h](demo/include/app_config.h)：

| 宏 | 默认值 | 说明 |
| --- | --- | --- |
| `WIFI_SSID` | `建享云` | WiFi 名称 |
| `WIFI_PASSWORD` | `Jxy@100%` | WiFi 密码 |
| `WS_SERVER_URI` | `ws://192.168.9.21:8888/connect` | WebSocket 服务器地址 |

也可以在 `platformio.ini` 的 `build_flags` 中用 `-D` 覆盖（注意引号转义）：

```ini
build_flags =
    -DWIFI_SSID=\"my-ssid\"
    -DWIFI_PASSWORD=\"my-password\"
    -DWS_SERVER_URI=\"ws://192.168.1.10:8888/connect\"
```

## 编译与烧录

```bash
cd demo
pio run              # 编译
pio run -t upload    # 烧录
pio device monitor   # 查看串口日志（115200）
```

也可以在 VS Code 的 PlatformIO 工具栏中操作。

## 运行流程

1. `setup()`：创建默认事件循环 → 连接 WiFi → 初始化 `esp_websocket_client` → 注册事件并启动。
2. WebSocket 连接成功后发送登录报文：

   ```json
   {"cmd":"login","sn":"AA-BB-CC-DD-EE-FF"}
   ```

   其中 `sn` 为设备 MAC 地址，冒号替换为短横线。
3. 监听服务端返回的登录响应：`cmd` 为 `loginAck` 时解析并打印 `connId` / `message`，
   登录状态变为 `LoggedIn`；同时兼容当前 rainIot 服务端“cmd 为空、只返回 connId”的响应。
4. 登录成功后每 60 秒上报一次 WiFi 状态：

   ```json
   {"cmd":"sync","sn":"AA-BB-CC-DD-EE-FF","data":{"ssid":"建享云","rssi":-60}}
   ```

   `ssid` 已做 JSON 转义，`rssi` 单位为 dBm。
5. 收到服务端 `cmd` 为 `kill` 的消息时，发送 CLOSE 帧断开 WebSocket 并停止客户端，
   不再自动重连（设备重启后才重新连接）。
6. `loop()`：每 1 秒轮询一次 WiFi 与 kill 标志，掉线时重连。WiFi 恢复后若 WebSocket 仍在线，
   立即重新登录；WebSocket 本身上下线由组件内部自动重连，重连成功后在 `CONNECTED` 事件里重新发送登录报文。
7. 其他文本（opcode 0x1）/ 二进制（0x2）帧打印到串口；ping/pong/close 控制帧由组件处理。

## 串口日志示例

```
[WiFi] Connecting to 建享云....
[WiFi] Connected, IP: 192.168.9.100
[WS] Connecting to ws://192.168.9.21:8888/connect
[WS] Connected
[Login] Sent (40 bytes): {"cmd":"login","sn":"AA-BB-CC-DD-EE-FF"}
[Login] loginAck received (42 bytes): {"cmd":"loginAck","connId":"AA-BB-CC-DD-EE-FF","message":""}
[Login] connId: AA-BB-CC-DD-EE-FF
[Sync] Sent (78 bytes): {"cmd":"sync","sn":"AA-BB-CC-DD-EE-FF","data":{"ssid":"建享云","rssi":-60}}
[WS] Recv: ...
[WS] Kill received: {"cmd":"kill"}
[WS] Kill received, disconnecting
```
