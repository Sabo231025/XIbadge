/* Settings page (brightness/sleep/volume/beep/factory-reset) + home settings btn + first-run hint
 * P5.3: split from pages.c (independent compilation unit).
 */
#include "lvgl.h"
#include "pages.h"
#include "fatfs.h"
#include "driver/ledc.h"
#include "gpio.h"
#include "wifi.h"
#include "jpeg_decoder.h"
#include "gui_guider.h"
#include "esp_lvgl_port.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "fonts.h"
#include "lcd.h"
#include "backlight.h"
#include "power.h"
#include "audio.h"
#include "ble.h"
#include "nfc.h"
#include "nfc_action.h"
#include "voice_capture.h"
#include "video_player.h"
#include "time.h"
#include "time_sync.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_chip_info.h"
#include "esp_mac.h"
#include "esp_idf_version.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_app_desc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "pages_internal.h"

/* ===================== 设置页 ===================== */
static lv_obj_t *settings_screen;
static lv_obj_t *settings_bright_slider;
static lv_obj_t *settings_bright_val;
static lv_obj_t *settings_idle_slider;
static lv_obj_t *settings_idle_val;
static lv_obj_t *settings_sleep_slider;
static lv_obj_t *settings_sleep_val;
static lv_obj_t *settings_vol_slider;
static lv_obj_t *settings_vol_val;
static bool settings_ready;

static const char *SETTINGS_NS = "settings";
static const char *TAG = "SETTINGS";

/* 音量档位的"上次确认值": 只在 RELEASED 或页面退出兜底时更新并落盘。
 * PRESS_LOST(滚动抢占/切页/指针重置)一律回滚到该值, 不写 NVS —— 见第二十节。 */
static uint8_t settings_vol_committed = 50;

static void settings_nvs_set_u16(const char *key, uint16_t v)
{
    nvs_handle_t h;
    esp_err_t open_rc = nvs_open(SETTINGS_NS, NVS_READWRITE, &h);
    if (open_rc != ESP_OK) {
        /* 写失败不能再静默: 音量曾经"设置成功但重启归零"就是这一步没有返回值检查 */
        ESP_LOGW(TAG, "NVS 打开失败(%s), %s=%u 未持久化",
                 esp_err_to_name(open_rc), key, (unsigned)v);
        return;
    }
    esp_err_t set_rc = nvs_set_u16(h, key, v);
    esp_err_t cmt_rc = nvs_commit(h);
    nvs_close(h);
    if (set_rc != ESP_OK || cmt_rc != ESP_OK) {
        ESP_LOGW(TAG, "NVS 写入失败 %s=%u set=%s commit=%s",
                 key, (unsigned)v, esp_err_to_name(set_rc), esp_err_to_name(cmt_rc));
    }
}

static void settings_apply_defaults(void)
{
    backlight_set_percent(80);
    backlight_set_idle_thresholds(15000, 30000, 20);
    power_set_idle_sleep(5);
    settings_nvs_set_u16("idle_off", 30);
    settings_nvs_set_u16("sleep_min", 5);
    settings_nvs_set_u16("beep_vol", 50);
    /* 恢复出厂后必须同时刷新引擎与确认值: lv_slider_set_value 不触发事件,
     * 否则界面显示 50% 而引擎仍是旧值(含 0) */
    settings_vol_committed = 50;
    audio_set_beep_volume(50);
}

/* P2-30: 滑块拖动中每档都触发 VALUE_CHANGED, 松手时发 RELEASED(滚动抢占/切页时
 * 收到的是 PRESS_LOST)。拖动过程只实时应用(不写 NVS), 松手才持久化一次。
 * 音量在此之上多一条: PRESS_LOST 不是用户松手, 一律回滚不落盘(第二十节)。 */
static void settings_bright_cb(lv_event_t *e)
{
    int v = lv_slider_get_value(settings_bright_slider);
    lv_label_set_text_fmt(settings_bright_val, "%d%%", v);
    if (lv_event_get_code(e) == LV_EVENT_VALUE_CHANGED) {
        backlight_apply_percent((uint8_t)v);
    } else {
        backlight_set_percent((uint8_t)v);   /* 松开: 应用并持久化一次 */
    }
}

