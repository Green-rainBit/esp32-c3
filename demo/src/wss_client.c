// wss_client.c
// 仅 ws:// 的简单 WebSocket 客户端演示(不支持 wss://TLS)。
// 架构:select 事件循环 + 出站消息队列,可在任意任务调用 wss_client_send() 发消息。
// 包含:随机握手密钥、握手 101 校验、持久读缓冲正确处理 TCP 分包、
// 扩展长度、控制帧(ping/pong/close)处理、断线自动重连。
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_system.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "wss_client.h"

#define TAG "wss-client"

#define SEND_QUEUE_LEN 16   // 出站消息队列容量
#define SEND_MSG_MAX   256  // 单条消息最大长度(含末尾 '\0')
#define RECV_BUF_SIZE  300  // 单连接读缓冲
#define PING_INTERVAL  30000 // 心跳 ping 间隔(ms)

// 单实例客户端(本模块只支持一个连接),出站消息队列
static QueueHandle_t s_send_queue = NULL;

// ---- 工具:把 16 字节随机数 base64 编码成 24 字符的 Sec-WebSocket-Key ----
static void b64_encode(const uint8_t *src, int len, char *out)
{
    static const char T[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int o = 0, i = 0;
    for (; i + 2 < len; i += 3)
    {
        uint32_t n = ((uint32_t)src[i] << 16) | ((uint32_t)src[i + 1] << 8) | src[i + 2];
        out[o++] = T[(n >> 18) & 63];
        out[o++] = T[(n >> 12) & 63];
        out[o++] = T[(n >> 6) & 63];
        out[o++] = T[n & 63];
    }
    int rem = len - i;
    if (rem == 1)
    {
        uint32_t n = (uint32_t)src[i] << 16;
        out[o++] = T[(n >> 18) & 63];
        out[o++] = T[(n >> 12) & 63];
        out[o++] = '=';
        out[o++] = '=';
    }
    else if (rem == 2)
    {
        uint32_t n = ((uint32_t)src[i] << 16) | ((uint32_t)src[i + 1] << 8);
        out[o++] = T[(n >> 18) & 63];
        out[o++] = T[(n >> 12) & 63];
        out[o++] = T[(n >> 6) & 63];
        out[o++] = '=';
    }
    out[o] = 0;
}

// ---- 工具:组包带掩码的帧(客户端→服务器必须掩码)----
static size_t build_masked_frame(uint8_t opcode, const uint8_t *data, size_t data_len,
                                 uint8_t *buf, size_t buf_size)
{
    size_t hdr_len;
    if (data_len < 126)
        hdr_len = 2;
    else if (data_len <= 0xFFFF)
        hdr_len = 4;
    else
        hdr_len = 10;

    if (buf_size < hdr_len + 4 + data_len)
        return 0; // 含 4 字节掩码

    buf[0] = 0x80 | opcode; // FIN=1
    if (data_len < 126)
    {
        buf[1] = 0x80 | (uint8_t)data_len;
    }
    else if (data_len <= 0xFFFF)
    {
        buf[1] = 0x80 | 126;
        buf[2] = (data_len >> 8) & 0xFF;
        buf[3] = data_len & 0xFF;
    }
    else
    {
        buf[1] = 0x80 | 127;
        for (int i = 0; i < 8; ++i)
            buf[2 + i] = (data_len >> (8 * (7 - i))) & 0xFF;
    }

    uint8_t *mask = buf + hdr_len;
    uint8_t *payload = mask + 4;
    for (int i = 0; i < 4; ++i)
        mask[i] = esp_random() & 0xFF;
    for (size_t i = 0; i < data_len; ++i)
        payload[i] = data[i] ^ mask[i % 4];
    return hdr_len + 4 + data_len;
}

// 公共 API:文本帧
size_t wss_client_build_frame(const char *msg, uint8_t *frame_buf, size_t buf_size)
{
    return build_masked_frame(0x1, (const uint8_t *)msg, strlen(msg), frame_buf, buf_size);
}

// ---- 工具:循环发送直到发完(处理部分发送)----
static int send_all(int sock, const uint8_t *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len)
    {
        int s = send(sock, buf + sent, len - sent, 0);
        if (s <= 0)
            return -1;
        sent += (size_t)s;
    }
    return 0;
}

// 把 socket 当前可读数据追加到缓冲。返回 1=有数据追加,-1=关闭/出错
static int pump_recv(int sock, uint8_t *buf, size_t *plen, size_t cap)
{
    if (*plen >= cap)
        return -1; // 缓冲溢出,按协议异常断开
    int r = recv(sock, buf + *plen, cap - *plen, 0);
    if (r > 0)
    {
        *plen += (size_t)r;
        return 1;
    }
    return -1; // r==0 对端关闭;r<0 出错
}

