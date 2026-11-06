#include "ai_page.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lvgl.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"

#include "pages.h"
#include "power.h"
#include "fonts.h"
#include "xi_l2d_test.h"
#include "xi_idle.h"
#include "voice_capture.h"

#define AI_BG         0x121C28          /* 与待机帧烘焙底色一致 (18,28,40) */
#define AI_CANVAS_X   60                /* 240x240 角色画布锚点（见方案 9.3） */
#define AI_CANVAS_Y   88
#define AI_ST_DOT     0x2FD6C4
#define AI_ST_WARN    0xF6C445

static const char *TAG = "AI-PAGE";

static lv_obj_t *s_scr;
static lv_obj_t *s_prev_scr;
static lv_obj_t *s_state_lbl;
static lv_obj_t *s_mode_lbl;
static lv_obj_t *s_sub_lbl;
static lv_obj_t *s_dot;
static lv_obj_t *s_vu[4];
static lv_timer_t *s_vu_timer;
static lv_timer_t *s_warn_timer;
static bool s_open;
static ai_mode_t s_mode = AI_MODE_REALTIME;
static ai_mode_t s_last_mode = AI_MODE_REALTIME;
static int s_vu_phase;
/* PTT 模式的「按住说话」与页面级的「短按退出」共用同一次按键：松开时已按 RELEASE
 * 消费掉本次按键，但 voice_capture 会在 350ms 双击窗口后再补发一次 SHORT/DOUBLE。
 * 这里用一个短抑制窗口把它们吞掉，避免「退出后又被补发的短按重新打开」。 */
static int64_t s_key_guard_until;

/* ---------------- 组件 ---------------- */

static lv_obj_t *make_label(lv_obj_t *parent, const char *txt, lv_color_t color)
{
    lv_obj_t *lb = lv_label_create(parent);
    lv_label_set_text(lb, txt);
    lv_obj_set_style_text_color(lb, color, 0);
    fonts_apply_cn(lb);
    return lb;
}

static void mode_text(char *out, size_t n)
{
    snprintf(out, n, "%s  %s", s_mode == AI_MODE_REALTIME ? "实时" : "长按",
             s_mode == AI_MODE_REALTIME ? "聆听中" : "待说话");
}

static void refresh_ui(const char *sub)
{
    if (!s_open) return;
    char buf[48];
    mode_text(buf, sizeof(buf));
    lv_label_set_text(s_state_lbl, buf);
    lv_label_set_text(s_mode_lbl, s_mode == AI_MODE_REALTIME ? "实时" : "长按");
    if (sub) lv_label_set_text(s_sub_lbl, sub);
}

static void set_state_text(const char *txt)
{
    if (!s_open) return;
    lv_label_set_text(s_state_lbl, txt);
}

/* 假电平：P0 壳不做真实 RMS，仅用固定序列证明 VU 区域可独立刷新 */
static const uint8_t k_vu_h[8] = {3, 6, 9, 5, 8, 4, 7, 5};

static void vu_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_open) return;
    for (int i = 0; i < 4; i++) {
        uint8_t h = k_vu_h[(s_vu_phase + i * 2) % 8];
        lv_obj_set_height(s_vu[i], h);
    }
    s_vu_phase = (s_vu_phase + 1) % 8;
}

static void warn_timer_cb(lv_timer_t *t)
{
    lv_timer_delete(t);
    s_warn_timer = NULL;
    if (s_open) {
        lv_obj_set_style_bg_color(s_dot, lv_color_hex(AI_ST_DOT), 0);
        lv_obj_set_style_bg_color(s_vu[0], lv_color_hex(AI_ST_DOT), 0);
        refresh_ui(NULL);
    }
}

static void back_event_cb(lv_event_t *e)
{
    (void)e;
    ai_page_close();
}

static void chip_event_cb(lv_event_t *e)
{
    (void)e;
    if (!s_open) return;
    s_mode = (s_mode == AI_MODE_REALTIME) ? AI_MODE_PTT : AI_MODE_REALTIME;
    s_last_mode = s_mode;
    ESP_LOGI(TAG, "模式切换 -> %s (触摸)", s_mode == AI_MODE_REALTIME ? "实时" : "长按");
    refresh_ui(s_mode == AI_MODE_REALTIME ? "双击 KEY 切换模式" : "按住 KEY 说话");
}

/* ---------------- 页面 ---------------- */

