#ifndef AI_PAGE_H
#define AI_PAGE_H

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    AI_PAGE_MODE_REALTIME = 0,   /* 进入后免按键持续监听（P0 仅页面壳） */
    AI_PAGE_MODE_PTT      = 1,   /* 按住 KEY 说话、松开提交（P0 仅页面壳） */
} ai_mode_t;

/* 注册 KEY 手势回调（在 UI 初始化完成后调用一次） */
void ai_page_init(void);

/* 页面开关：必须在 LVGL 线程调用 */
void ai_page_open(ai_mode_t mode);
void ai_page_close(void);
bool ai_page_is_open(void);

/* 按键手势入口：由 voice_capture 的 ptt 任务（非 LVGL 线程）调用，
 * 内部转 ui_async_call，不直接操作 UI。ev 见 vc_key_event_t。 */
void ai_page_on_key(int ev, uint32_t dur_ms);

#endif