// 从 buf 前部解析一个完整帧,成功则消费并返回 opcode;
// 返回 0=数据不完整(等更多字节),-1=协议错误/帧过长
static int parse_frame(uint8_t *buf, size_t *plen, uint8_t *payload, size_t *ppayload_len, size_t payload_cap)
{
    if (*plen < 2)
        return 0;
    int opcode = buf[0] & 0x0F;
    int masked = buf[1] & 0x80;
    uint64_t flen = buf[1] & 0x7F;
    size_t hdr = 2;

    if (flen == 126)
    {
        if (*plen < 4)
            return 0;
        flen = ((uint64_t)buf[2] << 8) | buf[3];
        hdr = 4;
    }
    else if (flen == 127)
    {
        if (*plen < 10)
            return 0;
        flen = 0;
        for (int i = 0; i < 8; ++i)
            flen = (flen << 8) | buf[2 + i];
        hdr = 10;
    }
    if (flen > payload_cap)
        return -1;

    size_t payload_off = hdr + (masked ? 4 : 0);
    size_t need = payload_off + (size_t)flen;
    if (*plen < need)
        return 0; // 未收满

    if (masked)
    {
        const uint8_t *m = buf + hdr;
        for (uint64_t i = 0; i < flen; ++i)
            payload[i] = buf[payload_off + i] ^ m[i % 4];
    }
    else
    {
        memcpy(payload, buf + payload_off, (size_t)flen);
    }
    *ppayload_len = (size_t)flen;

    // 消费已解析的字节,保留剩余数据
    size_t left = *plen - need;
    if (left)
        memmove(buf, buf + need, left);
    *plen = left;
    return opcode;
}

// 解析 ws://host[:port][/path]
static int parse_uri(const char *uri, char *host, size_t host_cap, char *path, size_t path_cap, int *port)
{
    if (strncmp(uri, "ws://", 5) != 0)
    {
        ESP_LOGE(TAG, "仅支持 ws:// (暂不支持 wss://): %s", uri);
        return -1;
    }
    const char *p = uri + 5;
    const char *slash = strchr(p, '/');
    const char *colon = strchr(p, ':');
    const char *host_end;

    *port = 80;
    if (colon && (!slash || colon < slash))
    {
        host_end = colon;
        *port = atoi(colon + 1);
    }
    else
    {
        host_end = slash ? slash : (p + strlen(p));
    }

    size_t hlen = host_end - p;
    if (hlen >= host_cap)
        hlen = host_cap - 1;
    memcpy(host, p, hlen);
    host[hlen] = 0;

    path[0] = '/';
    path[1] = 0;
    if (slash)
    {
        size_t plen = strlen(slash);
        if (plen >= path_cap)
            plen = path_cap - 1;
        memcpy(path, slash, plen);
        path[plen] = 0;
    }
    return 0;
}

// 发送握手并校验 101 响应,成功返回 0
static int do_handshake(int sock, const char *host, int port, const char *path)
{
    uint8_t raw[16];
    for (int i = 0; i < 16; ++i)
        raw[i] = esp_random() & 0xFF;
    char key[32];
    b64_encode(raw, 16, key);

    char req[512];
    int n = snprintf(req, sizeof(req),
                     "GET %s HTTP/1.1\r\n"
                     "Host: %s:%d\r\n"
                     "Upgrade: websocket\r\n"
                     "Connection: Upgrade\r\n"
                     "Sec-WebSocket-Key: %s\r\n"
                     "Sec-WebSocket-Version: 13\r\n"
                     "\r\n",
                     path, host, port, key);
    if (send_all(sock, (const uint8_t *)req, n) != 0)
        return -1;

    char resp[512];
    int total = 0;
    while (total < (int)sizeof(resp) - 1)
    {
        int r = recv(sock, resp + total, sizeof(resp) - 1 - total, 0);
        if (r <= 0)
            return -1;
        total += r;
        resp[total] = 0;
        if (strstr(resp, "\r\n\r\n"))
            break;
    }
    resp[total] = 0;
    ESP_LOGI(TAG, "Handshake response:\n%s", resp);
    if (!strstr(resp, " 101 "))
    {
        ESP_LOGE(TAG, "握手未返回 101");
        return -1;
    }
    return 0;
}

