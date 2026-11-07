#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

/**
 * @brief 初始化本地回环链路（由 voice_capture_init 调用）：
 *        创建「采集+重采样」工作任务与「环形缓冲播放」消费任务，不占用 LVGL 线程。
 */
esp_err_t voice_loop_init(void);

/**
 * @brief 按下 KEY：开始按句采集（异步，不阻塞调用方）。
 *        采集期间每约 109ms 读一片 44.1k 立体声，计算 RMS 并线性插值到 16k 单声道。
 *        回放中再次调用会先打断当前回放（audio_stop），再开始新一句。
 */
esp_err_t voice_loop_start(void);

/**
 * @brief 松开 KEY：结束本句，16k mono -> 44.1k stereo 后经环形缓冲本地回放（异步）。
 */
esp_err_t voice_loop_finish(void);

/**
 * @brief 取消采集/回放（退出页面、过短按键、切模式时调用），可恢复为空闲态。
 */
void voice_loop_cancel(void);

/**
 * @brief 当前真实电平 0..100（由采集/回放片段的 RMS 更新，静音或空闲为 0）。
 *        供 AI 页 VU 条与角色嘴型轮询。
 */
uint8_t voice_loop_get_level(void);

/** 是否正在采集或回放 */
bool voice_loop_busy(void);
/** 是否处于采集阶段 */
bool voice_loop_is_recording(void);

/* ---------------- P1-B: 与 BLE AI 会话对接 ---------------- */

/**
 * 句子回调：一句 16k 单声道 PCM 收齐后先交给外部（BLE 上行）。
 * 返回 true 表示已接管，设备跳过本地回放；返回 false 走 P1-A 本地回环。
 * 在采集任务上下文执行，禁止阻塞过久/LVGL（上行逻辑内部自行分片限速）。
 */
typedef bool (*voice_loop_sentence_cb_t)(const int16_t *pcm16k, size_t frames);

/**
 * 下行播放结束回调（仅手机下行 TTS 触发，本地回环不触发）。
 * @param played_frames 实际播放的 44.1k 立体声帧数
 * @param played_ms     对应毫秒数
 * @param completed     true=正常播完；false=被打断/失败
 */
typedef void (*voice_loop_play_end_cb_t)(size_t played_frames, uint32_t played_ms, bool completed);

void voice_loop_set_sentence_cb(voice_loop_sentence_cb_t cb);
void voice_loop_set_play_end_cb(voice_loop_play_end_cb_t cb);

/**
 * @brief 播放手机下行 TTS（16k 单声道 PCM16）。
 *        零拷贝：调用方必须保证 pcm 在 play_end 回调返回前有效（ai_session 负责释放）。
 * @return ESP_OK 已受理；ESP_ERR_INVALID_STATE 播放器忙（上一句未播完）。
 */
esp_err_t voice_loop_play_pcm16(const int16_t *pcm16k, size_t frames);

/**
 * @brief 播放手机下行 TTS（44.1k 立体声 PCM16，旧链路格式）。
 *        与 voice_loop_play_pcm16 共用同一个下行生产任务/环形缓冲/播放任务，
 *        只做直通写环（不重采样），不新增任务。
 * @param[in] pcm44  交错立体声 PCM，frames 为 44.1k 立体声帧数（每帧 4 字节）
 * @return ESP_OK 已受理；ESP_ERR_INVALID_STATE 播放器忙
 */
esp_err_t voice_loop_play_pcm44_stereo(const int16_t *pcm44, size_t frames);
