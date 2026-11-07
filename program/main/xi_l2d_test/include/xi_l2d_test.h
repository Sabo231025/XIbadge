#ifndef XI_L2D_TEST_H
#define XI_L2D_TEST_H

#include <stdbool.h>
#include <stdint.h>

/* P0 真机自检页：置 1 时开机直接进入独立自检屏（360 底色 + 角色 bbox），
 * 会挡住首页，只在需要单独测帧率时打开。AI 页复用同一套渲染引擎，不受此开关影响。 */
#define XI_L2D_TEST_ENABLE 0

/* 自检页（仅 XI_L2D_TEST_ENABLE=1 时由 main 调用） */
void xi_l2d_test_open(void);

/* 角色渲染引擎：在 canvas_x/canvas_y（240x240 画布左上角）处循环播放待机帧与嘴型。
 * 必须在 LVGL 任务上下文调用（内部创建 lv_timer）。合成/搬运只覆盖 222x190 bbox。 */
void xi_char_start(int canvas_x, int canvas_y);
void xi_char_stop(void);
bool xi_char_is_running(void);

/* P1-A: 嘴型由真实 RMS 电平驱动（0=闭嘴, 1..100=越响嘴张越大）。
 * 每帧取最新值, 静音(<8)时收起嘴型叠层; 由 AI 页定时器调用, 可跨任务写。 */
void xi_char_set_level(uint8_t level_0_100);

#endif