static void settings_idle_cb(lv_event_t *e)
{
    int v = lv_slider_get_value(settings_idle_slider);
    uint32_t dim_ms = (uint32_t)v * 1000 / 2;
    uint32_t off_ms = (uint32_t)v * 1000;
    lv_label_set_text_fmt(settings_idle_val, "%d 秒", v);
    if (lv_event_get_code(e) == LV_EVENT_VALUE_CHANGED) {
        backlight_apply_idle_thresholds(dim_ms, off_ms, 20);
    } else {
        backlight_set_idle_thresholds(dim_ms, off_ms, 20);   /* 松开: 持久化一次 */
        settings_nvs_set_u16("idle_off", (uint16_t)v);
    }
}

static void settings_sleep_cb(lv_event_t *e)
{
    int v = lv_slider_get_value(settings_sleep_slider);
    lv_label_set_text_fmt(settings_sleep_val, "%d 分钟", v);
    if (lv_event_get_code(e) == LV_EVENT_VALUE_CHANGED) {
        power_apply_idle_sleep((uint32_t)v);
    } else {
        power_set_idle_sleep((uint32_t)v);   /* 松开: 持久化一次(config 命名空间) */
        settings_nvs_set_u16("sleep_min", (uint16_t)v);
    }
}

static void settings_vol_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    int v = lv_slider_get_value(settings_vol_slider);

    /* 第二十节: PRESS_LOST 不是"用户松手", 而是父容器滚动抢占/切页/指针重置时
     * LVGL 发出的失焦事件(此时 RELEASED 不会再送达)。若把它也当保存点, 会把
     * "按下瞬间跳到触摸点"的临时值(可能正好是 0)落盘 —— 现象 B 的根源。
     * 这里回滚到上次确认值, 既不写 NVS 也不改引擎。 */
    if (code == LV_EVENT_PRESS_LOST) {
        lv_slider_set_value(settings_vol_slider, settings_vol_committed, LV_ANIM_OFF);
        lv_label_set_text_fmt(settings_vol_val, "%d%%", (int)settings_vol_committed);
        audio_set_beep_volume(settings_vol_committed);
        return;
    }

    lv_label_set_text_fmt(settings_vol_val, "%d%%", v);
    audio_set_beep_volume((uint8_t)v);   /* 拖动中即时生效(仅内存) */

    if (code == LV_EVENT_RELEASED) {
        /* 只有真正的松手才更新"确认值"并持久化一次, 保留 P2-30 的省写初衷 */
        settings_vol_committed = (uint8_t)v;
        settings_nvs_set_u16("beep_vol", (uint16_t)v);
    }
}

static void settings_beep_test_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    int v = lv_slider_get_value(settings_vol_slider);
    audio_play_beep(880, 150, (uint8_t)v);
}

static void settings_reset_yes_cb(lv_event_t *e)
{
    lv_obj_t *mbox = (lv_obj_t *)lv_event_get_user_data(e);
    lv_msgbox_close(mbox);
    settings_apply_defaults();
    wifi_clear_credentials();
    ui_setup_wizard_reset();   /* 恢复出厂后下次开机重新进配置向导 */
    /* 重置成功后即时把滑块与数值刷新到默认值，用户立即可见 */
    if (settings_bright_slider) {
        lv_slider_set_value(settings_bright_slider, 80, LV_ANIM_OFF);
        lv_label_set_text_fmt(settings_bright_val, "%d%%", 80);
    }
    if (settings_idle_slider) {
        lv_slider_set_value(settings_idle_slider, 30, LV_ANIM_OFF);
        lv_label_set_text_fmt(settings_idle_val, "%d 秒", 30);
    }
    if (settings_sleep_slider) {
        lv_slider_set_value(settings_sleep_slider, 5, LV_ANIM_OFF);
        lv_label_set_text_fmt(settings_sleep_val, "%d 分钟", 5);
    }
    if (settings_vol_slider) {
        lv_slider_set_value(settings_vol_slider, 50, LV_ANIM_OFF);
        lv_label_set_text_fmt(settings_vol_val, "%d%%", 50);
    }
}

static void settings_reset_no_cb(lv_event_t *e)
{
    lv_obj_t *mbox = (lv_obj_t *)lv_event_get_user_data(e);
    lv_msgbox_close(mbox);
}

