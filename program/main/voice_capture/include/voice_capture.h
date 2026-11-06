#pragma once

#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 目标 ASR 采样率（云端/本地模型通常接受 16k 单声道） */
#define VOICE_TARGET_RATE_HZ   16000
/* I2S 采集率（与 audio.c 一致，固定 44.1k 立体声；TX/RX 共享时钟，禁止 reclock） */
#define VOICE_CAPTURE_RATE_HZ  44100
#define VOICE_CAPTURE_BITS     16

/**
 * @brief 初始化语音采集：启用 ES8311 ADC + I2S RX。
 *        须在 audio_init() 之后调用（audio_init_mic 依赖已初始化的 I2S/Codec）。
 * @return ESP_OK 成功
 */
esp_err_t voice_capture_init(void);

/**
 * @brief 录制 duration_ms 毫秒音频。
 *        内部以 44.1k 立体声采集，取左声道，软件线性插值重采样为 16k 单声道。
 *        返回堆分配的 int16 PCM 缓冲（调用方 free），out_samples 为样本数。
 * @param[in]  duration_ms  录制时长(ms)，建议 500~10000
 * @param[out] out_pcm      PCM 缓冲指针（16k 单声道, little-endian）
 * @param[out] out_samples  样本数
 */
esp_err_t voice_capture_record(uint32_t duration_ms, int16_t **out_pcm, size_t *out_samples);

/**
 * @brief 将 16k 单声道 PCM 写成 WAV 文件（FATFS 路径，如 /sdcard/voice.wav）。
 */
esp_err_t voice_capture_write_wav(const char *path, const int16_t *pcm, size_t samples);

/**
 * @brief 一键录制并写 WAV（测试/验证采集链路用）。
 */
esp_err_t voice_capture_record_to_wav(const char *path, uint32_t duration_ms);

/**
 * @brief 启动 push-to-talk 任务。
 *        短按 KEY(<1.5s) -> 录制固定时长并保存 WAV（后续替换为 BLE 发送）。
 *        长按 KEY(>=3s) 由 power.c 接管进入深度睡眠，本任务不处理。
 */
/**
 * @brief 语音对话状态(供 UI 反馈 / 驱动浮层)
 */
typedef enum {
    VC_STATE_IDLE = 0,
    VC_STATE_LISTENING,   /* 录音中 */
    VC_STATE_THINKING,    /* 等待云端/推理 */
    VC_STATE_SPEAKING,    /* 播报中 */
} vc_state_t;

/**
 * @brief 注册语音状态变化回调(录音起止由 PTT 任务驱动, 供 UI 更新浮层)
 * @param[in] cb 回调: state 为 vc_state_t 取值
 */
typedef void (*voice_state_cb_t)(int state, const char *text);
void voice_capture_set_state_cb(voice_state_cb_t cb);

/* ---- KEY(GPIO0) 手势 ---- 
 * 只做「读电平 + 计时」叠加，不改现有采样/极性（现行 0=按下 已实测有反应）。 */
typedef enum {
    VC_KEY_PRESS = 0,     /* 按下瞬间（PTT 立即起录用） */
    VC_KEY_SHORT,         /* 30..800ms 释放，且双击窗口(350ms)已过 */
    VC_KEY_DOUBLE,        /* 两次短按，间隔 <=350ms */
    VC_KEY_LONG,          /* 按住到 800ms（只发一次） */
    VC_KEY_RELEASE,       /* 松开，dur_ms 为本次按住时长 */
    VC_KEY_VERY_LONG,     /* 按住到 3000ms（只发一次，仅日志） */
} vc_key_event_t;

typedef void (*vc_key_event_cb_t)(int ev, uint32_t dur_ms);

/* 注册后：短按不再触发旧 PTT 流程，改由回调决定（AI 页使用）。
 * 未注册时保持原行为（80..1500ms 触发一次 5 秒 PTT）。 */
void voice_capture_set_key_event_cb(vc_key_event_cb_t cb);

esp_err_t voice_capture_start_ptt_task(void);

/**
 * @brief 触发一次 PTT 录音上行（供 UI 麦克风按钮调用，不阻塞 LVGL 线程）。
 *        内部创建任务执行 ptt_run_once：录制固定时长 -> BLE 上行至手机。
 *        录音/思考/播报状态通过 voice_capture_set_state_cb 注册的回调驱动 UI 浮层。
 * @return ESP_OK 成功发起; 上一轮 PTT 仍在进行返回 ESP_ERR_INVALID_STATE
 *         (P2-31 在途门闩); 任务创建失败返回 ESP_FAIL
 */
esp_err_t voice_capture_trigger_ptt(void);

#ifdef __cplusplus
}
#endif
