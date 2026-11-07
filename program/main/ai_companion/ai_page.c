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
#include "voice_loop.h"
#include "ai_session.h"
#include "ble_protocol.h"   /* P1-B: AI_MODE_* / AI_SESSION_END_* 等协议常量 */
#include "esp_random.h"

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
static volatile bool s_open;
static ai_mode_t s_mode = AI_PAGE_MODE_REALTIME;
static ai_mode_t s_last_mode = AI_PAGE_MODE_REALTIME;
static uint8_t s_last_level;
static bool s_was_busy;
/* ---------------- 错误相位显示 ----------------
 * APP 云端失败时只发 STATE(phase=ERROR, code)，设备原先只写串口日志，屏上仍显示「待说话」。
 * 回调在 ai_sess worker 线程执行，这里只置标志；真正的绘制放在 60ms 的 VU 定时器(LVGL 线程)。
 * APP 对同一轮会重复发两次 ERROR，用 (turn, code) 去重，不重放第二次。 */
#define AI_ERR_SHOW_US   1800000       /* 1.8s 后回到正常提示 */

typedef enum { AI_ERR_IDLE = 0, AI_ERR_PENDING, AI_ERR_SHOWING } ai_err_state_t;
static volatile ai_err_state_t s_err_state;
static volatile uint8_t        s_err_code;
static uint16_t                s_err_last_turn = 0xFFFF;   /* 上次已显示的 (turn,code) */
static uint8_t                 s_err_last_code = 0xFF;
static int64_t                 s_err_until_us;            /* 仅 LVGL 线程读写 */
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
    snprintf(out, n, "%s  %s", s_mode == AI_PAGE_MODE_REALTIME ? "实时" : "长按",
             s_mode == AI_PAGE_MODE_REALTIME ? "聆听中" : "待说话");
}

static void refresh_ui(const char *sub)
{
    if (!s_open) return;
    if (s_err_state != AI_ERR_IDLE) return;   /* 错误提示窗口内不被常规刷新覆盖 */
    char buf[48];
    mode_text(buf, sizeof(buf));
    lv_label_set_text(s_state_lbl, buf);
    lv_label_set_text(s_mode_lbl, s_mode == AI_PAGE_MODE_REALTIME ? "实时" : "长按");
    if (sub) lv_label_set_text(s_sub_lbl, sub);
}

static const char *err_text(uint8_t code)
{
    switch (code) {
    case AI_ERR_MIC_FAIL:    return "麦克风异常";
    case AI_ERR_ASR_FAIL:    return "语音识别失败";
    case AI_ERR_LLM_FAIL:    return "云端思考失败";
    case AI_ERR_TTS_FAIL:    return "语音合成失败";
    case AI_ERR_TIMEOUT:     return "云端响应超时";
    case AI_ERR_STREAM_LOSS: return "音频传输中断";
    case AI_ERR_BAD_FRAME:   return "音频帧异常";
    case AI_ERR_NO_SPEECH:   return "没有听清";
    case AI_ERR_BUSY:        return "设备忙，请稍后";
    case AI_ERR_UNSUPPORTED: return "云端服务未配置";
    default:                 return "AI 服务出错";
    }
}

/* STATE(phase=ERROR, code) 回调: 在 ai_sess worker 执行, 只置标志 + 去重 */
static void ai_page_on_app_state(uint16_t turn, uint8_t phase, uint8_t code)
{
    if (phase != AI_PHASE_ERROR) return;
    if (!s_open) return;
    if (turn == s_err_last_turn && code == s_err_last_code) {
        ESP_LOGI(TAG, "ERROR 相位重复(turn=%u code=%u) -> 去重", (unsigned)turn, code);
        return;
    }
    if (s_err_state != AI_ERR_IDLE && code == s_err_code) {
        ESP_LOGI(TAG, "ERROR 相位重复(code=%u, 显示中) -> 去重", code);
        return;
    }
    s_err_last_turn = turn;
    s_err_last_code = code;
    s_err_code = code;
    s_err_state = AI_ERR_PENDING;
    ESP_LOGI(TAG, "收到 ERROR 相位 turn=%u code=%u -> 屏上提示(%s)",
             (unsigned)turn, code, err_text(code));
}

static void set_state_text(const char *txt)
{
    if (!s_open) return;
    if (s_err_state != AI_ERR_IDLE) return;   /* 错误提示 1.8s 内不被按键/播报状态覆盖 */
    lv_label_set_text(s_state_lbl, txt);
}

/* VU 条接真实电平：定时器只读 voice_loop 的 RMS 电平（0..100），不再用固定序列。
 * 60ms 刷新(≈16Hz)，4 根 8px 条按 20/40/60/80 门槛逐级点亮，并随时长微调高度。 */
