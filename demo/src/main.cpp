#include <Arduino.h>
#include <WiFi.h>
#include "esp_websocket_client.h"
#include "esp_event.h" // 需要包含事件库

const char *ssid = "建享云";
const char *password = "Jxy@100%";

// 全局句柄（先声明，后初始化）
esp_websocket_client_handle_t client = NULL;

// WebSocket 事件处理函数（定义在使用之前）
static void websocket_event_handler(void *handler_args, esp_event_base_t base,
                                    int32_t event_id, void *event_data)
{
  esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;
  Serial.print("IP地址: ");
  Serial.println(WiFi.localIP());
  switch (event_id)
  {
  case WEBSOCKET_EVENT_CONNECTED:
  {
    Serial.println("WebSocket 连接成功！");
    // 等待握手稳定
    vTaskDelay(pdMS_TO_TICKS(200));

    // 检查连接状态
    if (!esp_websocket_client_is_connected(client))
    {
      Serial.println("连接已断开，无法发送");
      break;
    }
    Serial.printf("client 指针: %p\n", client); // 新增打印
    if (client == NULL)
    {
      Serial.println("client 为空，无法发送");
      break;
    }
    // 构造 payload
    String mac = WiFi.macAddress();
    mac.replace(":", "-");
    String payload = "{\"cmd\":\"login\",\"sn\":\"" + mac + "\"}";
    Serial.println("发送: " + payload);

    // 发送并检查返回值
    // 注意：此版本（arduino-esp32 2.0.17 / IDF 4.4）的 send_text 不支持 len=-1
    // 自动计算长度，len<0 会被判为 "Invalid arguments"，必须传入真实长度；
    // 第 4 个参数是取锁超时，传 0 太激进，用 portMAX_DELAY 等到拿到锁为止。
    int ret = esp_websocket_client_send_text(client, payload.c_str(), payload.length(), portMAX_DELAY);
    if (ret > 0)
    {
      Serial.printf("发送成功，字节数: %d\n", ret);
    }
    else
    {
      Serial.printf("发送失败，错误码: %d\n", ret);
    }
    break;
  }
  case WEBSOCKET_EVENT_DATA:
    // WEBSOCKET_EVENT_DATA 对任何帧都会触发(含 ping/pong/close 等控制帧)。
    // 只处理真正的业务数据：0x1=文本, 0x2=二进制；0x9=ping,0xA=pong,0x8=close 忽略。
    if (data->op_code == 0x1 || data->op_code == 0x2)
    {
      Serial.printf("收到消息(op=%d): %.*s\n", data->op_code, data->data_len, (char *)data->data_ptr);
    }
    break;
  case WEBSOCKET_EVENT_DISCONNECTED:
    Serial.println("WebSocket 连接断开");
    break;
  case WEBSOCKET_EVENT_ERROR:
    Serial.println("WebSocket 发生错误");
    break;
  }
}

void setup()
{
  Serial.begin(115200);

  // 1. 创建默认事件循环（ESP‑IDF 必需）
  esp_event_loop_create_default();

  // 2. 连接 WiFi（保持原样）
  WiFi.begin(ssid, password);
  Serial.print("正在连接到WiFi...");
  while (WiFi.status() != WL_CONNECTED)
  {
    delay(500);
    Serial.print(".");
  }
  Serial.println("\n连接成功!");
  Serial.print("IP地址: ");
  Serial.println(WiFi.localIP());

  // 3. 初始化 WebSocket 客户端（在 setup 中完成）
  esp_websocket_client_config_t ws_cfg = {
      .uri = "ws://192.168.9.21:8888/connect",
      // .ping_interval_sec = 5,
  };
  client = esp_websocket_client_init(&ws_cfg);
  if (client == NULL)
  {
    Serial.println("WebSocket 客户端初始化失败！");
    return;
  }
  else
  {
    esp_websocket_register_events(client, WEBSOCKET_EVENT_ANY, websocket_event_handler, NULL);
    esp_websocket_client_start(client);
  }

  // 4. 注册事件并启动
}

void loop()
{
  // 仅检测 WiFi 状态（WebSocket 内部自动重连）
  if (WiFi.status() != WL_CONNECTED)
  {
    Serial.println("WiFi断开，尝试重连...");
    WiFi.reconnect();
  }
  delay(5000);
}