static void settings_reset_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    lv_obj_t *mbox = lv_msgbox_create(settings_screen);
    lv_msgbox_add_title(mbox, "恢复出厂设置");
    lv_msgbox_add_text(mbox, "将清除已保存的 WiFi 密码并恢复默认亮度/休眠/提示音设置（壁纸不变）。确认？");
    lv_obj_t *btn_yes = lv_msgbox_add_footer_button(mbox, "确定");
    lv_obj_add_event_cb(btn_yes, settings_reset_yes_cb, LV_EVENT_CLICKED, mbox);
    lv_obj_t *btn_no = lv_msgbox_add_footer_button(mbox, "取消");
    lv_obj_add_event_cb(btn_no, settings_reset_no_cb, LV_EVENT_CLICKED, mbox);
    lv_obj_align(mbox, LV_ALIGN_CENTER, 0, 0);
    fonts_apply_cn_tree(mbox);
}

static void settings_back_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    lv_scr_load(guider_ui.image);
}

/* 打开关于/设备信息页 */
static void settings_about_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    ui_about_page_open();
}

/* 一行: 标题 | 滑块(自适应) | 数值 */
static void settings_row(lv_obj_t *parent, const char *label,
                         lv_obj_t **slider_out, lv_obj_t **val_out,
                         int min, int max, int val, lv_event_cb_t cb)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_set_size(row, 280, 44);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_style_pad_column(row, 8, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *lbl = lv_label_create(row);
    lv_label_set_text(lbl, label);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xFFFFFF), 0);
    fonts_apply_cn(lbl);

    lv_obj_t *slider = lv_slider_create(row);
    lv_obj_set_size(slider, 150, 10);
    lv_obj_set_flex_grow(slider, 1);
    lv_slider_set_range(slider, min, max);
    lv_slider_set_value(slider, val, LV_ANIM_OFF);
    /* P2-30: VALUE_CHANGED=拖动中实时应用; RELEASED/PRESS_LOST=松手后持久化 */
    lv_obj_add_event_cb(slider, cb,
                        LV_EVENT_VALUE_CHANGED | LV_EVENT_RELEASED | LV_EVENT_PRESS_LOST, NULL);

    lv_obj_t *val_w = lv_label_create(row);
    lv_label_set_text(val_w, "");
    lv_obj_set_style_text_color(val_w, lv_color_hex(0xAAAAAA), 0);
    fonts_apply_cn(val_w);

    if (slider_out) *slider_out = slider;
    if (val_out) *val_out = val_w;
}

