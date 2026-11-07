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