static void wss_client_task(void *param)
{
    const wss_client_config_t *config = (const wss_client_config_t *)param;

    char host[128];
    char path[128];
    int port;
    if (parse_uri(config->uri, host, sizeof(host), path, sizeof(path), &port) != 0)
    {
        vTaskDelete(NULL);
        return;
    }

    // 外层:断线自动重连
    while (1)
    {
        ESP_LOGI(TAG, "Connecting to %s:%d%s", host, port, path);

        struct addrinfo hints = {0}, *res = NULL;
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        char port_str[8];
        snprintf(port_str, sizeof(port_str), "%d", port);
        if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res)
        {
            ESP_LOGE(TAG, "DNS lookup failed");
            vTaskDelay(5000 / portTICK_PERIOD_MS);
            continue;
        }

        int sock = socket(AF_INET, SOCK_STREAM, 0);
        if (sock < 0)
        {
            ESP_LOGE(TAG, "Socket create failed");
            freeaddrinfo(res);
            vTaskDelay(5000 / portTICK_PERIOD_MS);
            continue;
        }

        if (connect(sock, res->ai_addr, res->ai_addrlen) != 0)
        {
            ESP_LOGE(TAG, "Socket connect failed");
            close(sock);
            freeaddrinfo(res);
            vTaskDelay(5000 / portTICK_PERIOD_MS);
            continue;
        }
        freeaddrinfo(res);

        if (do_handshake(sock, host, port, path) != 0)
        {
            ESP_LOGE(TAG, "Handshake failed");
            close(sock);
            vTaskDelay(5000 / portTICK_PERIOD_MS);
            continue;
        }
        ESP_LOGI(TAG, "WebSocket connected");

        // 事件循环:出站队列 → 发送;select 等可读 → 解析入站帧;周期心跳 ping
        int connected = 1;
        uint8_t rbuf[RECV_BUF_SIZE];
        size_t rlen = 0;
        uint8_t payload[256];
        size_t plen = 0;
        TickType_t last_ping = xTaskGetTickCount();

        while (connected)
        {
            // 1) 发送队列里的出站消息
            char out[SEND_MSG_MAX];
            while (xQueueReceive(s_send_queue, out, 0) == pdPASS)
            {
                uint8_t frame[SEND_MSG_MAX + 16];
                size_t fl = build_masked_frame(0x1, (const uint8_t *)out, strlen(out),
                                               frame, sizeof(frame));
                if (fl == 0 || send_all(sock, frame, fl) != 0)
                {
                    ESP_LOGE(TAG, "Send failed");
                    connected = 0;
                    break;
                }
                ESP_LOGI(TAG, "Sent: %s", out);
            }
            if (!connected)
                break;

            // 2) select 等待可读(50ms 超时),保证发送/心跳响应及时
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(sock, &rfds);
            struct timeval tv = {.tv_sec = 0, .tv_usec = 50 * 1000};
            int s = select(sock + 1, &rfds, NULL, NULL, &tv);
            if (s < 0)
            {
                connected = 0;
                break;
            }
            if (s > 0 && FD_ISSET(sock, &rfds))
            {
                if (pump_recv(sock, rbuf, &rlen, sizeof(rbuf)) < 0)
                {
                    ESP_LOGW(TAG, "Connection closed by peer");
                    connected = 0;
                    break;
                }
                while (rlen > 0)
                {
                    int op = parse_frame(rbuf, &rlen, payload, &plen, sizeof(payload) - 1);
                    if (op == 0)
                        break; // 帧不完整,等更多数据
                    if (op < 0)
                    {
                        connected = 0;
                        break;
                    }
                    if (op == 0x8) // close
                    {
                        ESP_LOGI(TAG, "Received close frame");
                        connected = 0;
                        break;
                    }
                    if (op == 0x9) // ping -> pong
                    {
                        uint8_t pong[140];
                        size_t pl2 = build_masked_frame(0xA, payload, plen, pong, sizeof(pong));
                        if (pl2 > 0)
                            send_all(sock, pong, pl2);
                        continue;
                    }
                    if (op == 0xA) // pong
                        continue;

                    // text(1)/binary(2)
                    payload[plen] = 0;
                    if (config->on_message)
                        config->on_message((const char *)payload, (int)plen);
                    else
                        ESP_LOGI(TAG, "Recv: %s", payload);
                }
            }
            if (!connected)
                break;

            // 3) 周期心跳 ping,防止被服务器空闲断开
            if ((xTaskGetTickCount() - last_ping) > pdMS_TO_TICKS(PING_INTERVAL))
            {
                uint8_t ping[10];
                size_t pl2 = build_masked_frame(0x9, (const uint8_t *)"", 0, ping, sizeof(ping));
                if (pl2 > 0)
                    send_all(sock, ping, pl2);
                last_ping = xTaskGetTickCount();
            }
        }

        close(sock);
        rlen = 0; // 重置读缓冲,供下次连接使用
        ESP_LOGW(TAG, "Disconnected, reconnect in 5s");
        vTaskDelay(5000 / portTICK_PERIOD_MS);
    }
}

int wss_client_send(const char *msg)
{
    if (!msg || !s_send_queue)
        return -1;
    size_t l = strlen(msg);
    if (l == 0 || l >= SEND_MSG_MAX)
        return -1;

    char buf[SEND_MSG_MAX];
    memcpy(buf, msg, l);
    buf[l] = 0;
    // 队列满时最多等 100ms,避免调用方长时间阻塞
    return (xQueueSend(s_send_queue, buf, pdMS_TO_TICKS(100)) == pdPASS) ? 0 : -1;
}

void wss_client_start(const wss_client_config_t *config)
{
    if (!s_send_queue)
        s_send_queue = xQueueCreate(SEND_QUEUE_LEN, SEND_MSG_MAX);
    xTaskCreate(wss_client_task, "wss_client", 6144, (void *)config, 5, NULL);
}