void ai_page_open(ai_mode_t mode)
{
    if (s_open) return;

    s_prev_scr = lv_screen_active();
    s_mode = (mode == AI_MODE_PTT) ? AI_MODE_PTT : AI_MODE_REALTIME;
    s_last_mode = s_mode;

    s_scr = lv_obj_create(NULL);
    lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(AI_BG), 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_scr, 180, 0);
    lv_obj_set_style_clip_corner(s_scr, true, 0);
    lv_obj_set_style_border_width(s_scr, 0, 0);
    lv_obj_set_style_pad_all(s_scr, 0, 0);

    /* 顶部状态：圆点 + 「模式  状态」 */
    s_dot = lv_obj_create(s_scr);
    lv_obj_set_size(s_dot, 8, 8);
    lv_obj_set_style_radius(s_dot, 4, 0);
    lv_obj_set_style_bg_color(s_dot, lv_color_hex(AI_ST_DOT), 0);
    lv_obj_set_style_bg_opa(s_dot, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_dot, 0, 0);
    lv_obj_align(s_dot, LV_ALIGN_TOP_MID, -92, 50);

    s_state_lbl = make_label(s_scr, "", lv_color_hex(0xE6EDF3));
    lv_obj_align(s_state_lbl, LV_ALIGN_TOP_MID, 6, 44);

    /* 右上 40x40 返回 */
    lv_obj_t *back = lv_obj_create(s_scr);
    lv_obj_set_size(back, 40, 40);
    lv_obj_set_style_radius(back, 20, 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(0x1E2A38), 0);
    lv_obj_set_style_bg_opa(back, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(back, 1, 0);
    lv_obj_set_style_border_color(back, lv_color_hex(0x3A4A5C), 0);
    lv_obj_align(back, LV_ALIGN_TOP_RIGHT, -68, 34);
    lv_obj_add_flag(back, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(back, back_event_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *back_ic = make_label(back, LV_SYMBOL_CLOSE, lv_color_hex(0x9FB0C0));
    lv_obj_center(back_ic);

    /* 顶部 VU 条（60x10） */
    lv_obj_t *vu = lv_obj_create(s_scr);
    lv_obj_set_size(vu, 60, 10);
    lv_obj_set_style_bg_opa(vu, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(vu, 0, 0);
    lv_obj_set_style_pad_all(vu, 0, 0);
    lv_obj_align(vu, LV_ALIGN_TOP_MID, 0, 70);
    for (int i = 0; i < 4; i++) {
        s_vu[i] = lv_obj_create(vu);
        lv_obj_set_size(s_vu[i], 8, 4);
        lv_obj_set_style_radius(s_vu[i], 2, 0);
        lv_obj_set_style_bg_color(s_vu[i], lv_color_hex(AI_ST_DOT), 0);
        lv_obj_set_style_bg_opa(s_vu[i], LV_OPA_80, 0);
        lv_obj_set_style_border_width(s_vu[i], 0, 0);
        lv_obj_align(s_vu[i], LV_ALIGN_BOTTOM_MID, -18 + i * 12, 0);
    }

    /* 底部单行字幕位 */
    s_sub_lbl = make_label(s_scr, "双击 KEY 切换模式", lv_color_hex(0x8FA3B5));
    lv_obj_set_width(s_sub_lbl, 200);
    lv_label_set_long_mode(s_sub_lbl, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_align(s_sub_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_sub_lbl, LV_ALIGN_TOP_MID, 0, 306);

    /* 底部模式 chip（可点击） */
    lv_obj_t *chip = lv_obj_create(s_scr);
    lv_obj_set_size(chip, 72, 20);
    lv_obj_set_style_radius(chip, 10, 0);
    lv_obj_set_style_bg_color(chip, lv_color_hex(0x1E2A38), 0);
    lv_obj_set_style_bg_opa(chip, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(chip, 1, 0);
    lv_obj_set_style_border_color(chip, lv_color_hex(0x3A4A5C), 0);
    lv_obj_align(chip, LV_ALIGN_TOP_MID, 0, 328);
    lv_obj_add_flag(chip, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(chip, chip_event_cb, LV_EVENT_CLICKED, NULL);
    s_mode_lbl = make_label(chip, "实时", lv_color_hex(0xE6EDF3));
    fonts_apply_cn(s_mode_lbl);
    lv_obj_center(s_mode_lbl);

    lv_screen_load(s_scr);
    s_open = true;

    /* 进入页面：先切屏，再起渲染；3 秒长按深睡在本页禁用（退页恢复） */
    power_set_long_press_enabled(false);
    ui_status_bar_set_visible(false);
    xi_char_start(AI_CANVAS_X, AI_CANVAS_Y);

    refresh_ui(NULL);
    s_vu_timer = lv_timer_create(vu_timer_cb, 500, NULL);   /* 2Hz：避免每帧触发 LVGL 刷新 */

    ESP_LOGI(TAG, "打开 AI 页 mode=%s 角色 bbox=(%d,%d) 内部堆=%uKB PSRAM=%uKB",
             s_mode == AI_MODE_REALTIME ? "实时" : "长按",
             AI_CANVAS_X + XI_IDLE_X, AI_CANVAS_Y + XI_IDLE_Y,
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
}

void ai_page_close(void)
{
    if (!s_open) return;

    xi_char_stop();
    if (s_vu_timer) {
        lv_timer_delete(s_vu_timer);
        s_vu_timer = NULL;
    }
    if (s_warn_timer) {
        lv_timer_delete(s_warn_timer);
        s_warn_timer = NULL;
    }

    s_open = false;
    lv_obj_delete(s_scr);
    s_scr = NULL;
    s_state_lbl = s_mode_lbl = s_sub_lbl = s_dot = NULL;
    for (int i = 0; i < 4; i++) s_vu[i] = NULL;

    if (s_prev_scr != NULL) {
        lv_screen_load(s_prev_scr);
    }
    s_prev_scr = NULL;

    ui_status_bar_set_visible(true);
    power_set_long_press_enabled(true);
    ESP_LOGI(TAG, "关闭 AI 页，恢复首页与 3 秒长按深睡");
}

bool ai_page_is_open(void)
{
    return s_open;
}

/* ---------------- 按键 ---------------- */

typedef struct {
    int ev;
    uint32_t dur;
} ai_key_job_t;

static void flash_warn(const char *txt)
{
    if (!s_open) return;
    set_state_text(txt);
    lv_obj_set_style_bg_color(s_dot, lv_color_hex(AI_ST_WARN), 0);
    lv_obj_set_style_bg_color(s_vu[0], lv_color_hex(AI_ST_WARN), 0);
    if (s_warn_timer) lv_timer_delete(s_warn_timer);
    s_warn_timer = lv_timer_create(warn_timer_cb, 800, NULL);
}

static void key_apply(int ev, uint32_t dur)
{
    int64_t now = esp_timer_get_time();

    /* 刚被 RELEASE 消费过的按键，其补发的 SHORT/DOUBLE 一律忽略（见 s_key_guard_until 注释） */
    if ((ev == VC_KEY_SHORT || ev == VC_KEY_DOUBLE) && now < s_key_guard_until) {
        ESP_LOGI(TAG, "KEY ev=%d 在抑制窗口内，忽略", ev);
        return;
    }

    if (!s_open) {
        if (ev == VC_KEY_SHORT) {
            ai_page_open(s_last_mode);
        } else if (ev == VC_KEY_DOUBLE) {
            ai_page_open(s_last_mode == AI_MODE_REALTIME ? AI_MODE_PTT : AI_MODE_REALTIME);
        }
        return;
    }

    switch (ev) {
    case VC_KEY_SHORT:
        ESP_LOGI(TAG, "短按 -> 退出 AI 页");
        ai_page_close();
        break;
    case VC_KEY_DOUBLE:
        s_mode = (s_mode == AI_MODE_REALTIME) ? AI_MODE_PTT : AI_MODE_REALTIME;
        s_last_mode = s_mode;
        ESP_LOGI(TAG, "双击 -> 切换模式 %s", s_mode == AI_MODE_REALTIME ? "实时" : "长按");
        refresh_ui(s_mode == AI_MODE_REALTIME ? "双击 KEY 切换模式" : "按住 KEY 说话");
        break;
    case VC_KEY_PRESS:
        if (s_mode == AI_MODE_PTT) {
            set_state_text("长按  录音中");
            ESP_LOGI(TAG, "PTT 按下 -> 开始录音（P0 壳无音频，仅状态演示）");
        }
        break;
    case VC_KEY_LONG:
        if (s_mode == AI_MODE_REALTIME) {
            ESP_LOGI(TAG, "长按 %ums -> 打断播报（P0 壳仅提示）", (unsigned)dur);
            flash_warn("实时  已打断");
        }
        break;
    case VC_KEY_RELEASE:
        if (s_mode == AI_MODE_PTT) {
            if (dur < 300) {
                /* 过短的一拍不立刻退出：留待 350ms 后的 SHORT（退出）或第二拍
                 * 到达时的 DOUBLE（切模式）。否则双击的第一拍就把页面关掉，
                 * 双击永远无法切换模式。 */
                ESP_LOGI(TAG, "PTT 松开 %ums（过短）-> 等待短按判定", (unsigned)dur);
            } else {
                s_key_guard_until = now + 600000;   /* 600ms：吞掉本次按键补发的 SHORT/DOUBLE */
                set_state_text("长按  待说话");
                ESP_LOGI(TAG, "PTT 松开 %ums -> 提交（P0 壳无音频）", (unsigned)dur);
            }
        }
        break;
    case VC_KEY_VERY_LONG:
        ESP_LOGI(TAG, "超长按 %ums（页内不做深睡）", (unsigned)dur);
        break;
    default:
        break;
    }
}

static void key_async_cb(void *arg)
{
    ai_key_job_t *job = arg;
    if (job == NULL) return;
    ESP_LOGI(TAG, "KEY ev=%d dur=%ums", job->ev, (unsigned)job->dur);
    key_apply(job->ev, job->dur);
    free(job);
}

void ai_page_on_key(int ev, uint32_t dur_ms)
{
    ai_key_job_t *job = malloc(sizeof(*job));
    if (job == NULL) return;
    job->ev = ev;
    job->dur = dur_ms;
    if (!ui_async_call(key_async_cb, job)) {
        free(job);   /* ui_async_call 失败时所有权仍在调用方（见 pages.h 约定） */
    }
}

void ai_page_init(void)
{
    voice_capture_set_key_event_cb(ai_page_on_key);
    ESP_LOGI(TAG, "KEY 手势回调已注册（短按/双击/长按/超长按；不改极性）");
}
