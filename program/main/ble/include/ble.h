#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "esp_err.h"
#include "ble_protocol.h"   /* 协议常量(VOICE_HDR_SIZE/VOICE_RX_BUF_CAP 等)单一真源 */

#ifdef __cplusplus
extern "C" {
#endif

void ble_init(void);

/* ---------------- 语音帧协议 (设备<->手机, BLE 中继) ----------------
 * 上行: 16k 单声道 PCM; 下行: 44.1k 立体声 PCM。双向帧格式一致:
 *   [0:2]  magic     = 'V','A'
 *   [2:6]  total_len (uint32 LE)  PCM 字节数(不含本 10 字节头)
 *   [6]    codec     = 0 (PCM16)
 *   [7:9]  sr        (uint16 LE)  采样率
 *   [9]    ch        声道数
 *   [10:]  PCM 数据(首包含头+首段, 后续包纯续传, 直到累计 = total_len) */
typedef struct {
    uint8_t  magic[2];
    uint32_t total_len;
    uint8_t  codec;
    uint16_t sr;
    uint8_t  ch;
} __attribute__((packed)) voice_hdr_t;

/* VOICE_HDR_SIZE / VOICE_RX_BUF_CAP 已由 ble_protocol.h 提供(与 APP 端同源) */

/**
 * @brief 把采集到的 16k 单声道 PCM 经 BLE 上行到手机(notify, 含 VA 帧头)。
 * @param[in] pcm    PCM 缓冲(int16 LE)
 * @param[in] len    PCM 字节数
 * @return ESP_OK 成功; 未连接/服务未就绪/过大返回相应错误
 */
esp_err_t voice_send_audio(const uint8_t *pcm, size_t len);

/**
 * @brief 注册手机->设备的下行音频回调(下行 TTS PCM 经此进入重采样/播放)。
 * @param[in] cb   回调: data/len 为单包 BLE 写入数据(VA 帧头或纯 PCM 续传)
 */
void voice_set_rx_callback(void (*cb)(const uint8_t *data, size_t len));

/* ---------------- P1-B: AI 会话 0x0C03 / 0x0C04 (v1.6) ----------------
 * 线程约束: 以下回调都在 BTC_TASK(GATTS 回调)里执行, 只允许做结构校验 + 入队,
 * 禁止 LVGL/fatfs/重采样/播放 (BTC_TASK 栈约 4KB)。重活请投递到自己的 worker。 */
void ble_ai_set_ctrl_callback(void (*cb)(const uint8_t *data, size_t len));
void ble_set_disconnect_callback(void (*cb)(void));

/* APP 重新订阅 0x0C04 CCC 时回调(= 服务发现完成 + MTU 已协商 + 通知通道就绪)。
 * 用于断连重连后自动重建 AI 会话。回调在 BTC_TASK 里执行, 只允许置标志 + 唤醒任务。 */
void ble_set_ai_ready_callback(void (*cb)(void));

/* 设备->APP 0x0C04 ai_state 通知(msg 为完整 [type][len][payload])。
 * 未连接/APP 未订阅 CCC 时返回 ESP_ERR_INVALID_STATE, 调用方按"会话外一律不发"处理。 */
esp_err_t ble_ai_state_notify(const uint8_t *msg, size_t len);

/* 设备->APP 0x0C01 上行 VS 流式语音帧(完整 16B 头 + PCM)。 */
esp_err_t ble_voice_vs_notify(const uint8_t *frame, size_t len);

/* 当前连接协商的 ATT MTU(未连接时为 23) */
uint16_t ble_get_conn_mtu(void);

/* 语音 GATT 服务是否已连接(手机已订阅下行) */
bool ble_is_connected(void);

/* 读取当前已连对端 MAC(6 字节); 返回 true 表示已连接并填入 out_mac */
bool ble_get_peer_addr(uint8_t out_mac[6]);

/* 主动断开当前 BLE 连接(断开后自动重启广播, 等待手机重连) */
esp_err_t ble_disconnect(void);

/**
 * @brief AI 会话期切换连接参数: true=请求 7.5~11.25ms(空口提速), false=恢复 15~30ms。
 * 仅影响当前连接; 未连接时只记录意愿, 由重连后的重建路径再次请求。
 */
void ble_request_ai_link_params(bool fast);

#ifdef __cplusplus
}
#endif
