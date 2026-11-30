/* Settings page (brightness/idle-off/volume/beep/factory-reset) + home settings btn + first-run hint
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
#include "audio.h"
#include "ble.h"
#include "nfc.h"
#include "nfc_action.h"
#include "voice_capture.h"
#include "voice_loop.h"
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

static void settings_nvs_set_u8(const char *key, uint8_t v)
{
    nvs_handle_t h;
    if (nvs_open(SETTINGS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "NVS 打开失败, %s=%u 未持久化", key, (unsigned)v);
        return;
    }
    esp_err_t set_rc = nvs_set_u8(h, key, v);
    esp_err_t cmt_rc = nvs_commit(h);
    nvs_close(h);
    if (set_rc != ESP_OK || cmt_rc != ESP_OK) {
        ESP_LOGW(TAG, "NVS 写入失败 %s=%u set=%s commit=%s",
                 key, (unsigned)v, esp_err_to_name(set_rc), esp_err_to_name(cmt_rc));
    }
}

/* ===================== 壁纸轮播 =====================
 * 设置页可开关 / 设间隔(15~600 秒) / 顺序或随机。状态与间隔存 settings 命名空间,
 * 重启恢复。定时器跑在 LVGL 线程, 只负责判断"现在能不能切", 真正的 SD 枚举 +
 * NVS 写 + 解码全在 pages worker(ui_home_wallpaper_next), 不阻塞界面。 */
#define SLIDE_SEC_MIN      15
#define SLIDE_SEC_MAX      600
#define SLIDE_SEC_DEFAULT  60

static lv_obj_t *settings_slide_switch;
static lv_obj_t *settings_slide_slider;
static lv_obj_t *settings_slide_val;
static lv_obj_t *settings_slide_rand_switch;
static lv_timer_t *s_slide_timer = NULL;
static bool     s_slide_on   = false;
static bool     s_slide_rand = true;
static uint16_t s_slide_sec  = SLIDE_SEC_DEFAULT;

static void settings_slide_interval_format(char *buf, size_t cap, int sec)
{
    if (sec < 60) {
        snprintf(buf, cap, "%d 秒", sec);
    } else if (sec % 60 == 0) {
        snprintf(buf, cap, "%d 分钟", sec / 60);
    } else {
        snprintf(buf, cap, "%d分%d秒", sec / 60, sec % 60);
    }
}

/* 关掉轮播时把"间隔/随机"置灰, 避免误以为还在生效 */
static void settings_slide_update_enabled(void)
{
    lv_obj_t *objs[2] = { settings_slide_slider, settings_slide_rand_switch };
    for (int i = 0; i < 2; i++) {
        if (objs[i] == NULL) continue;
        if (s_slide_on) {
            lv_obj_remove_state(objs[i], LV_STATE_DISABLED);
        } else {
            lv_obj_add_state(objs[i], LV_STATE_DISABLED);
        }
    }
}

static void settings_slide_refresh_ui(void)
{
    if (settings_slide_switch) {
        if (s_slide_on) lv_obj_add_state(settings_slide_switch, LV_STATE_CHECKED);
        else            lv_obj_remove_state(settings_slide_switch, LV_STATE_CHECKED);
    }
    if (settings_slide_rand_switch) {
        if (s_slide_rand) lv_obj_add_state(settings_slide_rand_switch, LV_STATE_CHECKED);
        else              lv_obj_remove_state(settings_slide_rand_switch, LV_STATE_CHECKED);
    }
    if (settings_slide_slider && settings_slide_val) {
        lv_slider_set_value(settings_slide_slider, s_slide_sec, LV_ANIM_OFF);
        char buf[24];
        settings_slide_interval_format(buf, sizeof(buf), s_slide_sec);
        lv_label_set_text(settings_slide_val, buf);
    }
    settings_slide_update_enabled();
}

/* 周期/启停同步: 打开时重置倒计时, 关闭时暂停(不空转) */
static void slideshow_timer_sync(void)
{
    if (s_slide_timer == NULL) return;
    lv_timer_set_period(s_slide_timer, (uint32_t)s_slide_sec * 1000U);
    if (s_slide_on) {
        lv_timer_resume(s_slide_timer);
        lv_timer_reset(s_slide_timer);
    } else {
        lv_timer_pause(s_slide_timer);
    }
}

