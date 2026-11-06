#include <Arduino.h>
#include <WiFi.h>
#include <string.h>

#include "app_config.h"
#include "esp_event.h"
#include "esp_websocket_client.h"

namespace {

esp_websocket_client_handle_t s_client = nullptr;

// ===== 登录状态 =====
enum class LoginState : uint8_t
{
  Idle,       // 未登录
  WaitingAck, // 已发送 login，等待 loginAck
  LoggedIn,   // 已收到登录响应
};

LoginState s_login_state = LoginState::Idle;

// ===== WiFi 状态 =====
enum class WifiState : uint8_t
{
  Unknown,
  Up,
  Down,
};

WifiState s_wifi_state = WifiState::Unknown;

// 服务端下发 kill 后置位，由 loop() 执行关闭（事件回调里不能调用 close/stop）
volatile bool s_kill_requested = false;

// WiFi 状态同步间隔
constexpr uint32_t kSyncIntervalMs = 60UL * 1000UL;
uint32_t s_last_sync_ms = 0;

// 文本消息重组缓冲：esp_websocket_client 可能把一条消息拆成多个 DATA 事件
constexpr size_t kMaxTextMessage = 512;
char s_text_buf[kMaxTextMessage + 1];
size_t s_text_len = 0;
bool s_text_overflow = false;

// 从扁平 JSON 中提取字符串字段，如 {"connId":"..."}；不处理嵌套与转义。
bool json_get_string(const char *json, const char *key, char *out, size_t out_size)
{
  char pattern[32];
  snprintf(pattern, sizeof(pattern), "\"%s\"", key);

  const char *p = strstr(json, pattern);
  if (p == nullptr)
  {
    return false;
  }
  p += strlen(pattern);

  for (; *p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'; ++p)
  {
  }
  if (*p != ':')
  {
    return false;
  }
  ++p;
  for (; *p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'; ++p)
  {
  }
  if (*p != '"')
  {
    return false;
  }
  ++p;

  const char *end = strchr(p, '"');
  if (end == nullptr)
  {
    return false;
  }

  size_t len = static_cast<size_t>(end - p);
  if (len >= out_size)
  {
    len = out_size - 1;
  }
  memcpy(out, p, len);
  out[len] = '\0';
  return true;
}

// 转义 JSON 字符串中的特殊字符（SSID 可能包含引号、反斜杠等）
void json_escape(const char *in, String &out)
{
  out = "";
  for (const char *p = in; *p != '\0'; ++p)
  {
    switch (*p)
    {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      out += *p;
      break;
    }
  }
}

// 设备序列号：MAC 地址，冒号替换为短横线
String device_sn()
{
  String sn = WiFi.macAddress();
  sn.replace(":", "-");
  return sn;
}

// ===== 登录流程 =====

// 发送登录报文：sn 为 MAC 地址（冒号替换为短横线）
bool login_send()
{
  if (s_client == nullptr || !esp_websocket_client_is_connected(s_client))
  {
    Serial.println("[Login] Not connected, skipped");
    return false;
  }

  const String sn = device_sn();

  // R"(...)" 是 C++ 原始字符串字面量，内部的双引号无需转义
  char payload[64];
  int len = snprintf(payload, sizeof(payload), R"({"cmd":"login","sn":"%s"})", sn.c_str());
  if (len <= 0 || static_cast<size_t>(len) >= sizeof(payload))
  {
    Serial.println("[Login] Payload formatting failed");
    return false;
  }

  // arduino-esp32 2.0.x (IDF 4.4) 的 send_text 不支持 len=-1 自动计算长度，
  // 必须传真实长度；第 4 个参数是取锁超时，用 portMAX_DELAY 等到拿到锁为止。
  int ret = esp_websocket_client_send_text(s_client, payload, len, portMAX_DELAY);
  if (ret < 0)
  {
    Serial.printf("[Login] Send failed, err=%d\n", ret);
    return false;
  }

  s_login_state = LoginState::WaitingAck;
  Serial.printf("[Login] Sent (%d bytes): %s\n", ret, payload);
  return true;
}

// 判断是否为登录响应：
//  - 服务端约定 cmd = "loginAck"
//  - 兼容当前 rainIot 服务端：cmd 为空、只返回 connId 的响应
bool is_login_ack(const char *msg, const char *cmd)
{
  if (cmd[0] != '\0')
  {
    return strcmp(cmd, "loginAck") == 0;
  }
  return s_login_state == LoginState::WaitingAck && strstr(msg, "\"connId\"") != nullptr;
}

// 处理登录成功响应，解析并打印 connId / message
void login_handle_ack(const char *payload, size_t len)
{
  s_login_state = LoginState::LoggedIn;

  char conn_id[64] = {0};
  char message[128] = {0};
  json_get_string(payload, "connId", conn_id, sizeof(conn_id));
  json_get_string(payload, "message", message, sizeof(message));

  Serial.printf("[Login] loginAck received (%u bytes): %s\n",
                static_cast<unsigned>(len), payload);
  if (conn_id[0] != '\0')
  {
    Serial.printf("[Login] connId: %s\n", conn_id);
  }
  if (message[0] != '\0')
  {
    Serial.printf("[Login] message: %s\n", message);
  }
}

// ===== WiFi 状态同步 =====

// 每分钟上报一次 WiFi 名称与信号强度：
// {"cmd":"sync","sn":"AA-BB-CC-DD-EE-FF","data":{"ssid":"...","rssi":-60}}
bool sync_send()
{
  if (s_client == nullptr || !esp_websocket_client_is_connected(s_client) ||
      s_login_state != LoginState::LoggedIn)
  {
    return false;
  }

  String ssid;
  json_escape(WiFi.SSID().c_str(), ssid);
  const long rssi = static_cast<long>(WiFi.RSSI());
  const String sn = device_sn();

  char payload[192];
  int len = snprintf(payload, sizeof(payload),
                     R"({"cmd":"sync","sn":"%s","data":{"ssid":"%s","rssi":%ld}})",
                     sn.c_str(), ssid.c_str(), rssi);
  if (len <= 0 || static_cast<size_t>(len) >= sizeof(payload))
  {
    Serial.println("[Sync] Payload formatting failed");
    return false;
  }

  int ret = esp_websocket_client_send_text(s_client, payload, len, portMAX_DELAY);
  if (ret < 0)
  {
    Serial.printf("[Sync] Send failed, err=%d\n", ret);
    return false;
  }

  Serial.printf("[Sync] Sent (%d bytes): %s\n", ret, payload);
  return true;
}

// ===== WebSocket 消息处理 =====

void handle_text_message(const char *payload, size_t len)
{
  char cmd[32] = {0};
  const bool has_cmd = json_get_string(payload, "cmd", cmd, sizeof(cmd)) && cmd[0] != '\0';

  // 服务端要求下线：交给 loop() 关闭连接（事件回调里不能调用 close/stop）
  if (has_cmd && strcmp(cmd, "kill") == 0)
  {
    Serial.printf("[WS] Kill received: %s\n", payload);
    s_kill_requested = true;
    return;
  }

  if (is_login_ack(payload, cmd))
  {
    login_handle_ack(payload, len);
    return;
  }
  Serial.printf("[WS] Recv: %s\n", payload);
}

// 一个 DATA 事件可能只是消息的一部分，按 payload_offset/payload_len 重组
void on_text_fragment(const esp_websocket_event_data_t *data)
{
  const size_t len = static_cast<size_t>(data->data_len);

  if (data->payload_offset == 0)
  {
    s_text_len = 0;
    s_text_overflow = false;
  }

  if (s_text_overflow || s_text_len + len > kMaxTextMessage)
  {
    s_text_overflow = true;
  }
  else
  {
    memcpy(s_text_buf + s_text_len, data->data_ptr, len);
    s_text_len += len;
  }

  if (data->payload_offset + data->data_len < data->payload_len)
  {
    return; // 还有后续分片
  }

  if (s_text_overflow)
  {
    Serial.printf("[WS] Text message too long (%d bytes), dropped\n", data->payload_len);
  }
  else
  {
    s_text_buf[s_text_len] = '\0';
    handle_text_message(s_text_buf, s_text_len);
  }

  s_text_len = 0;
  s_text_overflow = false;
}

void websocket_event_handler(void * /*handler_args*/, esp_event_base_t /*base*/,
                             int32_t event_id, void *event_data)
{
  auto *data = static_cast<esp_websocket_event_data_t *>(event_data);

  switch (event_id)
  {
  case WEBSOCKET_EVENT_CONNECTED:
    Serial.println("[WS] Connected");
    s_login_state = LoginState::Idle;
    // 等握手稳定后再发登录报文
    vTaskDelay(pdMS_TO_TICKS(200));
    login_send();
    break;
  case WEBSOCKET_EVENT_DATA:
    // 只处理业务数据：0x1=文本，0x2=二进制；0x8=close，0x9=ping，0xA=pong 由组件处理。
    if (data->op_code == 0x1)
    {
      on_text_fragment(data);
    }
    else if (data->op_code == 0x2)
    {
      Serial.printf("[WS] Recv binary (%d bytes)\n", data->data_len);
    }
    break;
  case WEBSOCKET_EVENT_DISCONNECTED:
    s_login_state = LoginState::Idle;
    Serial.println("[WS] Disconnected");
    break;
  case WEBSOCKET_EVENT_ERROR:
    Serial.println("[WS] Error");
    break;
  }
}

} // namespace

void setup()
{
  Serial.begin(115200);

  // ESP-IDF 需要默认事件循环；Arduino 中可能已创建，重复创建会返回 ESP_ERR_INVALID_STATE。
  esp_err_t err = esp_event_loop_create_default();
  if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
  {
    Serial.printf("[Init] Event loop create failed: %s\n", esp_err_to_name(err));
  }

  // 连接 WiFi
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.printf("[WiFi] Connecting to %s", WIFI_SSID);
  while (WiFi.status() != WL_CONNECTED)
  {
    delay(500);
    Serial.print('.');
  }
  Serial.printf("\n[WiFi] Connected, IP: %s\n", WiFi.localIP().toString().c_str());
  s_wifi_state = WifiState::Up;

  // 初始化 WebSocket 客户端（组件内部自动重连）
  esp_websocket_client_config_t ws_cfg = {};
  ws_cfg.uri = WS_SERVER_URI;
  s_client = esp_websocket_client_init(&ws_cfg);
  if (s_client == nullptr)
  {
    Serial.println("[WS] Client init failed");
    return;
  }

  esp_websocket_register_events(s_client, WEBSOCKET_EVENT_ANY, websocket_event_handler, nullptr);
  esp_websocket_client_start(s_client);
  Serial.printf("[WS] Connecting to %s\n", WS_SERVER_URI);
}

void loop()
{
  // 服务端要求下线：干净关闭并停止客户端（不会再自动重连）
  if (s_kill_requested)
  {
    s_kill_requested = false;
    Serial.println("[WS] Kill received, disconnecting");
    if (s_client != nullptr)
    {
      esp_websocket_client_close(s_client, pdMS_TO_TICKS(1000));
    }
    s_login_state = LoginState::Idle;
  }

  // 登录成功后每分钟同步一次 WiFi 状态
  const uint32_t now = millis();
  if (s_login_state == LoginState::LoggedIn &&
      static_cast<uint32_t>(now - s_last_sync_ms) >= kSyncIntervalMs)
  {
    s_last_sync_ms = now;
    sync_send();
  }

  const bool wifi_up = (WiFi.status() == WL_CONNECTED);

  if (!wifi_up)
  {
    if (s_wifi_state != WifiState::Down)
    {
      s_wifi_state = WifiState::Down;
      s_login_state = LoginState::Idle;
      Serial.println("[WiFi] Disconnected, reconnecting...");
    }
    WiFi.reconnect();
  }
  else if (s_wifi_state == WifiState::Down)
  {
    // WiFi 刚恢复：WebSocket 仍在线时立即重新登录；
    // 若 WebSocket 已断开，等组件自动重连触发 CONNECTED 事件时登录。
    s_wifi_state = WifiState::Up;
    Serial.printf("[WiFi] Reconnected, IP: %s\n", WiFi.localIP().toString().c_str());
    if (s_client != nullptr && esp_websocket_client_is_connected(s_client))
    {
      Serial.println("[Login] Re-login after WiFi reconnect");
      login_send();
    }
  }

  delay(1000); // 1s 轮询，保证 kill 能及时处理
}