static void vu_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_open) return;
    int64_t now = esp_timer_get_time();

    /* 错误相位优先于常规状态文字: 显示 1.8s 后自动恢复, 不阻塞、不新增定时器 */
    if (s_err_state == AI_ERR_PENDING) {
        s_err_state = AI_ERR_SHOWING;
        s_err_until_us = now + AI_ERR_SHOW_US;
        char buf[40];
        snprintf(buf, sizeof(buf), "错误：%s", err_text(s_err_code));
        lv_label_set_text(s_state_lbl, buf);
        lv_obj_set_style_text_color(s_state_lbl, lv_color_hex(AI_ST_WARN), 0);
        lv_obj_set_style_bg_color(s_dot, lv_color_hex(AI_ST_WARN), 0);
        ESP_LOGW(TAG, "屏上显示错误提示 code=%u (%s) %dms",
                 s_err_code, err_text(s_err_code), AI_ERR_SHOW_US / 1000);
    } else if (s_err_state == AI_ERR_SHOWING && now >= s_err_until_us) {
        s_err_state = AI_ERR_IDLE;
        lv_obj_set_style_text_color(s_state_lbl, lv_color_hex(0xE6EDF3), 0);
        lv_obj_set_style_bg_color(s_dot, lv_color_hex(AI_ST_DOT), 0);
        refresh_ui(NULL);
        ESP_LOGI(TAG, "错误提示结束, 恢复正常状态文字");
    }
    bool err_hold = (s_err_state != AI_ERR_IDLE);

    uint8_t level = voice_loop_get_level();
    xi_char_set_level(level);    /* 嘴型 4 档同样由真实 RMS 驱动 */
    for (int i = 0; i < 4; i++) {
        int th = (i + 1) * 20;
        int h = 2;
        if ((int)level >= th) {
            h = 3 + i;
            int extra = (level - th) / 5;
            if (extra > 3) extra = 3;
            h += extra;
        }
        lv_obj_set_height(s_vu[i], h);
    }
    /* 电平跨越 15 以上时打一条日志，便于把「VU 随声音动」与 RMS 数据对上 */
    if ((level > s_last_level ? level - s_last_level : s_last_level - level) >= 15) {
        ESP_LOGI(TAG, "VU 电平 %u -> %u（录音%s）", s_last_level, level,
                 voice_loop_is_recording() ? "中" : "回放/空闲");
        s_last_level = level;
    }
    /* 采集/回放结束 -> 状态文字回到「待说话」，页面有明确的可恢复反馈 */
    bool busy = voice_loop_busy();
    if (!err_hold && s_was_busy && !busy && s_mode == AI_PAGE_MODE_PTT) {
        set_state_text("长按  待说话");
        ESP_LOGI(TAG, "PTT 链路回到空闲 (会话%s)", ai_session_ready() ? "可用" : "未就绪");
    }
    s_was_busy = busy;
}