/* 只在"用户看得见首页"时切: 其它页面/浮层、熄屏、媒体播放中都跳过 */
static bool slideshow_can_switch(void)
{
    if (lv_screen_active() != guider_ui.image) return false;
    if (app_gallery_is_open() || ui_funclist_is_open() ||
        ui_ble_page_is_open() || ui_nfc_page_is_open() || ui_nfc_page_is_open_bind() ||
        ui_video_page_is_open() || ui_about_page_is_open()) return false;
    if (backlight_is_off()) return false;
    /* 文件播放 / TTS PCM / 对讲 / 语音对话阶段都不要切壁纸 */
    if (audio_is_busy() || voice_loop_busy()) return false;
    /* 手指正按着屏幕时不要换(避免打断滑动/点击手势) */
    for (lv_indev_t *indev = lv_indev_get_next(NULL); indev != NULL;
         indev = lv_indev_get_next(indev)) {
        if (lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED) return false;
    }
    return true;
}

static void slideshow_timer_cb(lv_timer_t *t)
{
    LV_UNUSED(t);
    /* 熄屏期间不切图; 若此前有"仅 RAM"的轮播结果, 趁熄屏落一次盘 */
    if (backlight_is_off()) {
        app_img_flush_pending_async();
        return;
    }
    if (!slideshow_can_switch()) return;
    ui_home_wallpaper_next(s_slide_rand);
}

void app_slideshow_init(void)
{
    uint8_t on = 0, rand = 1;
    uint16_t sec = SLIDE_SEC_DEFAULT;
    nvs_handle_t h;
    if (nvs_open(SETTINGS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u8(h, "slide_on", &on) != ESP_OK) on = 0;
        if (nvs_get_u8(h, "slide_rand", &rand) != ESP_OK) rand = 1;
        if (nvs_get_u16(h, "slide_sec", &sec) != ESP_OK) sec = SLIDE_SEC_DEFAULT;
        nvs_close(h);
    }
    s_slide_on = (on != 0);
    s_slide_rand = (rand != 0);
    if (sec < SLIDE_SEC_MIN) sec = SLIDE_SEC_MIN;
    if (sec > SLIDE_SEC_MAX) sec = SLIDE_SEC_MAX;
    s_slide_sec = sec;

    if (s_slide_timer == NULL) {
        s_slide_timer = lv_timer_create(slideshow_timer_cb,
                                        (uint32_t)s_slide_sec * 1000U, NULL);
    }
    slideshow_timer_sync();
    /* WARN 级: 本工程 LOG_MAXIMUM_LEVEL=2(INFO 被编译掉), 开机要用 WARN 才可见 */
    ESP_LOGW(TAG, "壁纸轮播: %s 间隔=%us 模式=%s", s_slide_on ? "开" : "关",
             (unsigned)s_slide_sec, s_slide_rand ? "随机" : "顺序");
}

static void settings_slide_on_cb(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target(e);
    s_slide_on = lv_obj_has_state(sw, LV_STATE_CHECKED);
    settings_nvs_set_u8("slide_on", s_slide_on ? 1 : 0);
    settings_slide_update_enabled();
    slideshow_timer_sync();
    /* 关闭轮播是落盘点: 把运行期只改 RAM 的最后一张壁纸写回 NVS */
    if (!s_slide_on) app_img_flush_pending_async();
    ESP_LOGW(TAG, "壁纸轮播: %s", s_slide_on ? "已开启" : "已关闭");
}

static void settings_slide_rand_cb(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target(e);
    s_slide_rand = lv_obj_has_state(sw, LV_STATE_CHECKED);
    settings_nvs_set_u8("slide_rand", s_slide_rand ? 1 : 0);
    slideshow_timer_sync();
}

static void settings_slide_interval_cb(lv_event_t *e)
{
    int v = lv_slider_get_value(settings_slide_slider);
    if (v < SLIDE_SEC_MIN) v = SLIDE_SEC_MIN;
    if (v > SLIDE_SEC_MAX) v = SLIDE_SEC_MAX;
    char buf[24];
    settings_slide_interval_format(buf, sizeof(buf), v);
    lv_label_set_text(settings_slide_val, buf);
    s_slide_sec = (uint16_t)v;
    slideshow_timer_sync();
    if (lv_event_get_code(e) != LV_EVENT_VALUE_CHANGED) {
        settings_nvs_set_u16("slide_sec", (uint16_t)v);   /* 松手才落盘 */
    }
}

