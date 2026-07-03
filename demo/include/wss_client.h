// wss_client.h
#ifndef WSS_CLIENT_H
#define WSS_CLIENT_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// 收到文本/二进制消息回调,data 不以 '\0' 结尾,实际长度由 len 给出
typedef void (*wss_on_message_cb_t)(const char *data, int len);

typedef struct {
    const char *uri;                 // 仅支持 ws://host[:port][/path]
    wss_on_message_cb_t on_message;  // 可为 NULL
} wss_client_config_t;

// 组包一个带掩码的 WebSocket 文本帧(客户端→服务器),返回帧长度;缓冲区不足返回 0
size_t wss_client_build_frame(const char *msg, uint8_t *frame_buf, size_t buf_size);

// 发送一条文本消息(线程安全,可从任意任务/中断外调用)。
// msg 长度需 >0 且 <=255 字节;队列满时最多等待 100ms。
// 返回 0 成功,-1 失败(参数非法 / 未连接初始化 / 队列满)。
int wss_client_send(const char *msg);

// 启动 WebSocket 客户端任务(内部自动重连)。
// 注意:config 必须在任务整个生命周期内保持有效(建议用全局/静态变量)。
void wss_client_start(const wss_client_config_t *config);

#ifdef __cplusplus
}
#endif

#endif // WSS_CLIENT_H