static void warn_timer_cb(lv_timer_t *t)
{
    lv_timer_delete(t);
    s_warn_timer = NULL;
    if (s_open && s_err_state == AI_ERR_IDLE) {   /* 错误提示窗口内不抢状态文字/颜色 */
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

static void apply_mode_switch(const char *why)
{
    voice_loop_cancel();   /* 切模式前先止损：避免还在采集/回放时切走 */
    s_mode = (s_mode == AI_PAGE_MODE_REALTIME) ? AI_PAGE_MODE_PTT : AI_PAGE_MODE_REALTIME;
    s_last_mode = s_mode;
    /* P1-B 判据: 设备切模式即发 MODE_CHANGED(仅会话内, 由 ai_session 把关) */
    ai_session_mode_changed(s_mode == AI_PAGE_MODE_PTT ? AI_MODE_PTT : AI_MODE_REALTIME);
    ESP_LOGI(TAG, "模式切换 -> %s (%s)", s_mode == AI_PAGE_MODE_REALTIME ? "实时" : "长按", why);
    refresh_ui(s_mode == AI_PAGE_MODE_REALTIME ? "双击 KEY 切换模式" : "按住 KEY 说话");
}

static void chip_event_cb(lv_event_t *e)
{
    (void)e;
    if (!s_open) return;
    apply_mode_switch("触摸");
}

/* ---------------- 页面 ---------------- */

void ai_page_open(ai_mode_t mode)
{
    if (s_open) return;

    s_prev_scr = lv_screen_active();
    s_mode = (mode == AI_PAGE_MODE_PTT) ? AI_PAGE_MODE_PTT : AI_PAGE_MODE_REALTIME;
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
    s_sub_lbl = make_label(s_scr, s_mode == AI_PAGE_MODE_PTT ? "按住 KEY 说话" : "双击 KEY 切换模式",
                           lv_color_hex(0x8FA3B5));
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
    xi_char_set_level(0);

    refresh_ui(NULL);
    s_last_level = 0;
    s_was_busy = false;
    s_err_state = AI_ERR_IDLE;          /* 新页面不继承上一页的错误提示 */
    s_err_last_turn = 0xFFFF;
    s_err_last_code = 0xFF;
    s_vu_timer = lv_timer_create(vu_timer_cb, 60, NULL);   /* P1-A: 真实 RMS 电平驱动 VU */

    /* P1-B: 进入 AI 页即开会话(未连接/APP 未订阅时会失败, 降级为本地回环) */
    esp_err_t sret = ai_session_begin((uint32_t)esp_random(),
                                      s_mode == AI_PAGE_MODE_PTT ? AI_MODE_PTT : AI_MODE_REALTIME,
                                      1);
    if (sret != ESP_OK) {
        ESP_LOGW(TAG, "SESSION_BEGIN 未发出(%s), 本页降级为本地回环", esp_err_to_name(sret));
    }
    ESP_LOGI(TAG, "打开 AI 页 mode=%s 角色 bbox=(%d,%d) 内部堆=%uKB PSRAM=%uKB",
             s_mode == AI_PAGE_MODE_REALTIME ? "实时" : "长按",
             AI_CANVAS_X + XI_IDLE_X, AI_CANVAS_Y + XI_IDLE_Y,
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
}

void ai_page_close(void)
{
    if (!s_open) return;

    /* P1-A: 页面退出先止损 —— 采集/回放都打断，避免在首页继续出声或占用 I2S */
    /* P1-B: 退页先发 SESSION_END(会话内才发), 再打断本地采集/回放 */
    ai_session_end(AI_SESSION_END_USER_EXIT);
    voice_loop_cancel();
    xi_char_set_level(0);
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
    s_err_state = AI_ERR_IDLE;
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
            ai_page_open(s_last_mode == AI_PAGE_MODE_REALTIME ? AI_PAGE_MODE_PTT : AI_PAGE_MODE_REALTIME);
        }
        return;
    }

    switch (ev) {
    case VC_KEY_SHORT:
        ESP_LOGI(TAG, "短按 -> 退出 AI 页");
        ai_page_close();
        break;
    case VC_KEY_DOUBLE:
        apply_mode_switch("双击 KEY");
        break;
    case VC_KEY_PRESS:
        if (s_mode == AI_PAGE_MODE_PTT) {
            /* 回放中按键 = 打断播报: 会话内发 BARGE_IN, 再开始采集新一句 */
            ai_session_barge_in();
            voice_loop_start();
            ai_session_speak_start();   /* 会话已 ACK 时发 SPEECH_START, 否则降级本地回环 */
            set_state_text("长按  录音中");
            ESP_LOGI(TAG, "PTT 按下 -> 开始分句采集 (会话%s)",
                     ai_session_ready() ? "可用" : "未就绪");
        }
        break;
    case VC_KEY_LONG:
        if (s_mode == AI_PAGE_MODE_REALTIME) {
            ESP_LOGI(TAG, "长按 %ums -> 打断播报", (unsigned)dur);
            ai_session_barge_in();
            voice_loop_cancel();
            flash_warn("实时  已打断");
        }
        break;
    case VC_KEY_RELEASE:
        if (s_mode == AI_PAGE_MODE_PTT) {
            if (dur < 300) {
                /* 过短的一拍不立刻退出：留待 350ms 后的 SHORT（退出）或第二拍
                 * 到达时的 DOUBLE（切模式）。否则双击的第一拍就把页面关掉，
                 * 双击永远无法切换模式。 */
                voice_loop_cancel();
                ESP_LOGI(TAG, "PTT 松开 %ums（过短）-> 丢弃本次采集，等待短按判定", (unsigned)dur);
            } else {
                s_key_guard_until = now + 600000;   /* 600ms：吞掉本次按键补发的 SHORT/DOUBLE */
                voice_loop_finish();
                set_state_text(ai_session_ready() ? "长按  上行中" : "长按  回放中");
                ESP_LOGI(TAG, "PTT 松开 %ums -> 收句 (%s)", (unsigned)dur,
                         ai_session_ready() ? "VS 上行" : "本地回环");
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
    /* STATE(ERROR) 相位 -> 屏幕提示(回调在 ai_sess worker, 只置标志) */
    ai_session_set_state_callback(ai_page_on_app_state);
    ESP_LOGI(TAG, "KEY 手势回调已注册（短按/双击/长按/超长按；不改极性）");
}