static void settings_page_create(void)
{
    if (settings_ready) {
        return;
    }

    settings_screen = lv_obj_create(NULL);
    lv_obj_set_size(settings_screen, LCD_WID, LCD_HIGH);
    lv_obj_set_style_radius(settings_screen, LCD_WID / 2, 0);
    lv_obj_set_style_clip_corner(settings_screen, true, 0);
    lv_obj_set_style_bg_color(settings_screen, lv_color_hex(0x121212), 0);
    lv_obj_set_style_bg_opa(settings_screen, LV_OPA_COVER, 0);
    lv_obj_remove_flag(settings_screen, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *header = lv_obj_create(settings_screen);
    lv_obj_set_size(header, 248, 40);
    lv_obj_align(header, LV_ALIGN_TOP_MID, 0, 56);
    lv_obj_set_style_bg_opa(header, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(header, 0, 0);
    lv_obj_set_style_pad_all(header, 0, 0);

    lv_obj_t *back = lv_btn_create(header);
    lv_obj_set_size(back, 40, 40);
    lv_obj_align(back, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, 0);
    lv_obj_add_event_cb(back, settings_back_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *back_l = lv_label_create(back);
    lv_label_set_text(back_l, LV_SYMBOL_LEFT);
    lv_obj_center(back_l);

    lv_obj_t *title = lv_label_create(header);
    lv_label_set_text(title, "设置");
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), 0);
    lv_obj_align(title, LV_ALIGN_CENTER, 0, 0);
    fonts_apply_cn(title);

    lv_obj_t *cont = lv_obj_create(settings_screen);
    /* 放在顶栏下方(y=108), 高度 244, 内容超出时可上下滚动(默认 lv_obj 可滚动) */
    lv_obj_set_size(cont, 300, 244);
    lv_obj_align(cont, LV_ALIGN_TOP_MID, 0, 108);
    lv_obj_set_style_bg_opa(cont, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(cont, 0, 0);
    lv_obj_set_style_pad_all(cont, 6, 0);
    lv_obj_set_flex_flow(cont, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(cont, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(cont, 4, 0);
    lv_obj_set_scrollbar_mode(cont, LV_SCROLLBAR_MODE_AUTO);

    uint16_t idle = 30, sleep = 5, vol = 50;
    nvs_handle_t h;
    if (nvs_open(SETTINGS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u16(h, "idle_off", &idle) != ESP_OK) idle = 30;
        if (nvs_get_u16(h, "sleep_min", &sleep) != ESP_OK) sleep = 5;
        if (nvs_get_u16(h, "beep_vol", &vol) != ESP_OK) vol = 50;
        nvs_close(h);
    }
    /* 第二十节: 界面值必须同步下发引擎, 避免"显示 50% 但引擎仍是 0" */
    settings_vol_committed = (uint8_t)vol;
    audio_set_beep_volume((uint8_t)vol);
    ESP_LOGI(TAG, "音量档位同步: 界面/NVS/引擎 = %u%%", (unsigned)vol);

    settings_row(cont, "亮度", &settings_bright_slider, &settings_bright_val,
                 10, 100, backlight_get_percent(), settings_bright_cb);
    lv_label_set_text_fmt(settings_bright_val, "%d%%", backlight_get_percent());

    settings_row(cont, "自动熄屏", &settings_idle_slider, &settings_idle_val,
                 5, 120, idle, settings_idle_cb);
    lv_label_set_text_fmt(settings_idle_val, "%d 秒", idle);

    settings_row(cont, "自动休眠", &settings_sleep_slider, &settings_sleep_val,
                 1, 60, sleep, settings_sleep_cb);
    lv_label_set_text_fmt(settings_sleep_val, "%d 分钟", sleep);

    settings_row(cont, "提示音", &settings_vol_slider, &settings_vol_val,
                 0, 100, vol, settings_vol_cb);
    lv_label_set_text_fmt(settings_vol_val, "%d%%", vol);

    lv_obj_t *test_btn = lv_btn_create(cont);
    lv_obj_set_size(test_btn, 140, 30);
    lv_obj_set_style_radius(test_btn, 15, 0);
    lv_obj_add_event_cb(test_btn, settings_beep_test_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *test_l = lv_label_create(test_btn);
    lv_label_set_text(test_l, "测试提示音");
    lv_obj_center(test_l);
    fonts_apply_cn(test_l);

    lv_obj_t *about_btn = lv_btn_create(cont);
    lv_obj_set_size(about_btn, 140, 30);
    lv_obj_set_style_radius(about_btn, 15, 0);
    lv_obj_add_event_cb(about_btn, settings_about_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *about_l = lv_label_create(about_btn);
    lv_label_set_text(about_l, "关于设备");
    lv_obj_center(about_l);
    fonts_apply_cn(about_l);

    lv_obj_t *reset_btn = lv_btn_create(cont);
    lv_obj_set_size(reset_btn, 140, 30);
    lv_obj_set_style_radius(reset_btn, 15, 0);
    lv_obj_set_style_bg_color(reset_btn, lv_color_hex(0x7A2E2E), 0);
    lv_obj_add_event_cb(reset_btn, settings_reset_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *reset_l = lv_label_create(reset_btn);
    lv_label_set_text(reset_l, "恢复出厂");
    lv_obj_center(reset_l);
    fonts_apply_cn(reset_l);

    page_enable_swipe_back(settings_screen, app_settings_page_close);
    settings_ready = true;
}

static void app_settings_page_open_impl(void)
{
    settings_page_create();
    /* 每次进入都把界面当前值下发引擎, 保证滑块与引擎一致 */
    if (settings_vol_slider) {
        audio_set_beep_volume((uint8_t)lv_slider_get_value(settings_vol_slider));
    }
    lv_scr_load(settings_screen);
}

static void app_settings_page_open_async_cb(void *arg)
{
    LV_UNUSED(arg);
    app_settings_page_open_impl();
}

void app_settings_page_open(void)
{
    lv_async_call(app_settings_page_open_async_cb, NULL);
}

static void app_settings_page_close_impl(void)
{
    /* 兜底保存: 切页/误触导致 RELEASED 丢失时, 退出前把滑块当前值提交一次。
     * PRESS_LOST 已在回调里回滚, 因此这里拿到的一定是用户确认过的档位。 */
    if (settings_vol_slider) {
        int v = lv_slider_get_value(settings_vol_slider);
        if (v != settings_vol_committed) {
            settings_vol_committed = (uint8_t)v;
            audio_set_beep_volume((uint8_t)v);
            settings_nvs_set_u16("beep_vol", (uint16_t)v);
        }
    }
    lv_scr_load(guider_ui.image);
}

static void app_settings_page_close_async_cb(void *arg)
{
    LV_UNUSED(arg);
    app_settings_page_close_impl();
}

void app_settings_page_close(void)
{
    lv_async_call(app_settings_page_close_async_cb, NULL);
}

/* ---------- 首次开机操作引导(P1-08) ----------
 * 点击关闭与 4s 超时关闭是互斥的两条路径: 任一先到都先取消另一条, 谁后到都
 * 看到句柄已是 NULL, 因此不会二次 lv_obj_del。
 * hint 是首页 image 屏内的普通子对象(不是 top-layer overlay):
 *   - 点击路径是"事件目标自删", 直接复用 ui_overlay_close_async()
 *     (摘 NULL → lv_indev_reset → lv_obj_delete_async);
 *   - 超时路径不在事件链里, 如果也做 lv_indev_reset 会打断用户当下正在进行的
 *     滑动(与本缺陷无关的行为回归), 所以只做等价的"摘 NULL → lv_obj_delete_async";
 *     若此刻手指正按在 hint 上, 真正删除时 lv_obj_delete 会自行解除 indev 引用。
 * 两条路径都先把静态句柄摘成 NULL, 再排入异步删除。 */
static lv_obj_t *s_first_hint = NULL;
static lv_timer_t *s_first_hint_timer = NULL;

static void first_hint_cancel_timer(void)
{
    if (s_first_hint_timer) {
        lv_timer_del(s_first_hint_timer);
        s_first_hint_timer = NULL;
    }
}

/* 兜底: hint 被任何其他路径销毁时, 不能留下仍指向它的定时器。
 * 只处理"自己就是当前句柄"的情况: 正常关闭时句柄已提前摘 NULL, 这里不会
 * 误动(可能已重建的)新 hint 及其定时器。 */
static void first_hint_delete_cb(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_current_target(e);
    if (obj != s_first_hint) return;
    first_hint_cancel_timer();
    s_first_hint = NULL;
}

static void first_hint_timer_cb(lv_timer_t *t)
{
    /* 先摘定时器句柄: 本回调返回后该 timer 已释放; LVGL 允许在定时器
     * 自身回调里删除自己(lv_timer.c 的 timer_deleted 状态)。 */
    s_first_hint_timer = NULL;
    lv_timer_del(t);

    if (s_first_hint) {
        lv_obj_t *o = s_first_hint;
        s_first_hint = NULL;
        lv_obj_delete_async(o);
    }
}

static void first_hint_click_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    first_hint_cancel_timer();
    ui_overlay_close_async(&s_first_hint);
}

/* 首次启动显示一次操作引导，之后不再显示（NVS 持久化） */
void ui_maybe_show_first_hint(void)
{
    nvs_handle_t h;
    bool shown = false;
    if (nvs_open("config", NVS_READONLY, &h) == ESP_OK) {
        uint8_t v = 0;
        if (nvs_get_u8(h, "guide_shown", &v) == ESP_OK && v) {
            shown = true;
        }
        nvs_close(h);
    }
    if (shown) {
        return;
    }
    if (s_first_hint) {
        return;   /* 已在显示(或正在异步删除): 不重复创建, 避免覆盖唯一句柄 */
    }

    lv_obj_t *hint = lv_obj_create(guider_ui.image);
    s_first_hint = hint;
    lv_obj_set_size(hint, 300, 116);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -94);
    lv_obj_set_style_bg_color(hint, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(hint, LV_OPA_70, 0);
    lv_obj_set_style_radius(hint, 16, 0);
    lv_obj_set_style_border_width(hint, 0, 0);
    lv_obj_set_style_pad_all(hint, 10, 0);
    lv_obj_add_flag(hint, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(hint, first_hint_click_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(hint, first_hint_delete_cb, LV_EVENT_DELETE, NULL);

    lv_obj_t *t = lv_label_create(hint);
    lv_label_set_text(t, "操作引导\n左滑: WiFi   右滑: 设置\n长按: 隐藏/显示UI   图片键: 相册");
    lv_label_set_long_mode(t, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(t, 280);
    lv_obj_set_style_text_color(t, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(t);
    fonts_apply_cn(t);

    s_first_hint_timer = lv_timer_create(first_hint_timer_cb, 4000, NULL);

    if (nvs_open("config", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "guide_shown", 1);
        nvs_commit(h);
        nvs_close(h);
    }
}