static void settings_apply_defaults(void)
{
    backlight_set_percent(80);
    backlight_set_idle_thresholds(15000, 30000, 20);
    settings_nvs_set_u16("idle_off", 30);
    settings_nvs_set_u16("beep_vol", 50);
    /* 壁纸轮播恢复默认: 关闭 / 60 秒 / 随机 */
    settings_nvs_set_u8("slide_on", 0);
    settings_nvs_set_u8("slide_rand", 1);
    settings_nvs_set_u16("slide_sec", SLIDE_SEC_DEFAULT);
    s_slide_on = false;
    s_slide_rand = true;
    s_slide_sec = SLIDE_SEC_DEFAULT;
    slideshow_timer_sync();
    /* 关闭轮播 + 复位前把运行期只改 RAM 的壁纸落盘一次 */
    app_img_flush_pending_async();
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
    /* 重置成功后即时把滑块与数值刷新到默认值，用户立即可见 */
    if (settings_bright_slider) {
        lv_slider_set_value(settings_bright_slider, 80, LV_ANIM_OFF);
        lv_label_set_text_fmt(settings_bright_val, "%d%%", 80);
    }
    if (settings_idle_slider) {
        lv_slider_set_value(settings_idle_slider, 30, LV_ANIM_OFF);
        lv_label_set_text_fmt(settings_idle_val, "%d 秒", 30);
    }
    if (settings_vol_slider) {
        lv_slider_set_value(settings_vol_slider, 50, LV_ANIM_OFF);
        lv_label_set_text_fmt(settings_vol_val, "%d%%", 50);
    }
    settings_slide_refresh_ui();   /* 轮播三项回默认并同步界面 */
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
    lv_msgbox_add_text(mbox, "将清除已保存的 WiFi 密码并恢复默认亮度/提示音/壁纸轮播设置（壁纸不变）。确认？");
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

/* 一行: 标题 | 弹簧 | 开关 */
static lv_obj_t *settings_switch_row(lv_obj_t *parent, const char *label,
                                     bool on, lv_event_cb_t cb)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_set_size(row, 280, 44);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *lbl = lv_label_create(row);
    lv_label_set_text(lbl, label);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_flex_grow(lbl, 1);
    fonts_apply_cn(lbl);

    lv_obj_t *sw = lv_switch_create(row);
    lv_obj_set_size(sw, 44, 22);
    if (on) lv_obj_add_state(sw, LV_STATE_CHECKED);
    lv_obj_add_event_cb(sw, cb, LV_EVENT_VALUE_CHANGED, NULL);
    return sw;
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

    uint16_t idle = 30, vol = 50;
    nvs_handle_t h;
    if (nvs_open(SETTINGS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u16(h, "idle_off", &idle) != ESP_OK) idle = 30;
        if (nvs_get_u16(h, "beep_vol", &vol) != ESP_OK) vol = 50;
        nvs_close(h);
    }
    /* 第二十节: 界面值必须同步下发引擎, 避免"显示 50% 但引擎仍是 0" */
    settings_vol_committed = (uint8_t)vol;
    audio_set_beep_volume((uint8_t)vol);
    ESP_LOGI(TAG, "音量档位同步: 界面/NVS/引擎 = %u%%", (unsigned)vol);

    /* ---- 壁纸轮播(置顶, 开机恢复上次的开关/间隔/模式) ---- */
    settings_slide_switch = settings_switch_row(cont, "壁纸轮播", s_slide_on,
                                                settings_slide_on_cb);

    settings_row(cont, "切换时间", &settings_slide_slider, &settings_slide_val,
                 SLIDE_SEC_MIN, SLIDE_SEC_MAX, s_slide_sec, settings_slide_interval_cb);
    {
        char ibuf[24];
        settings_slide_interval_format(ibuf, sizeof(ibuf), s_slide_sec);
        lv_label_set_text(settings_slide_val, ibuf);
    }

    settings_slide_rand_switch = settings_switch_row(cont, "随机切换", s_slide_rand,
                                                     settings_slide_rand_cb);
    settings_slide_update_enabled();

    settings_row(cont, "亮度", &settings_bright_slider, &settings_bright_val,
                 10, 100, backlight_get_percent(), settings_bright_cb);
    lv_label_set_text_fmt(settings_bright_val, "%d%%", backlight_get_percent());

    settings_row(cont, "自动熄屏", &settings_idle_slider, &settings_idle_val,
                 5, 120, idle, settings_idle_cb);
    lv_label_set_text_fmt(settings_idle_val, "%d 秒", idle);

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
    /* 轮播状态以内存态为准(恢复出厂/其它入口改动后同步回界面) */
    settings_slide_refresh_ui();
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
