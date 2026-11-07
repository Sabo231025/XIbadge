#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* P1-B: AI 对话会话（0x0C03 ai_ctrl / 0x0C04 ai_state / 0x0C02 VS 下行 / 0x0C01 VS 上行）。
 *
 * 线程模型（硬约束：BTC_TASK 栈约 4KB）：
 *   - ai_session_on_ctrl / ai_session_on_rx_audio 只做「结构校验 + 深拷贝入队」，
 *     由 GATTS 写回调（BTC_TASK）调用，绝不在此做播放/重采样/LVGL/fatfs。
 *   - 所有解析、组句、播放、上行分包都在 ai_session 自己的 worker 任务（4KB 栈）里。
 *   - 0x0C04 通知由 worker 或按键任务发起；会话外一律不发。
 */

esp_err_t ai_session_init(void);

/* BTC_TASK 上下文：0x0C03 控制包 / 0x0C02 'VS' 音频帧 */
void ai_session_on_ctrl(const uint8_t *data, size_t len);
void ai_session_on_rx_audio(const uint8_t *data, size_t len);

/* 断链：丢弃组句缓冲、结束会话（不回包） */
void ai_session_on_disconnect(void);

/* 会话生命周期（UI/按键任务调用，内部只入队或直接发短 notify） */
esp_err_t ai_session_begin(uint32_t session_id, uint8_t mode, uint8_t ver);
esp_err_t ai_session_end(uint8_t reason);
esp_err_t ai_session_mode_changed(uint8_t mode);
esp_err_t ai_session_speak_start(void);
esp_err_t ai_session_barge_in(void);

/* APP STATE 相位回调（在 ai_sess worker 任务里执行，不是 BTC/LVGL 线程）。
 * turn = 该 STATE 的 turn_id，phase = AI_PHASE_*，code = AI_ERR_*。
 * 回调内只允许置标志，不得直接操作 LVGL。 */
void ai_session_set_state_callback(void (*cb)(uint16_t turn, uint8_t phase, uint8_t code));

/* 采集句回调：会话可用时按 VS 头分片上行并补发 SPEECH_END(frames)。
 * 返回 true 表示已由 BLE 链路接管（调用方跳过本地回放）。 */
bool ai_session_take_sentence(const int16_t *pcm, size_t frames);

/* 查询 */
bool ai_session_active(void);
bool ai_session_ready(void);        /* 已收到 SESSION_ACK */

#ifdef __cplusplus
}
#endif
