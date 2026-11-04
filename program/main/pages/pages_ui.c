/* Aux UI pages: toast / error box / status bar / BLE page / video page / about page / NFC pages / voice overlay / home quick btns / setup wizard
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
#include "battery.h"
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
#include <strings.h>
#include <unistd.h>
#include <dirent.h>
#include "gif_wallpaper.h"
#include "pages_internal.h"

/* ===================================================================
 *  P6 增强: 统一提示 / 顶部状态栏 / 视频控制条 / 语音对话状态
 * =================================================================== */

/* ---------- 统一提示(临时 toast) ---------- */
static void ui_toast_timer_cb(lv_timer_t *t)
{
    lv_obj_t *box = (lv_obj_t *)lv_timer_get_user_data(t);
    if (box) lv_obj_del(box);
    lv_timer_del(t);
}

void ui_toast(const char *msg)
{
    if (msg == NULL) return;
    lv_obj_t *layer = lv_layer_top();
    lv_obj_t *box = lv_obj_create(layer);
    lv_obj_set_size(box, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_align(box, LV_ALIGN_BOTTOM_MID, 0, -20);
    lv_obj_set_style_bg_color(box, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_80, 0);
    lv_obj_set_style_radius(box, 10, 0);
    lv_obj_set_style_border_width(box, 0, 0);
    lv_obj_set_style_pad_all(box, 10, 0);
    lv_obj_set_style_shadow_width(box, 0, 0);
    lv_obj_t *t = lv_label_create(box);
    lv_label_set_text(t, msg);
    lv_obj_set_style_text_color(t, lv_color_hex(0xFFFFFF), 0);
    fonts_apply_cn(t);
    lv_timer_create(ui_toast_timer_cb, 2600, box);
}

/* ---------- 跨线程安全 toast (P1-06) ---------- */

/* 异步回调: 由 LVGL 线程执行, 负责释放调用方转移过来的消息副本并建 toast */
static void ui_toast_async_cb(void *arg)
{
    char *msg = arg;
    if (msg) {
        ui_toast(msg);
        free(msg);
    }
}

/* worker/esp_timer/BTC 等非 LVGL 线程的 toast 入口。
 *   - 已在 LVGL 线程: esp_lvgl_port 的锁是**递归互斥量**, 当前任务已持锁时
 *     lvgl_port_lock(1) 立即重入成功 → 直接同步创建, 不绕异步队列。
 *   - 其他线程: strdup 消息副本 → ui_async_call 转回 LVGL 线程; 回调负责 free。
 *   - ui_async_call 拿不到锁(500ms)返回 false 时, arg 所有权仍在调用方,
 *     必须 free, 否则每丢一次 UI 任务就泄漏一块消息缓冲(P2-35 同源问题)。
 * 不再有非 LVGL 线程直接调用 ui_toast 的路径 —— ui_toast 内部全程不取 LVGL 锁。 */
void ui_toast_async(const char *msg)
{
    if (msg == NULL) return;

    if (lvgl_port_lock(1)) {
        ui_toast(msg);
        lvgl_port_unlock();
        return;
    }

    char *copy = strdup(msg);
    if (copy == NULL) {
        ESP_LOGW("UI", "ui_toast_async: strdup 失败, 丢弃一次提示");
        return;
    }
    if (!ui_async_call(ui_toast_async_cb, copy)) {
        free(copy);   /* 入队失败: 所有权未转移, 释放 */
    }
}

/* ---------- 通用 overlay 安全关闭 (P1-07) ---------- */
static portMUX_TYPE s_overlay_close_mux = portMUX_INITIALIZER_UNLOCKED;

/* 关闭 overlay 的统一入口:
 *   1) 临界区内把句柄摘成 NULL —— 连滑两次/点击与手势同时触发时, 第二次直接返回;
 *   2) lv_indev_reset(NULL,NULL) 释放 indev 对对象的按压/滚动/手势引用;
 *   3) lv_obj_delete_async 把真正的释放推迟到本次事件链走完之后。
 * 为什么要异步: LVGL 禁止在对象自身的事件回调里同步删除该对象
 * (LV_EVENT_GESTURE 回调正是这种情况), 否则事件链/焦点链持有已释放指针。
 * 关于"手指还没松开": reset 会清掉当前按压对象与 gesture_sent 标记, 之后的
 * RELEASED 不会再落到正在关闭的 overlay, 也不会误触刚露出的底层页面;
 * 用户若要继续操作必须重新按下 —— 这正是关闭时的期望行为。
 * 本函数只做对象引用处理, 调用方须处于 LVGL 线程或已持有 lvgl_port 锁。 */
bool ui_overlay_close_async(lv_obj_t **p)
{
    if (p == NULL) return false;

    lv_obj_t *o;
    portENTER_CRITICAL(&s_overlay_close_mux);
    o = *p;
    *p = NULL;
    portEXIT_CRITICAL(&s_overlay_close_mux);
    if (o == NULL) return false;

    lv_indev_reset(NULL, NULL);
    lv_obj_delete_async(o);
    return true;
}

/* ---------- 阻塞式错误框 ---------- */
/* P1-07 补充: 原实现在"关闭"按钮的 CLICKED 回调里同步 lv_obj_del(msgbox 父容器),
 * 删除的是按钮的祖先对象, 事件链仍持有该 msgbox/按钮的指针。改为可摘静态句柄 +
 * 异步删除, 与各 overlay 走同一封装。 */
static lv_obj_t *s_error_mbox = NULL;

static void ui_error_close_cb(lv_event_t *e)
{
    lv_obj_t *mbox = (lv_obj_t *)lv_event_get_user_data(e);
    /* 只关闭当前登记的那个: 若期间又弹了新错误框(旧框已摘除待删), 旧框按钮
     * 不能误关新框。旧框本身已由 ui_show_error 摘 NULL 并排入异步删除。 */
    if (mbox == NULL || mbox != s_error_mbox) return;
    ui_overlay_close_async(&s_error_mbox);
}

void ui_show_error(const char *title, const char *msg)
{
    lv_obj_t *layer = lv_layer_top();
    /* 同一时刻只保留一个错误框: 旧框先摘句柄并异步删除, 避免被新句柄覆盖后
     * 失去唯一可达的关闭入口(旧框按钮的 user_data 仍指向旧框, 但其回调在
     * 身份比对失败时不再动作)。 */
    ui_overlay_close_async(&s_error_mbox);
    lv_obj_t *mbox = lv_msgbox_create(layer);
    s_error_mbox = mbox;
    lv_msgbox_add_title(mbox, title ? title : "错误");
    lv_msgbox_add_text(mbox, msg ? msg : "");
    lv_obj_t *btn = lv_msgbox_add_footer_button(mbox, "关闭");
    lv_obj_add_event_cb(btn, ui_error_close_cb, LV_EVENT_CLICKED, mbox);
    lv_obj_align(mbox, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(mbox, lv_color_hex(0x1a1a1a), 0);
    lv_obj_set_style_bg_opa(mbox, LV_OPA_COVER, 0);
    fonts_apply_cn(mbox);
}

/* ---------- 顶部状态栏(时间 / WiFi / BLE / NFC / SD / 电量) ---------- */
static lv_obj_t *s_status_bar = NULL;
/* 主题强调色(声明提前: ui_status_bar_create 在 ui_theme_accent_set 之前引用) */
static lv_color_t s_theme_accent = {0};
static bool s_theme_accent_valid = false;
static lv_obj_t *s_st_time = NULL;
static lv_obj_t *s_st_wifi = NULL;
static lv_obj_t *s_st_ble  = NULL;
static lv_obj_t *s_st_nfc  = NULL;
static lv_obj_t *s_st_sd   = NULL;
static lv_obj_t *s_st_bat  = NULL;
static lv_timer_t *s_status_timer = NULL;

/* BLE 连接管理页(点状态条 BT 进入) */
static lv_obj_t *s_ble_overlay = NULL;
static lv_obj_t *s_ble_status = NULL;
static lv_obj_t *s_ble_mac = NULL;
static lv_obj_t *s_ble_name = NULL;
static lv_obj_t *s_ble_disconn_btn = NULL;
static lv_timer_t *s_ble_timer = NULL;

static void ui_status_bar_refresh(void)
{
    if (!s_status_bar) return;

    time_t now = time(NULL);
    struct tm tm_info;
    localtime_r(&now, &tm_info);
    char buf[16];
    snprintf(buf, sizeof(buf), "%02d:%02d", tm_info.tm_hour, tm_info.tm_min);
    lv_label_set_text(s_st_time, buf);

    bool w = wifi_is_connected();
    lv_label_set_text(s_st_wifi, LV_SYMBOL_WIFI);
    lv_obj_set_style_text_color(s_st_wifi, w ? lv_color_hex(0x40E040) : lv_color_hex(0x888888), 0);

    bool b = ble_is_connected();
    lv_label_set_text(s_st_ble, "BT");
    lv_obj_set_style_text_color(s_st_ble, b ? lv_color_hex(0x40E040) : lv_color_hex(0x888888), 0);

    bool n = nfc_is_ready();
    lv_label_set_text(s_st_nfc, "NFC");
    lv_obj_set_style_text_color(s_st_nfc, n ? lv_color_hex(0x40A0FF) : lv_color_hex(0x888888), 0);

    /* SD 卡: 实时探测"在位且可读"(热插拔监控 2s 周期), 绿=可读, 灰=未检测到。
     * 原先只看 fatfs_is_mounted()(开机挂载结果一次性标志), 拔卡/插卡永远不更新。
     * 用文字代替 FontAwesome 图标, 因为本项目默认 font 是 montserrat14, 不含 FA 字形 */
    bool sd = fatfs_sd_alive();
    lv_label_set_text(s_st_sd, "SD");
    lv_obj_set_style_text_color(s_st_sd, sd ? lv_color_hex(0x40E040) : lv_color_hex(0x555555), 0);

    /* 电量: 硬件未接电池检测时隐藏图标(避免像故障显示"--");
     * 接通时显示电池符号+百分比, 低电转红/黄。
     * 电池符号按电量分级: FULL/3/2/1/EMPTY */
    if (battery_available()) {
        uint8_t pct = 0;
        if (battery_get_percent(&pct) == ESP_OK) {
            lv_color_t c = (pct < 15) ? lv_color_hex(0xE04040)
                          : (pct < 40) ? lv_color_hex(0xE0E000)
                          : lv_color_hex(0x40E040);
            const char *bat_sym = (pct >= 85) ? LV_SYMBOL_BATTERY_FULL
                                : (pct >= 60) ? LV_SYMBOL_BATTERY_3
                                : (pct >= 35) ? LV_SYMBOL_BATTERY_2
                                : (pct >= 15) ? LV_SYMBOL_BATTERY_1
                                :               LV_SYMBOL_BATTERY_EMPTY;
            lv_label_set_text_fmt(s_st_bat, "%s %d%%", bat_sym, pct);
            lv_obj_set_style_text_color(s_st_bat, c, 0);
            lv_obj_remove_flag(s_st_bat, LV_OBJ_FLAG_HIDDEN);
        } else {
            /* 读取失败: 显示空电池图标提示异常, 不再隐藏 */
            lv_label_set_text(s_st_bat, LV_SYMBOL_BATTERY_EMPTY);
            lv_obj_set_style_text_color(s_st_bat, lv_color_hex(0xE04040), 0);
            lv_obj_remove_flag(s_st_bat, LV_OBJ_FLAG_HIDDEN);
        }
    } else {
        /* 本机未配备电量检测: 隐藏电量项, 避免误导用户以为没电 */
        lv_obj_add_flag(s_st_bat, LV_OBJ_FLAG_HIDDEN);
    }
}

static void ui_status_bar_timer_cb(lv_timer_t *t)
{
    LV_UNUSED(t);
    ui_status_bar_refresh();
}

static void ui_status_bar_ble_click_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    ui_ble_page_open();
}

static void ui_status_bar_wifi_click_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    ESP_LOGI("FUNCLIST", "路径定位: 状态栏 WiFi 图标被点击");
    app_wifi_page_open();
}

static void ui_status_bar_bat_click_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    if (!battery_available()) {
        ui_toast("本机未配备电量检测");
        return;
    }
    uint8_t pct = 0;
    if (battery_get_percent(&pct) == ESP_OK) {
        char buf[32];
        snprintf(buf, sizeof(buf), "电量: %d%%", pct);
        ui_toast(buf);
    } else {
        ui_toast("电量读取失败");
    }
}

static void ui_status_bar_nfc_click_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    ui_nfc_page_open();
}

static void ui_status_bar_sd_click_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    ui_toast(fatfs_sd_alive() ? "SD 卡正常" : "未检测到 SD 卡");
}

/* ui_async_call: 供非 LVGL 线程(BTC 回调/worker/esp_timer)安全入队 UI 操作。
 * lv_async_call 本体直接改 LVGL 定时器/异步链表, 入队侧无锁是数据竞争
 * (esp_lvgl_port 只保证回调执行侧持锁), 故这里包 lvgl_port_lock。 */
bool ui_async_call(lv_async_cb_t cb, void *arg)
{
    if (!lvgl_port_lock(500)) {
        ESP_LOGW("UI", "ui_async_call: 拿不到 LVGL 锁, 丢弃一次 UI 任务");
        return false;   /* 调用方负责释放 arg */
    }
    lv_async_call(cb, arg);
    lvgl_port_unlock();
    return true;        /* arg 所有权已转移给 LVGL 线程回调 */
}

/* 主题强调色: BLE 配置服务(cmd 3)下发 RGB, 应用于状态栏底色并持久化。
 * 调用方在 BTC 回调上下文 —— NVS 写与样式操作都转到 LVGL 线程执行。 */
typedef struct { uint8_t r, g, b; } theme_acc_job_t;


static void ui_theme_accent_apply_cb(void *arg)
{
    theme_acc_job_t *t = arg;
    s_theme_accent = lv_color_make(t->r, t->g, t->b);
    s_theme_accent_valid = true;
    nvs_handle_t h;
    if (nvs_open("config", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, "theme_r", (int32_t)t->r);
        nvs_set_i32(h, "theme_g", (int32_t)t->g);
        nvs_set_i32(h, "theme_b", (int32_t)t->b);
        nvs_commit(h);
        nvs_close(h);
    }
    if (s_status_bar) {
        lv_obj_set_style_bg_color(s_status_bar, s_theme_accent, 0);
    }
    free(t);
}

void ui_theme_accent_set(uint8_t r, uint8_t g, uint8_t b)
{
    theme_acc_job_t *t = malloc(sizeof(*t));
    if (t == NULL) return;
    t->r = r; t->g = g; t->b = b;
    /* P2-35: 失败时回调不会 free(t), 由调用方释放 */
    if (!ui_async_call(ui_theme_accent_apply_cb, t)) free(t);
}

void ui_status_bar_create(void)
{
    if (s_status_bar) return;
    lv_obj_t *layer = lv_layer_top();
    s_status_bar = lv_obj_create(layer);
    /* 恢复持久化的主题强调色(无记录保持默认黑) */
    {
        nvs_handle_t h;
        int32_t r, g, b;
        if (nvs_open("config", NVS_READONLY, &h) == ESP_OK &&
            nvs_get_i32(h, "theme_r", &r) == ESP_OK &&
            nvs_get_i32(h, "theme_g", &g) == ESP_OK &&
            nvs_get_i32(h, "theme_b", &b) == ESP_OK &&
            r >= 0 && r < 256 && g >= 0 && g < 256 && b >= 0 && b < 256) {
            s_theme_accent = lv_color_make((uint8_t)r, (uint8_t)g, (uint8_t)b);
            s_theme_accent_valid = true;
        }
        nvs_close(h);
    }
    /* 圆屏顶部极窄, 贴顶 y=0 ~ y=18 区间都在圆形裁切范围内。
     * 下挪 y=12 → container 顶部在 y=12, 此处圆内宽度 ≈ 195px,
     * 到 container 底部 y=50 时圆内宽度 ≈ 280px, 全部在圆屏内。
     * 高度 38 给字形留出充分空间, 宽度 190 居中。 */
    lv_obj_set_size(s_status_bar, 190, 38);
    lv_obj_align(s_status_bar, LV_ALIGN_TOP_MID, 0, 12);
    lv_obj_set_style_bg_color(s_status_bar,
                              s_theme_accent_valid ? s_theme_accent
                                                   : lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_status_bar, LV_OPA_50, 0);
    lv_obj_set_style_radius(s_status_bar, 0, 0);
    lv_obj_set_style_border_width(s_status_bar, 0, 0);
    lv_obj_set_style_pad_left(s_status_bar, 4, 0);
    lv_obj_set_style_pad_right(s_status_bar, 4, 0);
    lv_obj_set_style_shadow_width(s_status_bar, 0, 0);
    lv_obj_set_flex_flow(s_status_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_status_bar, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    s_st_time = lv_label_create(s_status_bar);
    s_st_wifi = lv_label_create(s_status_bar);
    s_st_ble  = lv_label_create(s_status_bar);
    s_st_nfc  = lv_label_create(s_status_bar);
    s_st_sd   = lv_label_create(s_status_bar);
    s_st_bat  = lv_label_create(s_status_bar);

    /* 所有状态项统一设置, 避免 WiFi 等符号因字形过大被圆屏裁切 */
    lv_obj_t *st_labels[] = {s_st_time, s_st_wifi, s_st_ble, s_st_nfc, s_st_sd, s_st_bat};
    for (int i = 0; i < 6; i++) {
        lv_obj_set_style_text_color(st_labels[i], lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_text_align(st_labels[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_outline_stroke_width(st_labels[i], 1, 0);
        lv_obj_set_style_text_outline_stroke_color(st_labels[i], lv_color_hex(0x000000), 0);
        lv_obj_set_style_text_outline_stroke_opa(st_labels[i], LV_OPA_80, 0);
    }

    /* 点击事件: WiFi → WiFi 页, BT → BLE 管理页, NFC → NFC 页, 电池 → 提示 */
    lv_obj_add_flag(s_st_wifi, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_st_wifi, ui_status_bar_wifi_click_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_add_flag(s_st_ble, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_st_ble, ui_status_bar_ble_click_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_add_flag(s_st_nfc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_st_nfc, ui_status_bar_nfc_click_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_add_flag(s_st_sd, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_st_sd, ui_status_bar_sd_click_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_add_flag(s_st_bat, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_st_bat, ui_status_bar_bat_click_cb, LV_EVENT_CLICKED, NULL);

    ui_status_bar_refresh();
    s_status_timer = lv_timer_create(ui_status_bar_timer_cb, 1000, NULL);
}

void ui_status_bar_update(void)
{
    ui_status_bar_refresh();
}

void ui_status_bar_set_visible(bool visible)
{
    if (!s_status_bar) return;
    if (visible) lv_obj_remove_flag(s_status_bar, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(s_status_bar, LV_OBJ_FLAG_HIDDEN);
}

/* ---------- BLE 连接管理页(点状态条 BT 进入) ---------- */
static void ui_ble_refresh(void)
{
    if (!s_ble_overlay) return;
    uint8_t mac[6];
    bool conn = ble_get_peer_addr(mac);
    lv_label_set_text(s_ble_status, conn ? "状态：已连接" : "状态：未连接（广播中）");
    lv_obj_set_style_text_color(s_ble_status, conn ? lv_color_hex(0x40E040) : lv_color_hex(0xE0E000), 0);
    if (conn) {
        char buf[40];
        snprintf(buf, sizeof(buf), "对端：%02X:%02X:%02X:%02X:%02X:%02X",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        lv_label_set_text(s_ble_mac, buf);
    } else {
        lv_label_set_text(s_ble_mac, "对端：—");
    }
    lv_obj_clear_state(s_ble_disconn_btn, LV_STATE_DISABLED);
    if (!conn) lv_obj_add_state(s_ble_disconn_btn, LV_STATE_DISABLED);
}

static void ui_ble_timer_cb(lv_timer_t *t)
{
    LV_UNUSED(t);
    ui_ble_refresh();
}

static void ui_ble_disconnect_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    esp_err_t r = ble_disconnect();
    ui_toast(r == ESP_OK ? "已断开，等待手机重连" : "当前未连接");
    ui_ble_refresh();
}

static void ui_ble_exit_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    ui_ble_page_close();
}

void ui_ble_page_open(void)
{
    if (s_ble_overlay) return;
    ui_status_bar_set_visible(false);

    s_ble_overlay = lv_obj_create(guider_ui.image);
    lv_obj_set_size(s_ble_overlay, LCD_WID, LCD_HIGH);
    lv_obj_align(s_ble_overlay, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(s_ble_overlay, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_ble_overlay, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_ble_overlay, LCD_WID / 2, 0);
    lv_obj_set_style_clip_corner(s_ble_overlay, true, 0);
    lv_obj_set_style_border_width(s_ble_overlay, 0, 0);
    lv_obj_set_style_pad_all(s_ble_overlay, 0, 0);
    lv_obj_remove_flag(s_ble_overlay, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *card = lv_obj_create(s_ble_overlay);
    lv_obj_set_size(card, 264, 244);
    lv_obj_align(card, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x181818), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_90, 0);
    lv_obj_set_style_radius(card, 16, 0);
    lv_obj_set_style_border_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, 16, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(card, 10, 0);

    lv_obj_t *title = lv_label_create(card);
    lv_label_set_text(title, "蓝牙连接");
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), 0);
    fonts_apply_cn(title);

    s_ble_status = lv_label_create(card);
    lv_obj_set_style_text_color(s_ble_status, lv_color_hex(0xFFFFFF), 0);
    fonts_apply_cn(s_ble_status);

    s_ble_mac = lv_label_create(card);
    lv_obj_set_style_text_color(s_ble_mac, lv_color_hex(0xBBBBBB), 0);
    fonts_apply_cn(s_ble_mac);

    s_ble_name = lv_label_create(card);
    lv_label_set_text(s_ble_name, "本机名称：MY-BLE");
    lv_obj_set_style_text_color(s_ble_name, lv_color_hex(0xBBBBBB), 0);
    fonts_apply_cn(s_ble_name);

    lv_obj_t *hint = lv_label_create(card);
    lv_label_set_text(hint, "手机蓝牙搜索 MY-BLE 并连接");
    lv_obj_set_style_text_color(hint, lv_color_hex(0x888888), 0);
    fonts_apply_cn(hint);

    lv_obj_t *row = lv_obj_create(card);
    lv_obj_set_size(row, LV_PCT(100), 56);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    s_ble_disconn_btn = lv_btn_create(row);
    lv_obj_set_size(s_ble_disconn_btn, 120, 44);
    lv_obj_set_style_radius(s_ble_disconn_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_t *dl = lv_label_create(s_ble_disconn_btn);
    lv_label_set_text(dl, "断开连接");
    fonts_apply_cn(dl);
    lv_obj_add_event_cb(s_ble_disconn_btn, ui_ble_disconnect_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *exit_btn = lv_btn_create(row);
    lv_obj_set_size(exit_btn, 56, 44);
    lv_obj_set_style_radius(exit_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_t *el = lv_label_create(exit_btn);
    lv_label_set_text(el, LV_SYMBOL_CLOSE);
    lv_obj_add_event_cb(exit_btn, ui_ble_exit_cb, LV_EVENT_CLICKED, NULL);

    ui_ble_refresh();
    page_enable_swipe_back(s_ble_overlay, ui_ble_page_close);
    s_ble_timer = lv_timer_create(ui_ble_timer_cb, 1000, NULL);
}

void ui_ble_page_close(void)
{
    if (s_ble_timer) { lv_timer_del(s_ble_timer); s_ble_timer = NULL; }
    ui_overlay_close_async(&s_ble_overlay);
    s_ble_status = NULL;
    s_ble_mac = NULL;
    s_ble_name = NULL;
    s_ble_disconn_btn = NULL;
    ui_status_bar_set_visible(true);
}

bool ui_ble_page_is_open(void)
{
    return s_ble_overlay != NULL;
}

/* ---------- 视频播放页 + 控制条 ---------- */
static lv_obj_t *s_video_overlay = NULL;
static lv_obj_t *s_video_ctrl = NULL;
static lv_obj_t *s_video_play_btn = NULL;
static lv_obj_t *s_video_time = NULL;
static lv_obj_t *s_video_slider = NULL;   /* 可拖动进度条(seek) */
static lv_timer_t *s_video_timer = NULL;
static bool s_video_paused = false;
static bool s_video_seeking = false;      /* 用户正拖动进度条, 暂停自动刷新 */

/* 把秒数格式化为 MM:SS */
static void video_fmt_time(uint32_t secs, char *buf, size_t n)
{
    snprintf(buf, n, "%02u:%02u", (unsigned)(secs / 60), (unsigned)(secs % 60));
}

static void ui_video_timer_cb(lv_timer_t *t)
{
    LV_UNUSED(t);
    if (s_video_paused) return;

    uint32_t total = video_get_total_frames();
    uint32_t cur   = video_get_current_frame();
    uint32_t fps   = video_get_fps();
    if (fps == 0) fps = 15;

    uint32_t cur_secs   = (fps > 0) ? (cur / fps) : 0;
    uint32_t total_secs = (fps > 0 && total > 0) ? (total / fps) : 0;

    if (s_video_time) {
        char c[16], tot[16];
        video_fmt_time(cur_secs, c, sizeof(c));
        video_fmt_time(total_secs, tot, sizeof(tot));
        lv_label_set_text_fmt(s_video_time, "%s / %s", c, tot);
    }
    /* 拖动中不覆盖用户位置 */
    if (s_video_slider && !s_video_seeking && total > 0) {
        int32_t v = (int32_t)((uint64_t)cur * 1000 / total);
        if (v < 0) v = 0;
        if (v > 1000) v = 1000;
        lv_slider_set_value(s_video_slider, v, LV_ANIM_OFF);
    }
}

/* 拖动进度条: 按下标记 seeking, 释放执行 seek */
static void ui_video_slider_pressed_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    s_video_seeking = true;
}
static void ui_video_slider_released_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    if (s_video_slider) {
        int32_t v = lv_slider_get_value(s_video_slider);
        video_seek_ratio((uint16_t)v);
    }
    s_video_seeking = false;
}

static void ui_video_play_toggle_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    if (s_video_paused || !video_is_playing()) {
        s_video_paused = false;
        esp_err_t verr = video_play_demo();
        if (verr != ESP_OK) {
            ESP_LOGW("VIDEO_UI", "重新播放失败(%s)", esp_err_to_name(verr));
        }
        if (s_video_play_btn) {
            lv_obj_t *pl = lv_obj_get_child(s_video_play_btn, 0);
            if (pl) lv_label_set_text(pl, LV_SYMBOL_PAUSE);
        }
    } else {
        s_video_paused = true;
        if (video_play_stop() != ESP_OK) {
            ESP_LOGW("VIDEO_UI", "暂停: 视频任务未在 1s 内退出");
        }
        if (s_video_play_btn) {
            lv_obj_t *pl = lv_obj_get_child(s_video_play_btn, 0);
            if (pl) lv_label_set_text(pl, LV_SYMBOL_PLAY);
        }
    }
}

static void ui_video_stop_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    if (video_play_stop() != ESP_OK) {
        ESP_LOGW("VIDEO_UI", "停止: 视频任务未在 1s 内退出");
    }
    s_video_paused = false;
    if (s_video_time) lv_label_set_text(s_video_time, "00:00 / 00:00");
    if (s_video_slider) lv_slider_set_value(s_video_slider, 0, LV_ANIM_OFF);
    if (s_video_play_btn) {
        lv_obj_t *pl = lv_obj_get_child(s_video_play_btn, 0);
        if (pl) lv_label_set_text(pl, LV_SYMBOL_PLAY);
    }
}

static void ui_video_exit_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    ui_video_page_close();
}

bool ui_video_page_is_open(void)
{
    return s_video_overlay != NULL;
}

void ui_video_page_open(void)
{
    if (s_video_overlay) return;
    ui_status_bar_set_visible(false);

    s_video_overlay = lv_obj_create(guider_ui.image);
    lv_obj_set_size(s_video_overlay, LCD_WID, LCD_HIGH);
    lv_obj_align(s_video_overlay, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(s_video_overlay, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_video_overlay, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_video_overlay, LCD_WID / 2, 0);
    lv_obj_set_style_clip_corner(s_video_overlay, true, 0);
    lv_obj_set_style_border_width(s_video_overlay, 0, 0);
    lv_obj_set_style_pad_all(s_video_overlay, 0, 0);
    lv_obj_remove_flag(s_video_overlay, LV_OBJ_FLAG_SCROLLABLE);

    int ctrl_h = VIDEO_BOTTOM_RESERVED;
    s_video_ctrl = lv_obj_create(s_video_overlay);
    lv_obj_set_size(s_video_ctrl, LCD_WID, ctrl_h);
    lv_obj_align(s_video_ctrl, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(s_video_ctrl, lv_color_hex(0x101010), 0);
    lv_obj_set_style_bg_opa(s_video_ctrl, LV_OPA_80, 0);
    lv_obj_set_style_radius(s_video_ctrl, 0, 0);
    lv_obj_set_style_border_width(s_video_ctrl, 0, 0);
    lv_obj_set_style_pad_all(s_video_ctrl, 6, 0);
    lv_obj_set_flex_flow(s_video_ctrl, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_video_ctrl, LV_FLEX_ALIGN_SPACE_EVENLY,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    s_video_play_btn = lv_btn_create(s_video_ctrl);
    lv_obj_set_size(s_video_play_btn, 48, 48);
    lv_obj_set_style_radius(s_video_play_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_t *pl = lv_label_create(s_video_play_btn);
    lv_label_set_text(pl, LV_SYMBOL_PAUSE);
    lv_obj_add_event_cb(s_video_play_btn, ui_video_play_toggle_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *stop_btn = lv_btn_create(s_video_ctrl);
    lv_obj_set_size(stop_btn, 48, 48);
    lv_obj_set_style_radius(stop_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_t *sl = lv_label_create(stop_btn);
    lv_label_set_text(sl, LV_SYMBOL_STOP);
    lv_obj_add_event_cb(stop_btn, ui_video_stop_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *exit_btn = lv_btn_create(s_video_ctrl);
    lv_obj_set_size(exit_btn, 48, 48);
    lv_obj_set_style_radius(exit_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_t *el = lv_label_create(exit_btn);
    lv_label_set_text(el, LV_SYMBOL_CLOSE);
    lv_obj_add_event_cb(exit_btn, ui_video_exit_cb, LV_EVENT_CLICKED, NULL);

    s_video_slider = lv_slider_create(s_video_ctrl);
    lv_obj_set_size(s_video_slider, 120, 10);
    lv_slider_set_range(s_video_slider, 0, 1000);
    lv_slider_set_value(s_video_slider, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_video_slider, lv_color_hex(0x333333), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_video_slider, lv_color_hex(0x40A0FF), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_video_slider, lv_color_hex(0xFFFFFF), LV_PART_KNOB);
    lv_obj_set_style_radius(s_video_slider, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_add_event_cb(s_video_slider, ui_video_slider_pressed_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_video_slider, ui_video_slider_released_cb, LV_EVENT_RELEASED, NULL);

    s_video_time = lv_label_create(s_video_ctrl);
    lv_label_set_text(s_video_time, "00:00 / 00:00");
    lv_obj_set_style_text_color(s_video_time, lv_color_hex(0xFFFFFF), 0);

    s_video_paused = false;
    s_video_seeking = false;
    esp_err_t verr = video_play_demo();
    if (verr != ESP_OK) {
        ui_toast(verr == ESP_ERR_TIMEOUT ? "视频停止中，请稍后再试"
                                         : "未找到视频文件");
    }
    page_enable_swipe_back(s_video_overlay, ui_video_page_close);
    /* 进度刷新加快到 250ms, 使拖动 seek 与进度条更跟手 */
    s_video_timer = lv_timer_create(ui_video_timer_cb, 250, NULL);
}

void ui_video_page_close(void)
{
    if (s_video_timer) { lv_timer_del(s_video_timer); s_video_timer = NULL; }
    if (video_play_stop() != ESP_OK) {
        ESP_LOGW("VIDEO_UI", "退出视频页: 任务未在 1s 内退出, 继续收界面");
    }
    ui_overlay_close_async(&s_video_overlay);
    s_video_ctrl = NULL;
    s_video_play_btn = NULL;
    s_video_time = NULL;
    s_video_slider = NULL;
    ui_status_bar_set_visible(true);
}

/* ---------- 关于/设备信息页 ---------- */
static lv_obj_t *s_about_overlay = NULL;
static lv_obj_t *s_about_label = NULL;
static lv_timer_t *s_about_timer = NULL;

static void about_format_mac(const uint8_t m[6], char *buf, size_t n)
{
    snprintf(buf, n, "%02X:%02X:%02X:%02X:%02X:%02X",
             m[0], m[1], m[2], m[3], m[4], m[5]);
}

static void about_uptime_str(uint64_t secs, char *buf, size_t n)
{
    uint32_t h = (uint32_t)(secs / 3600);
    uint32_t m = (uint32_t)((secs % 3600) / 60);
    uint32_t s = (uint32_t)(secs % 60);
    snprintf(buf, n, "%02u:%02u:%02u", (unsigned)h, (unsigned)m, (unsigned)s);
}

static void ui_about_refresh(void)
{
    if (!s_about_label) return;

    char txt[640];
    char *p = txt;
    char *end = txt + sizeof(txt);

    const esp_app_desc_t *app = esp_app_get_description();
    p += snprintf(p, end - p, "固件版本: %s\n", app->version);
    p += snprintf(p, end - p, "IDF 版本: %s\n", esp_get_idf_version());
    p += snprintf(p, end - p, "构建时间: %s %s\n", app->date, app->time);

    esp_chip_info_t chip;
    esp_chip_info(&chip);
    const char *model = (chip.model == CHIP_ESP32S3) ? "ESP32-S3" : "ESP32";
    p += snprintf(p, end - p, "芯片: %s rev%d, %d 核\n",
                  model, chip.revision, chip.cores);

    /* MAC: WiFi STA / BLE */
    uint8_t wmac[6] = {0}, bmac[6] = {0};
    if (esp_read_mac(wmac, ESP_MAC_WIFI_STA) == ESP_OK) {
        char mb[24]; about_format_mac(wmac, mb, sizeof(mb));
        p += snprintf(p, end - p, "WiFi MAC: %s\n", mb);
    }
    if (esp_read_mac(bmac, ESP_MAC_BT) == ESP_OK) {
        char mb[24]; about_format_mac(bmac, mb, sizeof(mb));
        p += snprintf(p, end - p, "BLE MAC: %s\n", mb);
    }

    /* WiFi IP */
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta) {
        esp_netif_ip_info_t ip;
        if (esp_netif_get_ip_info(sta, &ip) == ESP_OK && ip.ip.addr != 0) {
            p += snprintf(p, end - p, "WiFi IP: " IPSTR "\n", IP2STR(&ip.ip));
        } else {
            p += snprintf(p, end - p, "WiFi IP: 未连接\n");
        }
    }

    /* SD 卡容量(通过 FatFS f_getfree, newlib 无 statvfs) */
    uint64_t sd_total = 0, sd_free = 0;
    if (fatfs_get_space(&sd_total, &sd_free) == ESP_OK && sd_total > 0) {
        p += snprintf(p, end - p, "SD 卡: %.1f GB / 剩余 %.1f GB\n",
                      (double)sd_total / (1024 * 1024 * 1024),
                      (double)sd_free / (1024 * 1024 * 1024));
    } else {
        p += snprintf(p, end - p, "SD 卡: 未挂载\n");
    }

    /* 电量检测能力 */
    p += snprintf(p, end - p, "电量检测: %s\n",
                  battery_available() ? "已启用" : "未配备");

    /* 堆内存 */
    p += snprintf(p, end - p, "可用堆: %lu KB (内部 %lu KB)\n",
                  (unsigned long)(esp_get_free_heap_size() / 1024),
                  (unsigned long)(esp_get_free_internal_heap_size() / 1024));

    /* 运行时长 */
    uint64_t up_s = (uint64_t)(esp_timer_get_time() / 1000000);
    char up[16]; about_uptime_str(up_s, up, sizeof(up));
    p += snprintf(p, end - p, "运行时长: %s", up);

    lv_label_set_text(s_about_label, txt);
}

static void ui_about_timer_cb(lv_timer_t *t)
{
    LV_UNUSED(t);
    ui_about_refresh();   /* 运行时长/堆/连接态实时刷新 */
}

static void ui_about_back_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    ui_about_page_close();
}

bool ui_about_page_is_open(void)
{
    return s_about_overlay != NULL;
}

void ui_about_page_open(void)
{
    if (s_about_overlay) return;
    ui_status_bar_set_visible(false);

    s_about_overlay = lv_obj_create(guider_ui.image);
    lv_obj_set_size(s_about_overlay, LCD_WID, LCD_HIGH);
    lv_obj_align(s_about_overlay, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(s_about_overlay, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_about_overlay, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_about_overlay, LCD_WID / 2, 0);
    lv_obj_set_style_clip_corner(s_about_overlay, true, 0);
    lv_obj_set_style_border_width(s_about_overlay, 0, 0);
    lv_obj_set_style_pad_all(s_about_overlay, 0, 0);
    lv_obj_remove_flag(s_about_overlay, LV_OBJ_FLAG_SCROLLABLE);

    /* 顶栏: 返回 + 标题 */
    lv_obj_t *header = lv_obj_create(s_about_overlay);
    lv_obj_set_size(header, 260, 40);
    lv_obj_align(header, LV_ALIGN_TOP_MID, 0, 34);
    lv_obj_set_style_bg_opa(header, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(header, 0, 0);
    lv_obj_set_style_pad_all(header, 0, 0);

    lv_obj_t *back = lv_btn_create(header);
    lv_obj_set_size(back, 40, 40);
    lv_obj_align(back, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, 0);
    lv_obj_add_event_cb(back, ui_about_back_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *bl = lv_label_create(back);
    lv_label_set_text(bl, LV_SYMBOL_LEFT);
    lv_obj_center(bl);

    lv_obj_t *title = lv_label_create(header);
    lv_label_set_text(title, "关于设备");
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), 0);
    lv_obj_align(title, LV_ALIGN_CENTER, 0, 0);
    fonts_apply_cn(title);

    /* 信息内容(可滚动) */
    lv_obj_t *cont = lv_obj_create(s_about_overlay);
    lv_obj_set_size(cont, 280, 230);
    lv_obj_align(cont, LV_ALIGN_CENTER, 0, 18);
    lv_obj_set_style_bg_opa(cont, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(cont, 0, 0);
    lv_obj_set_style_pad_all(cont, 4, 0);
    lv_obj_set_flex_flow(cont, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_flag(cont, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(cont, LV_SCROLLBAR_MODE_AUTO);

    s_about_label = lv_label_create(cont);
    lv_label_set_text(s_about_label, "");
    lv_obj_set_style_text_color(s_about_label, lv_color_hex(0xE0E0E0), 0);
    lv_obj_set_style_text_align(s_about_label, LV_TEXT_ALIGN_LEFT, 0);
    lv_label_set_long_mode(s_about_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_about_label, 268);
    fonts_apply_cn(s_about_label);

    ui_about_refresh();
    page_enable_swipe_back(s_about_overlay, ui_about_page_close);
    s_about_timer = lv_timer_create(ui_about_timer_cb, 1000, NULL);
}

void ui_about_page_close(void)
{
    if (s_about_timer) { lv_timer_del(s_about_timer); s_about_timer = NULL; }
    ui_overlay_close_async(&s_about_overlay);
    s_about_label = NULL;
    ui_status_bar_set_visible(true);
}

/* ---------- NFC 设置页(状态 + 映射 + 重载 + 打卡日志) ---------- */
static lv_obj_t *s_nfc_overlay = NULL;
static lv_obj_t *s_nfc_label   = NULL;
static lv_obj_t *s_nfc_punch_label = NULL;  /* N1: 打卡日志区 */
static lv_timer_t *s_nfc_timer = NULL;

/* 前向声明(N3 绑定 UI 在后面定义) */
void ui_nfc_page_open_bind(void);
void ui_nfc_page_close_bind(void);
void ui_nfc_page_open_bind_result(void);

/* N1: 读取打卡日志末尾 3 行到文本区 */
static void ui_nfc_punch_refresh(void)
{
    if (!s_nfc_punch_label) return;
    static char punch_buf[384];
    char *p = punch_buf;
    char *end = punch_buf + sizeof(punch_buf);
    p += snprintf(p, end - p, "— 打卡日志 —\n");
    int total = nfc_punch_log_count();
    if (total <= 0) {
        snprintf(p, end - p, "(暂无记录)");
    } else {
        int start = total - 3; if (start < 0) start = 0;
        for (int i = start; i < total; i++) {
            char line[128];
            if (nfc_punch_log_read(i, line, sizeof(line))) {
                /* CSV: iso时间,uid,摘要,rule — 展示 uid + 时间 + rule */
                p += snprintf(p, end - p, "%s\n", line);
            }
        }
    }
    lv_label_set_text(s_nfc_punch_label, punch_buf);
}

static void ui_nfc_refresh(void)
{
    if (!s_nfc_label) return;

    char txt[320];
    char *p = txt;
    char *end = txt + sizeof(txt);

    /* 芯片状态 */
    bool ready = nfc_is_ready();
    p += snprintf(p, end - p, "NFC 芯片: %s\n", ready ? "在线" : "未检测到");

    /* 固件版本 */
    if (ready) {
        uint8_t fw[4] = {0};
        if (nfc_get_firmware_version(fw) == ESP_OK) {
            p += snprintf(p, end - p, "固件: IC=%02X V%d.%d\n", fw[0], fw[1], fw[2]);
        }
    }

    /* 映射表状态 */
    int cnt = nfc_action_count();
    p += snprintf(p, end - p, "映射规则: %d 条\n", cnt);
    p += snprintf(p, end - p, "映射文件: /sdcard/nfc_map.txt\n");
    int punch_cnt = nfc_punch_log_count();
    p += snprintf(p, end - p, "打卡记录: %d 条\n", punch_cnt < 0 ? 0 : punch_cnt);

    lv_label_set_text(s_nfc_label, txt);
    ui_nfc_punch_refresh();
}

static void ui_nfc_timer_cb(lv_timer_t *t)
{
    LV_UNUSED(t);
    ui_nfc_refresh();
}

static void ui_nfc_back_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    ui_nfc_page_close();
}

static void ui_nfc_reload_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    int cnt = nfc_action_reload();
    if (cnt >= 0) {
        char buf[48];
        snprintf(buf, sizeof(buf), "已重载 %d 条规则", cnt);
        ui_toast(buf);
    } else {
        ui_toast("重载失败, 已回落默认");
    }
    ui_nfc_refresh();
}

static void ui_nfc_punch_clear_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    esp_err_t r = nfc_punch_log_clear();
    ui_toast(r == ESP_OK ? "已清空打卡日志" : "清空失败");
    ui_nfc_refresh();
}

bool ui_nfc_page_is_open(void)
{
    return s_nfc_overlay != NULL;
}

void ui_nfc_page_open(void)
{
    if (s_nfc_overlay) return;
    ui_status_bar_set_visible(false);

    s_nfc_overlay = lv_obj_create(guider_ui.image);
    lv_obj_set_size(s_nfc_overlay, LCD_WID, LCD_HIGH);
    lv_obj_align(s_nfc_overlay, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(s_nfc_overlay, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_nfc_overlay, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_nfc_overlay, LCD_WID / 2, 0);
    lv_obj_set_style_clip_corner(s_nfc_overlay, true, 0);
    lv_obj_set_style_border_width(s_nfc_overlay, 0, 0);
    lv_obj_set_style_pad_all(s_nfc_overlay, 0, 0);
    lv_obj_remove_flag(s_nfc_overlay, LV_OBJ_FLAG_SCROLLABLE);

    /* 顶栏 */
    lv_obj_t *header = lv_obj_create(s_nfc_overlay);
    lv_obj_set_size(header, 260, 40);
    lv_obj_align(header, LV_ALIGN_TOP_MID, 0, 34);
    lv_obj_set_style_bg_opa(header, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(header, 0, 0);
    lv_obj_set_style_pad_all(header, 0, 0);

    lv_obj_t *back = lv_btn_create(header);
    lv_obj_set_size(back, 40, 40);
    lv_obj_align(back, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, 0);
    lv_obj_add_event_cb(back, ui_nfc_back_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *bl = lv_label_create(back);
    lv_label_set_text(bl, LV_SYMBOL_LEFT);
    lv_obj_center(bl);

    lv_obj_t *title = lv_label_create(header);
    lv_label_set_text(title, "NFC 设置");
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), 0);
    lv_obj_align(title, LV_ALIGN_CENTER, 0, 0);
    fonts_apply_cn(title);

    /* 信息内容 */
    lv_obj_t *cont = lv_obj_create(s_nfc_overlay);
    lv_obj_set_size(cont, 280, 100);
    lv_obj_align(cont, LV_ALIGN_TOP_MID, 0, 88);
    lv_obj_set_style_bg_opa(cont, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(cont, 0, 0);
    lv_obj_set_style_pad_all(cont, 4, 0);
    lv_obj_remove_flag(cont, LV_OBJ_FLAG_SCROLLABLE);

    s_nfc_label = lv_label_create(cont);
    lv_label_set_text(s_nfc_label, "");
    lv_obj_set_style_text_color(s_nfc_label, lv_color_hex(0xE0E0E0), 0);
    lv_obj_set_style_text_align(s_nfc_label, LV_TEXT_ALIGN_LEFT, 0);
    lv_label_set_long_mode(s_nfc_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_nfc_label, 268);
    fonts_apply_cn(s_nfc_label);

    /* N1: 打卡日志区 (压缩高度, 避免与底部按钮重叠) */
    lv_obj_t *pcont = lv_obj_create(s_nfc_overlay);
    lv_obj_set_size(pcont, 280, 96);
    lv_obj_align(pcont, LV_ALIGN_TOP_MID, 0, 196);
    lv_obj_set_style_bg_opa(pcont, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(pcont, 0, 0);
    lv_obj_set_style_pad_all(pcont, 4, 0);
    lv_obj_remove_flag(pcont, LV_OBJ_FLAG_SCROLLABLE);

    s_nfc_punch_label = lv_label_create(pcont);
    lv_label_set_text(s_nfc_punch_label, "— 打卡日志 —\n(暂无记录)");
    lv_obj_set_style_text_color(s_nfc_punch_label, lv_color_hex(0xB0B0B0), 0);
    lv_obj_set_style_text_align(s_nfc_punch_label, LV_TEXT_ALIGN_LEFT, 0);
    lv_label_set_long_mode(s_nfc_punch_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_nfc_punch_label, 268);
    fonts_apply_cn(s_nfc_punch_label);

    /* 底部操作按钮行: 重载 / 清空打卡 / 绑定卡片 (flex 均匀分布, 避免互相重叠) */
    lv_obj_t *btn_row = lv_obj_create(s_nfc_overlay);
    lv_obj_set_size(btn_row, 288, 40);
    lv_obj_align(btn_row, LV_ALIGN_BOTTOM_MID, 0, -30);
    lv_obj_set_style_bg_opa(btn_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(btn_row, 0, 0);
    lv_obj_set_style_pad_all(btn_row, 0, 0);
    lv_obj_set_flex_flow(btn_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(btn_row, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    /* 重载按钮 */
    lv_obj_t *reload_btn = lv_btn_create(btn_row);
    lv_obj_set_size(reload_btn, 88, 36);
    lv_obj_set_style_radius(reload_btn, 18, 0);
    lv_obj_add_event_cb(reload_btn, ui_nfc_reload_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *rl = lv_label_create(reload_btn);
    lv_label_set_text(rl, LV_SYMBOL_REFRESH " 重载");
    lv_obj_center(rl);
    fonts_apply_cn(rl);

    /* 清空打卡日志按钮 */
    lv_obj_t *clr_btn = lv_btn_create(btn_row);
    lv_obj_set_size(clr_btn, 96, 36);
    lv_obj_set_style_radius(clr_btn, 18, 0);
    lv_obj_add_event_cb(clr_btn, ui_nfc_punch_clear_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl = lv_label_create(clr_btn);
    lv_label_set_text(cl, LV_SYMBOL_TRASH " 清空");
    lv_obj_center(cl);
    fonts_apply_cn(cl);

    /* 绑定卡片按钮 */
    lv_obj_t *bind_btn = lv_btn_create(btn_row);
    lv_obj_set_size(bind_btn, 88, 36);
    lv_obj_set_style_radius(bind_btn, 18, 0);
    lv_obj_add_event_cb(bind_btn, (lv_event_cb_t)ui_nfc_page_open_bind, LV_EVENT_CLICKED, NULL);
    lv_obj_t *bl2 = lv_label_create(bind_btn);
    lv_label_set_text(bl2, LV_SYMBOL_PLUS " 绑定");
    lv_obj_center(bl2);
    fonts_apply_cn(bl2);

    ui_nfc_refresh();
    page_enable_swipe_back(s_nfc_overlay, ui_nfc_page_close);
    s_nfc_timer = lv_timer_create(ui_nfc_timer_cb, 2000, NULL);
}

void ui_nfc_page_close(void)
{
    if (s_nfc_timer) { lv_timer_del(s_nfc_timer); s_nfc_timer = NULL; }
    ui_overlay_close_async(&s_nfc_overlay);
    s_nfc_label = NULL;
    s_nfc_punch_label = NULL;
    ui_status_bar_set_visible(true);
}

/* ---------- N3: NFC 卡片绑定 UI ---------- */
static lv_obj_t *s_nfc_bind_overlay = NULL;
static lv_obj_t *s_nfc_bind_label   = NULL;
static lv_obj_t *s_nfc_bind_img_ddl = NULL;  /* 图片下拉 */
static lv_obj_t *s_nfc_bind_scr_ddl = NULL;  /* 界面下拉 */
static lv_obj_t *s_nfc_bind_snd_sw  = NULL;  /* 提示音开关 */
static lv_obj_t *s_nfc_bind_vid_sw  = NULL;  /* 视频开关 */
static lv_obj_t *s_nfc_bind_save_btn = NULL;
/* N3 NDEF 区 + 扩展字段控件 */
static lv_obj_t *s_nfc_bind_ndef_label = NULL;   /* NDEF 内容显示 */
static lv_obj_t *s_nfc_bind_ndef_write_wp_btn = NULL;  /* 写当前壁纸为 NDEF Text */
static lv_obj_t *s_nfc_bind_ndef_write_url_ta = NULL;  /* URL 文本框 */
static lv_obj_t *s_nfc_bind_ndef_write_url_btn = NULL; /* 写 URL 按钮 */
static lv_obj_t *s_nfc_bind_audio_ta = NULL;           /* 音频文件名 */
static lv_obj_t *s_nfc_bind_bright_slider = NULL;      /* 亮度滑块 0-100 */
static lv_obj_t *s_nfc_bind_bright_val = NULL;
static lv_obj_t *s_nfc_bind_stay_ta = NULL;            /* 停留阈值 ms (数字) */
static lv_obj_t *s_nfc_bind_jump_ddl = NULL;           /* 长贴跳图 */

static char s_nfc_bind_uid[20] = {0};  /* 捕获到的 UID */
/* N3 捕获到的 NDEF 快照 (锁内拷贝后保存到全局) */
static bool          s_nfc_bind_has_ndef = false;
static ndef_record_t s_nfc_bind_ndef;

/* 捕获回调(NFC 任务上下文): 转到 LVGL 线程更新 UI — 扩展版带 NDEF */
static void ui_nfc_capture_cb_ext(const char *uid_hex, const ndef_record_t *ndef)
{
    strncpy(s_nfc_bind_uid, uid_hex, sizeof(s_nfc_bind_uid) - 1);
    s_nfc_bind_uid[sizeof(s_nfc_bind_uid) - 1] = '\0';
    s_nfc_bind_has_ndef = (ndef != NULL);
    if (s_nfc_bind_has_ndef) {
        memcpy(&s_nfc_bind_ndef, ndef, sizeof(ndef_record_t));
    } else {
        memset(&s_nfc_bind_ndef, 0, sizeof(ndef_record_t));
    }
    lv_async_call((void (*)(void *))ui_nfc_page_open_bind_result, NULL);
}

/* 等待刷卡界面 - 已废弃, 捕获在 open_bind 中直接启动 */

static void ui_nfc_bind_back_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    nfc_action_stop_capture();
    ui_nfc_page_close_bind();
}

/* page_enable_swipe_back 需要的 void(void) 回调 */
static void ui_nfc_bind_back_void(void)
{
    nfc_action_stop_capture();
    ui_nfc_page_close_bind();
}

/* 解析下拉的图片名; idx=0 "(不换图)" → ""; 否则取所选字符串 */
static void ddl_pick_image(lv_obj_t *ddl, char *out, size_t out_size)
{
    out[0] = '\0';
    if (!ddl) return;
    uint16_t sel = lv_dropdown_get_selected(ddl);
    char tmp[128];
    lv_dropdown_get_selected_str(ddl, tmp, sizeof(tmp));
    if (tmp[0] && strcmp(tmp, "(不换图)") != 0) {
        strncpy(out, tmp, out_size - 1);
        out[out_size - 1] = '\0';
        (void)sel;
    }
}

/* N3: 写当前壁纸为 NDEF Text IMG=xxx.jpg — 卡必须仍然在场才写。
 * 放在后台 worker 里执行: nfc_action_write_ndef_text 会阻塞等待 4 页/页 10ms */
typedef struct {
    char text[120];
    bool is_uri;
} nfc_write_req_t;

/* P1-06: 本函数运行在 pages_wrk 工作线程, 不能直接调用 ui_toast(全程无 LVGL 锁),
 * 必须经 ui_toast_async 转回 LVGL 线程。文案与时机保持不变。 */
static void nfc_write_worker(void *arg)
{
    nfc_write_req_t *req = (nfc_write_req_t *)arg;
    esp_err_t r;
    if (req->is_uri) {
        r = nfc_action_write_ndef_uri(req->text);
    } else {
        r = nfc_action_write_ndef_text(req->text);
    }
    if (r == ESP_OK) {
        ui_toast_async("写入卡成功(移开生效)");
    } else if (r == ESP_ERR_INVALID_STATE) {
        ui_toast_async("请将卡留在感应区再试");
    } else {
        ui_toast_async("写入卡失败");
    }
    free(req);
}

static void ui_nfc_bind_ndef_write_wp_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    char cur[FAT_IMG_NAME_LEN];   /* 当前壁纸名快照(P2-29: 不裸读 img_filename) */
    if (nvs_img_filename_copy(cur, sizeof(cur)) == 0) { ui_toast("尚未设置壁纸"); return; }
    nfc_write_req_t *req = (nfc_write_req_t *)calloc(1, sizeof(*req));
    if (!req) return;
    snprintf(req->text, sizeof(req->text), "IMG=%s", cur);
    req->is_uri = false;
    if (!pages_worker_submit(nfc_write_worker, req)) { free(req); ui_toast("任务池忙, 稍后再试"); }
}

static void ui_nfc_bind_ndef_write_url_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    if (!s_nfc_bind_ndef_write_url_ta) return;
    const char *url = lv_textarea_get_text(s_nfc_bind_ndef_write_url_ta);
    if (!url || url[0] == '\0') { ui_toast("请先输入 URL"); return; }
    nfc_write_req_t *req = (nfc_write_req_t *)calloc(1, sizeof(*req));
    if (!req) return;
    strncpy(req->text, url, sizeof(req->text) - 1);
    req->is_uri = true;
    if (!pages_worker_submit(nfc_write_worker, req)) { free(req); ui_toast("任务池忙, 稍后再试"); }
}

static void ui_nfc_bind_save_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    if (s_nfc_bind_uid[0] == '\0') return;

    /* 读取 UI 选项 */
    char image[48] = {0};
    ddl_pick_image(s_nfc_bind_img_ddl, image, sizeof(image));

    const char *screen = "NONE";
    if (s_nfc_bind_scr_ddl) {
        uint32_t sel = lv_dropdown_get_selected(s_nfc_bind_scr_ddl);
        if (sel == 0) screen = "HOME";
        else if (sel == 1) screen = "GALLERY";
        else screen = "NONE";
    }

    bool sound = s_nfc_bind_snd_sw ? lv_obj_has_state(s_nfc_bind_snd_sw, LV_STATE_CHECKED) : true;
    bool video = s_nfc_bind_vid_sw ? lv_obj_has_state(s_nfc_bind_vid_sw, LV_STATE_CHECKED) : false;

    /* N2 扩展字段 */
    char audio[48] = {0};
    if (s_nfc_bind_audio_ta) {
        const char *t = lv_textarea_get_text(s_nfc_bind_audio_ta);
        if (t) strncpy(audio, t, sizeof(audio) - 1);
    }
    int bright = -1;
    if (s_nfc_bind_bright_slider) {
        int v = lv_slider_get_value(s_nfc_bind_bright_slider);
        if (v > 0) bright = v;   /* 0 = 最低亮度仍然有效, 这里约定滑块 0 表示"不设置"; 需要最低亮度就用 1 */
    }
    int stay = -1;
    if (s_nfc_bind_stay_ta) {
        const char *t = lv_textarea_get_text(s_nfc_bind_stay_ta);
        if (t && t[0]) stay = atoi(t);
        if (stay <= 0) stay = -1;
    }
    char jump_img[48] = {0};
    ddl_pick_image(s_nfc_bind_jump_ddl, jump_img, sizeof(jump_img));

    esp_err_t ret = nfc_action_add_rule_ext(RULE_NORMAL_N3,
                                            s_nfc_bind_uid, NULL, 0,
                                            image[0] ? image : NULL,
                                            NULL,
                                            audio[0] ? audio : NULL,
                                            jump_img[0] ? jump_img : NULL,
                                            NULL, bright, stay, -1, -1, NULL,
                                            sound, screen, video, NULL);
    if (ret == ESP_OK) {
        ui_toast("已保存规则");
    } else {
        ui_toast("保存失败");
    }
    nfc_action_stop_capture();
    ui_nfc_page_close_bind();
}

bool ui_nfc_page_is_open_bind(void)
{
    return s_nfc_bind_overlay != NULL;
}

/* 刷卡成功后更新 UI 显示选项 */
void ui_nfc_page_open_bind_result(void)
{
    if (!s_nfc_bind_overlay || s_nfc_bind_uid[0] == '\0') return;

    if (s_nfc_bind_label) {
        char msg[64];
        snprintf(msg, sizeof(msg), "已捕获卡片:\n%s", s_nfc_bind_uid);
        lv_label_set_text(s_nfc_bind_label, msg);
    }

    /* N3: NDEF 区显示 */
    if (s_nfc_bind_ndef_label) {
        char txt[180];
        if (!s_nfc_bind_has_ndef) {
            snprintf(txt, sizeof(txt), "NDEF 内容: (无 NDEF)");
        } else if (s_nfc_bind_ndef.type == NDEF_TEXT) {
            snprintf(txt, sizeof(txt), "NDEF TEXT:\n%.140s", s_nfc_bind_ndef.text);
        } else if (s_nfc_bind_ndef.type == NDEF_URI) {
            snprintf(txt, sizeof(txt), "NDEF URI:\n%.140s", s_nfc_bind_ndef.text);
        } else {
            snprintf(txt, sizeof(txt), "NDEF: 未知类型 0x%02X", s_nfc_bind_ndef.type);
        }
        lv_label_set_text(s_nfc_bind_ndef_label, txt);
    }

    /* 显示选项控件 */
    if (s_nfc_bind_img_ddl) lv_obj_clear_flag(s_nfc_bind_img_ddl, LV_OBJ_FLAG_HIDDEN);
    if (s_nfc_bind_scr_ddl) lv_obj_clear_flag(s_nfc_bind_scr_ddl, LV_OBJ_FLAG_HIDDEN);
    if (s_nfc_bind_snd_sw)  lv_obj_clear_flag(s_nfc_bind_snd_sw, LV_OBJ_FLAG_HIDDEN);
    if (s_nfc_bind_vid_sw)  lv_obj_clear_flag(s_nfc_bind_vid_sw, LV_OBJ_FLAG_HIDDEN);
    if (s_nfc_bind_save_btn) lv_obj_clear_flag(s_nfc_bind_save_btn, LV_OBJ_FLAG_HIDDEN);
    if (s_nfc_bind_ndef_label) lv_obj_clear_flag(s_nfc_bind_ndef_label, LV_OBJ_FLAG_HIDDEN);
    if (s_nfc_bind_ndef_write_wp_btn) lv_obj_clear_flag(s_nfc_bind_ndef_write_wp_btn, LV_OBJ_FLAG_HIDDEN);
    if (s_nfc_bind_ndef_write_url_ta) lv_obj_clear_flag(s_nfc_bind_ndef_write_url_ta, LV_OBJ_FLAG_HIDDEN);
    if (s_nfc_bind_ndef_write_url_btn) lv_obj_clear_flag(s_nfc_bind_ndef_write_url_btn, LV_OBJ_FLAG_HIDDEN);
    if (s_nfc_bind_audio_ta) lv_obj_clear_flag(s_nfc_bind_audio_ta, LV_OBJ_FLAG_HIDDEN);
    if (s_nfc_bind_bright_slider) lv_obj_clear_flag(s_nfc_bind_bright_slider, LV_OBJ_FLAG_HIDDEN);
    if (s_nfc_bind_bright_val) lv_obj_clear_flag(s_nfc_bind_bright_val, LV_OBJ_FLAG_HIDDEN);
    if (s_nfc_bind_stay_ta) lv_obj_clear_flag(s_nfc_bind_stay_ta, LV_OBJ_FLAG_HIDDEN);
    if (s_nfc_bind_jump_ddl) lv_obj_clear_flag(s_nfc_bind_jump_ddl, LV_OBJ_FLAG_HIDDEN);
}

static void ui_nfc_bind_bright_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    if (!s_nfc_bind_bright_slider || !s_nfc_bind_bright_val) return;
    int v = lv_slider_get_value(s_nfc_bind_bright_slider);
    if (v == 0) lv_label_set_text(s_nfc_bind_bright_val, "不设置");
    else        lv_label_set_text_fmt(s_nfc_bind_bright_val, "%d%%", v);
}

void ui_nfc_page_open_bind(void)
{
    if (s_nfc_bind_overlay) return;
    if (s_nfc_overlay) ui_nfc_page_close();  /* 关闭 NFC 设置页 */
    ui_status_bar_set_visible(false);
    s_nfc_bind_uid[0] = '\0';
    s_nfc_bind_has_ndef = false;
    memset(&s_nfc_bind_ndef, 0, sizeof(s_nfc_bind_ndef));

    s_nfc_bind_overlay = lv_obj_create(guider_ui.image);
    lv_obj_set_size(s_nfc_bind_overlay, LCD_WID, LCD_HIGH);
    lv_obj_align(s_nfc_bind_overlay, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(s_nfc_bind_overlay, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_nfc_bind_overlay, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_nfc_bind_overlay, LCD_WID / 2, 0);
    lv_obj_set_style_clip_corner(s_nfc_bind_overlay, true, 0);
    lv_obj_set_style_border_width(s_nfc_bind_overlay, 0, 0);
    lv_obj_set_style_pad_all(s_nfc_bind_overlay, 0, 0);
    /* 绑定表单字段较多(NDEF/图片/跳转/音频/亮度/停留/跳图), 总高超过 360,
     * 必须允许上下滚动才能看到全部选项与保存按钮 */
    lv_obj_set_scrollbar_mode(s_nfc_bind_overlay, LV_SCROLLBAR_MODE_AUTO);

    /* 顶栏 */
    lv_obj_t *header = lv_obj_create(s_nfc_bind_overlay);
    lv_obj_set_size(header, 260, 40);
    lv_obj_align(header, LV_ALIGN_TOP_MID, 0, 34);
    lv_obj_set_style_bg_opa(header, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(header, 0, 0);
    lv_obj_set_style_pad_all(header, 0, 0);

    lv_obj_t *back = lv_btn_create(header);
    lv_obj_set_size(back, 40, 40);
    lv_obj_align(back, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, 0);
    lv_obj_add_event_cb(back, ui_nfc_bind_back_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *bl = lv_label_create(back);
    lv_label_set_text(bl, LV_SYMBOL_LEFT);
    lv_obj_center(bl);

    lv_obj_t *title = lv_label_create(header);
    lv_label_set_text(title, "绑定卡片");
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), 0);
    lv_obj_align(title, LV_ALIGN_CENTER, 0, 0);
    fonts_apply_cn(title);

    /* 提示文本 */
    s_nfc_bind_label = lv_label_create(s_nfc_bind_overlay);
    lv_label_set_text(s_nfc_bind_label, "请将卡片靠近\nNFC 感应区...\n\n(点返回取消)");
    lv_obj_set_style_text_color(s_nfc_bind_label, lv_color_hex(0xE0E0E0), 0);
    lv_obj_set_style_text_align(s_nfc_bind_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_nfc_bind_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_nfc_bind_label, 260);
    lv_obj_align(s_nfc_bind_label, LV_ALIGN_TOP_MID, 0, 80);
    fonts_apply_cn(s_nfc_bind_label);

    /* ============ N3 NDEF 区 (捕获后显示) ============ */
    s_nfc_bind_ndef_label = lv_label_create(s_nfc_bind_overlay);
    lv_label_set_text(s_nfc_bind_ndef_label, "");
    lv_obj_set_style_text_color(s_nfc_bind_ndef_label, lv_color_hex(0xA0E0FF), 0);
    lv_obj_set_style_text_align(s_nfc_bind_ndef_label, LV_TEXT_ALIGN_LEFT, 0);
    lv_label_set_long_mode(s_nfc_bind_ndef_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_nfc_bind_ndef_label, 270);
    lv_obj_align(s_nfc_bind_ndef_label, LV_ALIGN_TOP_MID, 0, 140);
    fonts_apply_cn(s_nfc_bind_ndef_label);
    lv_obj_add_flag(s_nfc_bind_ndef_label, LV_OBJ_FLAG_HIDDEN);

    /* 写当前壁纸 NDEF 按钮 (写入 IMG=xxx.jpg) */
    s_nfc_bind_ndef_write_wp_btn = lv_btn_create(s_nfc_bind_overlay);
    lv_obj_set_size(s_nfc_bind_ndef_write_wp_btn, 132, 30);
    lv_obj_align(s_nfc_bind_ndef_write_wp_btn, LV_ALIGN_TOP_MID, -68, 205);
    lv_obj_set_style_radius(s_nfc_bind_ndef_write_wp_btn, 15, 0);
    lv_obj_add_event_cb(s_nfc_bind_ndef_write_wp_btn, ui_nfc_bind_ndef_write_wp_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *ww = lv_label_create(s_nfc_bind_ndef_write_wp_btn);
    lv_label_set_text(ww, LV_SYMBOL_SAVE " 写壁纸");
    lv_obj_center(ww);
    fonts_apply_cn(ww);
    lv_obj_add_flag(s_nfc_bind_ndef_write_wp_btn, LV_OBJ_FLAG_HIDDEN);

    /* URL 输入框 + 写 URL 按钮 */
    s_nfc_bind_ndef_write_url_ta = lv_textarea_create(s_nfc_bind_overlay);
    lv_obj_set_size(s_nfc_bind_ndef_write_url_ta, 150, 30);
    lv_obj_align(s_nfc_bind_ndef_write_url_ta, LV_ALIGN_TOP_MID, -52, 240);
    lv_textarea_set_placeholder_text(s_nfc_bind_ndef_write_url_ta, "https://...");
    lv_textarea_set_one_line(s_nfc_bind_ndef_write_url_ta, true);
    lv_textarea_set_max_length(s_nfc_bind_ndef_write_url_ta, 120);
    lv_obj_add_flag(s_nfc_bind_ndef_write_url_ta, LV_OBJ_FLAG_HIDDEN);

    s_nfc_bind_ndef_write_url_btn = lv_btn_create(s_nfc_bind_overlay);
    lv_obj_set_size(s_nfc_bind_ndef_write_url_btn, 80, 30);
    lv_obj_align(s_nfc_bind_ndef_write_url_btn, LV_ALIGN_TOP_MID, 95, 240);
    lv_obj_set_style_radius(s_nfc_bind_ndef_write_url_btn, 15, 0);
    lv_obj_add_event_cb(s_nfc_bind_ndef_write_url_btn, ui_nfc_bind_ndef_write_url_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *wu = lv_label_create(s_nfc_bind_ndef_write_url_btn);
    lv_label_set_text(wu, "写URL");
    lv_obj_center(wu);
    fonts_apply_cn(wu);
    lv_obj_add_flag(s_nfc_bind_ndef_write_url_btn, LV_OBJ_FLAG_HIDDEN);

    /* ============ 基础字段 (捕获后显示) ============ */
    /* 图片下拉(默认隐藏, 捕获后显示) */
    s_nfc_bind_img_ddl = lv_dropdown_create(s_nfc_bind_overlay);
    lv_obj_set_size(s_nfc_bind_img_ddl, 220, 30);
    lv_obj_align(s_nfc_bind_img_ddl, LV_ALIGN_TOP_MID, 0, 280);
    /* 填充图片列表 */
    {
        char names[20][FAT_IMG_NAME_LEN];
        uint8_t cnt = fat_get_all_img_names(names, 20);
        char opts[20 * (FAT_IMG_NAME_LEN + 1) + 16];
        char *p = opts;
        char *end = opts + sizeof(opts);
        p += snprintf(p, end - p, "(不换图)");
        for (uint8_t i = 0; i < cnt; i++) {
            p += snprintf(p, end - p, "\n%s", names[i]);
        }
        lv_dropdown_set_options(s_nfc_bind_img_ddl, opts);
        lv_dropdown_set_selected(s_nfc_bind_img_ddl, 0);
    }
    lv_obj_add_flag(s_nfc_bind_img_ddl, LV_OBJ_FLAG_HIDDEN);
    fonts_apply_cn(s_nfc_bind_img_ddl);

    /* 界面跳转下拉 */
    s_nfc_bind_scr_ddl = lv_dropdown_create(s_nfc_bind_overlay);
    lv_obj_set_size(s_nfc_bind_scr_ddl, 220, 30);
    lv_obj_align(s_nfc_bind_scr_ddl, LV_ALIGN_TOP_MID, 0, 315);
    lv_dropdown_set_options(s_nfc_bind_scr_ddl, "回主屏\n开相册\n不跳转");
    lv_dropdown_set_selected(s_nfc_bind_scr_ddl, 0);
    lv_obj_add_flag(s_nfc_bind_scr_ddl, LV_OBJ_FLAG_HIDDEN);
    fonts_apply_cn(s_nfc_bind_scr_ddl);

    /* 提示音开关 */
    s_nfc_bind_snd_sw = lv_switch_create(s_nfc_bind_overlay);
    lv_obj_set_size(s_nfc_bind_snd_sw, 44, 22);
    lv_obj_align(s_nfc_bind_snd_sw, LV_ALIGN_TOP_MID, 70, 352);
    lv_obj_add_state(s_nfc_bind_snd_sw, LV_STATE_CHECKED);
    lv_obj_add_flag(s_nfc_bind_snd_sw, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *snd_lbl = lv_label_create(s_nfc_bind_overlay);
    lv_label_set_text(snd_lbl, "提示音");
    lv_obj_set_style_text_color(snd_lbl, lv_color_hex(0xE0E0E0), 0);
    lv_obj_align(snd_lbl, LV_ALIGN_TOP_MID, -20, 355);
    fonts_apply_cn(snd_lbl);

    /* 视频开关 */
    s_nfc_bind_vid_sw = lv_switch_create(s_nfc_bind_overlay);
    lv_obj_set_size(s_nfc_bind_vid_sw, 44, 22);
    lv_obj_align(s_nfc_bind_vid_sw, LV_ALIGN_TOP_MID, 70, 380);
    lv_obj_add_flag(s_nfc_bind_vid_sw, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *vid_lbl = lv_label_create(s_nfc_bind_overlay);
    lv_label_set_text(vid_lbl, "播视频");
    lv_obj_set_style_text_color(vid_lbl, lv_color_hex(0xE0E0E0), 0);
    lv_obj_align(vid_lbl, LV_ALIGN_TOP_MID, -20, 383);
    fonts_apply_cn(vid_lbl);

    /* ============ N3 扩展字段 (捕获后显示) ============ */
    /* 音频文件名输入框 */
    s_nfc_bind_audio_ta = lv_textarea_create(s_nfc_bind_overlay);
    lv_obj_set_size(s_nfc_bind_audio_ta, 160, 30);
    lv_obj_align(s_nfc_bind_audio_ta, LV_ALIGN_TOP_MID, 30, 412);
    lv_textarea_set_placeholder_text(s_nfc_bind_audio_ta, "音频文件名(空=默认)");
    lv_textarea_set_one_line(s_nfc_bind_audio_ta, true);
    lv_obj_add_flag(s_nfc_bind_audio_ta, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *aud_lbl = lv_label_create(s_nfc_bind_overlay);
    lv_label_set_text(aud_lbl, "音频");
    lv_obj_set_style_text_color(aud_lbl, lv_color_hex(0xE0E0E0), 0);
    lv_obj_align(aud_lbl, LV_ALIGN_TOP_MID, -90, 417);
    fonts_apply_cn(aud_lbl);

    /* 亮度滑块 0-100 (0 表示不设置, 实际亮度 1-100 映射) */
    s_nfc_bind_bright_slider = lv_slider_create(s_nfc_bind_overlay);
    lv_obj_set_size(s_nfc_bind_bright_slider, 160, 10);
    lv_obj_align(s_nfc_bind_bright_slider, LV_ALIGN_TOP_MID, 30, 452);
    lv_slider_set_range(s_nfc_bind_bright_slider, 0, 100);
    lv_slider_set_value(s_nfc_bind_bright_slider, 0, LV_ANIM_OFF);
    lv_obj_add_event_cb(s_nfc_bind_bright_slider, ui_nfc_bind_bright_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_flag(s_nfc_bind_bright_slider, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *b_lbl = lv_label_create(s_nfc_bind_overlay);
    lv_label_set_text(b_lbl, "亮度");
    lv_obj_set_style_text_color(b_lbl, lv_color_hex(0xE0E0E0), 0);
    lv_obj_align(b_lbl, LV_ALIGN_TOP_MID, -90, 446);
    fonts_apply_cn(b_lbl);
    s_nfc_bind_bright_val = lv_label_create(s_nfc_bind_overlay);
    lv_label_set_text(s_nfc_bind_bright_val, "不设置");
    lv_obj_set_style_text_color(s_nfc_bind_bright_val, lv_color_hex(0xA0E0A0), 0);
    lv_obj_align(s_nfc_bind_bright_val, LV_ALIGN_TOP_MID, 30, 464);
    fonts_apply_cn(s_nfc_bind_bright_val);
    lv_obj_add_flag(s_nfc_bind_bright_val, LV_OBJ_FLAG_HIDDEN);

    /* 停留阈值 ms 输入框 (数字) */
    s_nfc_bind_stay_ta = lv_textarea_create(s_nfc_bind_overlay);
    lv_obj_set_size(s_nfc_bind_stay_ta, 100, 30);
    lv_obj_align(s_nfc_bind_stay_ta, LV_ALIGN_TOP_MID, 70, 488);
    lv_textarea_set_placeholder_text(s_nfc_bind_stay_ta, "ms(空=默认1500)");
    lv_textarea_set_one_line(s_nfc_bind_stay_ta, true);
    lv_textarea_set_max_length(s_nfc_bind_stay_ta, 6);
    lv_textarea_set_accepted_chars(s_nfc_bind_stay_ta, "0123456789");
    lv_obj_add_flag(s_nfc_bind_stay_ta, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *st_lbl = lv_label_create(s_nfc_bind_overlay);
    lv_label_set_text(st_lbl, "停留");
    lv_obj_set_style_text_color(st_lbl, lv_color_hex(0xE0E0E0), 0);
    lv_obj_align(st_lbl, LV_ALIGN_TOP_MID, -20, 493);
    fonts_apply_cn(st_lbl);

    /* JUMP_IMG 长贴图下拉 */
    s_nfc_bind_jump_ddl = lv_dropdown_create(s_nfc_bind_overlay);
    lv_obj_set_size(s_nfc_bind_jump_ddl, 160, 30);
    lv_obj_align(s_nfc_bind_jump_ddl, LV_ALIGN_TOP_MID, 30, 526);
    {
        char names[20][FAT_IMG_NAME_LEN];
        uint8_t cnt = fat_get_all_img_names(names, 20);
        char opts[20 * (FAT_IMG_NAME_LEN + 1) + 16];
        char *p = opts;
        char *end = opts + sizeof(opts);
        p += snprintf(p, end - p, "(长贴不跳图)");
        for (uint8_t i = 0; i < cnt; i++) {
            p += snprintf(p, end - p, "\n%s", names[i]);
        }
        lv_dropdown_set_options(s_nfc_bind_jump_ddl, opts);
        lv_dropdown_set_selected(s_nfc_bind_jump_ddl, 0);
    }
    lv_obj_add_flag(s_nfc_bind_jump_ddl, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *j_lbl = lv_label_create(s_nfc_bind_overlay);
    lv_label_set_text(j_lbl, "跳图");
    lv_obj_set_style_text_color(j_lbl, lv_color_hex(0xE0E0E0), 0);
    lv_obj_align(j_lbl, LV_ALIGN_TOP_MID, -90, 531);
    fonts_apply_cn(j_lbl);
    fonts_apply_cn(s_nfc_bind_jump_ddl);

    /* 保存按钮(默认隐藏) */
    s_nfc_bind_save_btn = lv_btn_create(s_nfc_bind_overlay);
    lv_obj_set_size(s_nfc_bind_save_btn, 140, 40);
    lv_obj_align(s_nfc_bind_save_btn, LV_ALIGN_BOTTOM_MID, 0, -30);
    lv_obj_set_style_radius(s_nfc_bind_save_btn, 20, 0);
    lv_obj_add_event_cb(s_nfc_bind_save_btn, ui_nfc_bind_save_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(s_nfc_bind_save_btn, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *sv = lv_label_create(s_nfc_bind_save_btn);
    lv_label_set_text(sv, LV_SYMBOL_SAVE " 保存规则");
    lv_obj_center(sv);
    fonts_apply_cn(sv);

    /* 启动捕获(扩展版, 含 NDEF 回传) */
    nfc_action_start_capture_ext(ui_nfc_capture_cb_ext);
    page_enable_swipe_back(s_nfc_bind_overlay, ui_nfc_bind_back_void);
}

void ui_nfc_page_close_bind(void)
{
    ui_overlay_close_async(&s_nfc_bind_overlay);
    s_nfc_bind_label = NULL;
    s_nfc_bind_img_ddl = NULL;
    s_nfc_bind_scr_ddl = NULL;
    s_nfc_bind_snd_sw = NULL;
    s_nfc_bind_vid_sw = NULL;
    s_nfc_bind_save_btn = NULL;
    s_nfc_bind_ndef_label = NULL;
    s_nfc_bind_ndef_write_wp_btn = NULL;
    s_nfc_bind_ndef_write_url_ta = NULL;
    s_nfc_bind_ndef_write_url_btn = NULL;
    s_nfc_bind_audio_ta = NULL;
    s_nfc_bind_bright_slider = NULL;
    s_nfc_bind_bright_val = NULL;
    s_nfc_bind_stay_ta = NULL;
    s_nfc_bind_jump_ddl = NULL;
    s_nfc_bind_uid[0] = '\0';
    s_nfc_bind_has_ndef = false;
    ui_status_bar_set_visible(true);
}

/* ---------- 语音对话状态浮层(聆听 / 思考 / 播报 + 字幕) ---------- */
static lv_obj_t *s_voice_overlay = NULL;
static lv_obj_t *s_voice_card = NULL;
static lv_obj_t *s_voice_dot = NULL;
static lv_obj_t *s_voice_status = NULL;
static lv_obj_t *s_voice_sub = NULL;
static bool s_voice_user_closed = false;

static void ui_voice_hide_internal(void)
{
    ui_overlay_close_async(&s_voice_overlay);
    s_voice_card = NULL;
    s_voice_dot = NULL;
    s_voice_status = NULL;
    s_voice_sub = NULL;
}

void ui_voice_hide(void)
{
    ui_voice_hide_internal();
}

static void ui_voice_close_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    s_voice_user_closed = true;
    ui_voice_hide_internal();
}

void ui_voice_show(void)
{
    if (s_voice_overlay) return;
    s_voice_overlay = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_voice_overlay, LCD_WID, LCD_HIGH);
    lv_obj_align(s_voice_overlay, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(s_voice_overlay, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_voice_overlay, LV_OPA_50, 0);
    lv_obj_set_style_radius(s_voice_overlay, LCD_WID / 2, 0);
    lv_obj_set_style_clip_corner(s_voice_overlay, true, 0);
    lv_obj_set_style_border_width(s_voice_overlay, 0, 0);
    lv_obj_set_style_pad_all(s_voice_overlay, 0, 0);

    s_voice_card = lv_obj_create(s_voice_overlay);
    lv_obj_set_size(s_voice_card, 300, 210);
    lv_obj_align(s_voice_card, LV_ALIGN_CENTER, 0, -10);
    lv_obj_set_style_bg_color(s_voice_card, lv_color_hex(0x1a1a22), 0);
    lv_obj_set_style_bg_opa(s_voice_card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_voice_card, 18, 0);
    lv_obj_set_style_border_width(s_voice_card, 0, 0);
    lv_obj_set_style_pad_all(s_voice_card, 14, 0);
    lv_obj_set_flex_flow(s_voice_card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_voice_card, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    s_voice_dot = lv_obj_create(s_voice_card);
    lv_obj_set_size(s_voice_dot, 56, 56);
    lv_obj_set_style_radius(s_voice_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_voice_dot, lv_color_hex(0x888888), 0);
    lv_obj_set_style_bg_opa(s_voice_dot, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_voice_dot, 0, 0);

    s_voice_status = lv_label_create(s_voice_card);
    lv_label_set_text(s_voice_status, "待机");
    lv_obj_set_style_text_color(s_voice_status, lv_color_hex(0xFFFFFF), 0);
    fonts_apply_cn(s_voice_status);

    s_voice_sub = lv_label_create(s_voice_card);
    lv_label_set_long_mode(s_voice_sub, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_voice_sub, 260);
    lv_label_set_text(s_voice_sub, "");
    lv_obj_set_style_text_color(s_voice_sub, lv_color_hex(0xBBBBBB), 0);
    fonts_apply_cn(s_voice_sub);

    /* 手动关闭按钮(✕): 作为 overlay 子对象悬浮在卡片右上角, 避免被卡片 flex 布局推到底部 */
    lv_obj_t *cl = lv_btn_create(s_voice_overlay);
    lv_obj_set_size(cl, 28, 28);
    lv_obj_align(cl, LV_ALIGN_CENTER, 130, -100);
    lv_obj_set_style_radius(cl, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(cl, lv_color_hex(0x333333), 0);
    lv_obj_set_style_bg_opa(cl, LV_OPA_COVER, 0);
    lv_obj_set_style_shadow_width(cl, 0, 0);
    lv_obj_set_style_border_width(cl, 0, 0);
    lv_obj_t *cls = lv_label_create(cl);
    lv_label_set_text(cls, LV_SYMBOL_CLOSE);
    lv_obj_center(cls);
    lv_obj_set_style_text_color(cls, lv_color_hex(0xFFFFFF), 0);
    lv_obj_add_event_cb(cl, ui_voice_close_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_move_foreground(cl);
}

/* 注意: 本函数会被 voice_playback_task / PTT 任务等**非 LVGL 线程**调用
 * (经 voice_capture_set_state_cb 注册)。LVGL 对象操作必须与 LVGL 主线程互斥,
 * 否则会与刷新循环竞争 —— 实测后果: 播放任务在第一次 ui_voice_show() 后卡死,
 * 下行 TTS 只播得出第 1 段, 后续 73 段因播放队列满被丢弃。
 * 拿不到锁就直接跳过 UI 更新: 音频链路绝不能被 UI 拖住。 */
void ui_voice_set_state(int state, const char *text)
{
    if (!lvgl_port_lock(0)) {
        return;   /* 锁被占用: 放弃本次 UI 更新, 不阻塞音频 */
    }
    if (state <= 0) {
        s_voice_user_closed = false;
        ui_voice_hide_internal();
        lvgl_port_unlock();
        return;
    }
    if (s_voice_user_closed) {   /* 用户已手动关闭, 忽略后续状态回调 */
        lvgl_port_unlock();
        return;
    }
    if (!s_voice_overlay) ui_voice_show();

    const char *status_text = "待机";
    lv_color_t dot_color = lv_color_hex(0x888888);
    switch (state) {
        case 1: status_text = "聆听中…"; dot_color = lv_color_hex(0x40A0FF); break;
        case 2: status_text = "思考中…"; dot_color = lv_color_hex(0xE0C040); break;
        case 3: status_text = "播报中…"; dot_color = lv_color_hex(0x40E040); break;
        default: status_text = "待机"; break;
    }
    if (s_voice_status) lv_label_set_text(s_voice_status, status_text);
    if (s_voice_dot) lv_obj_set_style_bg_color(s_voice_dot, dot_color, 0);
    if (s_voice_sub && text) lv_label_set_text(s_voice_sub, text);
    lvgl_port_unlock();
}

/* ---------- 首页沉浸 UI + 手势(上/下滑切壁纸, 左滑功能列表) ---------- */
static bool s_home_ui_visible = true;

static void set_obj_visible(lv_obj_t *obj, bool visible)
{
    if (obj == NULL) return;
    if (visible) lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
    else         lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
}

void ui_home_ui_set_visible(bool visible)
{
    s_home_ui_visible = visible;

    set_obj_visible(guider_ui.image_time, visible);
    set_obj_visible(guider_ui.image_data, visible);
    ui_status_bar_set_visible(visible);

    if (visible) {
        if (guider_ui.image_time) lv_obj_move_foreground(guider_ui.image_time);
        if (guider_ui.image_data) lv_obj_move_foreground(guider_ui.image_data);
    }
}

bool ui_home_ui_is_visible(void)
{
    return s_home_ui_visible;
}

void ui_home_ui_toggle_visible(void)
{
    ui_home_ui_set_visible(!s_home_ui_visible);
}

/* 语音对话入口(功能列表项用): 需已连接手机, 触发固件 PTT 聆听 */
static void ui_home_mic_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    if (!ble_is_connected()) {
        ui_toast("未连接手机，无法语音对话");
        return;
    }
    ui_voice_show();
    ui_voice_set_state(VC_STATE_LISTENING, NULL);
    if (voice_capture_trigger_ptt() != ESP_OK) {
        /* P2-31: 上一轮 PTT 仍在进行, 本次被门闩拒绝 —— 收起浮层,
         * 避免显示一个没有实际录音的“聆听中”状态 */
        ui_voice_hide();
    }
}

/* ---------- 首页手势: 上/下滑切换壁纸, 左滑进入功能列表 ---------- */
#define HOME_WP_MAX 16
static char s_home_wp_names[HOME_WP_MAX][FAT_IMG_NAME_LEN];
static int  s_home_wp_count = 0;
static char s_home_wp_current[FAT_IMG_NAME_LEN];  /* 本次会话最后设置的壁纸(连滑定位用) */

/* 切壁纸的 SD 枚举/NVS 写放在 worker 线程执行, LVGL 线程只受理手势。原因:
 * 1. LVGL 任务栈 10KB, FATFS+SDSPI 调用链很深, 在里面枚举 SD 有栈溢出重启风险;
 * 2. 卡接触不良时一次读失败要等数百 ms 超时, 会把 LVGL 线程整段冻住 → 界面卡顿。
 * toast 经 ui_toast_async 转回 LVGL 线程(ui_toast 直接操作对象, 非线程安全)。 */
typedef struct { int dir; } home_wp_job_t;

static void home_wp_job_exec(void *arg)
{
    home_wp_job_t *j = arg;
    int dir = j->dir;
    free(j);

    if (gif_wallpaper_is_active()) {
        /* GIF 帧解码跑在 LVGL 线程里会长期持有 LVGL 锁, gif_wallpaper_stop
         * 单次尝试(300ms 超时)经常拿不到锁而"放弃拆除" —— 此前不重试,
         * GIF 覆盖层一直盖在新壁纸上面, 表现为"滑到 GIF 后上下切不动"。
         * 帧与帧之间有空隙, 循环重试直到确认拆除; 仍失败则提示用户再滑一次。 */
        int tries = 0;
        while (gif_wallpaper_is_active() && tries < 10) {
            gif_wallpaper_stop();
            if (gif_wallpaper_is_active()) vTaskDelay(pdMS_TO_TICKS(80));
            tries++;
        }
        if (gif_wallpaper_is_active()) {
            ui_toast_async("GIF 壁纸停止中, 请再滑一次");
            return;   /* 不在 GIF 底下切换, 避免切了也看不见 */
        }
    }

    s_home_wp_count = 0;
    fatfs_lock();
    DIR *d = opendir(IMG_BASE_PATH);
    if (d != NULL) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL && s_home_wp_count < HOME_WP_MAX) {
            const char *dot = strrchr(ent->d_name, '.');
            /* 壁纸走 JPEG 解码链路, 只收 .jpg/.jpeg(.png/.gif DecodeImg 解不了) */
            if (dot == NULL || (strcasecmp(dot, ".jpg") != 0 && strcasecmp(dot, ".jpeg") != 0)) {
                continue;
            }
            strlcpy(s_home_wp_names[s_home_wp_count], ent->d_name, FAT_IMG_NAME_LEN);
            s_home_wp_count++;
        }
        closedir(d);
    }
    fatfs_unlock();

    const char *toast = NULL;
    if (s_home_wp_count == 0) {
        toast = "SD 卡上没有 JPG 壁纸";
    } else {
        /* 定位当前壁纸: 优先用本次会话最后设置的(连滑时 NVS 异步解码尚未刷新
         * img_filename), 否则用 NVS 记录的文件名; 都找不到就从第 0 张开始 */
        char nvs_cur[FAT_IMG_NAME_LEN];
        nvs_img_filename_copy(nvs_cur, sizeof(nvs_cur));
        const char *cur_name = (s_home_wp_current[0] != '\0') ? s_home_wp_current : nvs_cur;
        int cur = 0;
        for (int i = 0; i < s_home_wp_count; i++) {
            if (cur_name[0] != '\0' && strcasecmp(s_home_wp_names[i], cur_name) == 0) {
                cur = i;
                break;
            }
        }
        int next = (cur + dir + s_home_wp_count) % s_home_wp_count;
        char *name = s_home_wp_names[next];

        nvs_change_img(name);
        strncpy(s_home_wp_current, name, sizeof(s_home_wp_current) - 1);
        s_home_wp_current[sizeof(s_home_wp_current) - 1] = '\0';
        app_img_change();
        toast = name;
    }
    if (toast) {
        ui_toast_async(toast);
    }
}

static void home_wallpaper_switch(int dir)
{
    home_wp_job_t *j = malloc(sizeof(*j));
    if (j == NULL) return;
    j->dir = dir;
    if (!pages_worker_submit(home_wp_job_exec, j)) {
        free(j);
    }
}

/* LVGL 的手势事件只发给按下时命中的那个对象(不带冒泡),
 * 首页的壁纸图片/时间/日期是并列子对象, 每个都要挂, 漏挂哪片哪片滑了没反应 */
static void funclist_open_deferred(void);   /* 定义在功能列表页区段 */
static void home_gesture_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_GESTURE) return;
    lv_dir_t dir = lv_indev_get_gesture_dir(lv_indev_active());
    switch (dir) {
    case LV_DIR_TOP:     home_wallpaper_switch(+1); break;  /* 上滑 → 下一张 */
    case LV_DIR_BOTTOM:  home_wallpaper_switch(-1); break;  /* 下滑 → 上一张 */
    case LV_DIR_LEFT:    funclist_open_deferred();  break;  /* 左滑 → 功能列表 */
    default:                                             break;
    }
}

void ui_home_gesture_init(void)
{
    lv_obj_t *targets[] = {guider_ui.image, guider_ui.image_img_1,
                           guider_ui.image_time, guider_ui.image_data};
    for (size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); i++) {
        if (targets[i] == NULL) continue;
        lv_obj_add_flag(targets[i], LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(targets[i], home_gesture_cb, LV_EVENT_GESTURE, NULL);
    }
}

/* ---------- 功能列表页(首页左滑进入, 右滑返回) ---------- */
static lv_obj_t *s_funclist_overlay = NULL;
static lv_timer_t *s_funclist_open_timer = NULL;   /* 延迟打开用手势消抖 */
static uint32_t s_funclist_open_ms = 0;            /* 列表打开时刻(误触防护窗) */

static void funclist_open_timer_cb(lv_timer_t *t)
{
    LV_UNUSED(t);
    s_funclist_open_timer = NULL;
    ui_funclist_open();
}

/* 手势事件在手指仍按着时就触发, 若立即建全屏列表会把"按下"状态留给新列表,
 * 松手瞬间正好点在首屏条目上(实测会误开"WiFi 配网")。延迟 250ms 等手指
 * 离开后再打开, 彻底避免误触。 */
static void funclist_open_deferred(void)
{
    if (s_funclist_overlay != NULL || s_funclist_open_timer != NULL) return;
    s_funclist_open_timer = lv_timer_create(funclist_open_timer_cb, 250, NULL);
    lv_timer_set_repeat_count(s_funclist_open_timer, 1);
}

void ui_funclist_close(void)
{
    if (s_funclist_open_timer != NULL) {
        lv_timer_del(s_funclist_open_timer);
        s_funclist_open_timer = NULL;
    }
    if (s_funclist_overlay == NULL) return;
    /* 关闭时输入设备可能正在滚动/按住列表对象(圆屏垂直滑动自然带弧度,
     * 滑到列表尽头后手势被判成左右 → 触发关闭): 统一封装内部会先释放 indev
     * 对对象的按压/滚动引用, 再异步删除, 否则删除后 indev 仍握悬垂指针 → 重启 */
    ui_overlay_close_async(&s_funclist_overlay);
    ui_status_bar_set_visible(true);
}

bool ui_funclist_is_open(void)
{
    return s_funclist_overlay != NULL;
}

/* 打开后的 800ms 内忽略所有条目点击: 无论误触路径是什么(手势残留按下/
 * 用户紧跟着的第二次滑动), 时间窗一挡就不会误开子页 */
static bool funclist_click_ok(void)
{
    return (uint32_t)(esp_log_timestamp() - s_funclist_open_ms) > 800;
}

/* 关闭按钮适配器: ui_funclist_close 是 void(void), 事件回调需要带 e 的签名 */
static void funclist_close_event_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    if (!funclist_click_ok()) return;
    ui_funclist_close();
}

/* 统一条目回调包装: 防护窗内直接吞掉点击, 再转发真正的入口回调 */
static void funclist_item_cb_wrapper(lv_event_t *e)
{
    if (!funclist_click_ok()) {
        ESP_LOGW("FUNCLIST", "打开后 400ms 内的点击已忽略(误触防护)");
        return;
    }
    lv_event_cb_t real = (lv_event_cb_t)lv_event_get_user_data(e);
    if (real) real(e);
}

/* 各功能入口(原首页相册/视频/MIC/设置四个快捷按钮全部收编至此, 并补齐其余功能) */
static void funclist_go_gallery(lv_event_t *e)  { LV_UNUSED(e); app_gallery_open(); }
static void funclist_go_video(lv_event_t *e)    { LV_UNUSED(e); ui_video_page_open(); }
static void funclist_go_wifi(lv_event_t *e)
{
    LV_UNUSED(e);
    ESP_LOGI("FUNCLIST", "条目点击: WiFi 配网");
    app_wifi_page_open();
}
static void funclist_go_ble(lv_event_t *e)      { LV_UNUSED(e); ui_ble_page_open(); }
static void funclist_go_nfc(lv_event_t *e)      { LV_UNUSED(e); ui_nfc_page_open(); }
static void funclist_go_nfcbind(lv_event_t *e)  { LV_UNUSED(e); ui_nfc_page_open_bind(); }
static void funclist_go_settings(lv_event_t *e) { LV_UNUSED(e); app_settings_page_open(); }
static void funclist_go_about(lv_event_t *e)    { LV_UNUSED(e); ui_about_page_open(); }
static void funclist_go_wizard(lv_event_t *e)   { LV_UNUSED(e); ui_setup_wizard_open(); }

static void funclist_go_gifstop(lv_event_t *e)
{
    LV_UNUSED(e);
    if (gif_wallpaper_is_active()) {
        gif_wallpaper_stop();
        ui_toast("已停止动态壁纸");
    } else {
        ui_toast("当前没有动态壁纸");
    }
}

/* 共享静态样式: 11 个条目如果逐对象 lv_obj_set_style_* 会各分配一份样式内存
 * (曾是压垮紧张内部 RAM 的主力之一), 共享后整页只占 4 份样式、对象零额外分配 */
static lv_style_t s_fl_btn_style;
static lv_style_t s_fl_btn_pressed;
static lv_style_t s_fl_icon_style;
static lv_style_t s_fl_label_style;
static bool s_fl_styles_ready = false;

static void funclist_styles_init(void)
{
    if (s_fl_styles_ready) return;
    lv_style_init(&s_fl_btn_style);
    lv_style_set_radius(&s_fl_btn_style, 12);
    lv_style_set_bg_color(&s_fl_btn_style, lv_color_hex(0x1A1A1A));
    lv_style_set_bg_opa(&s_fl_btn_style, LV_OPA_COVER);
    lv_style_set_shadow_width(&s_fl_btn_style, 0);
    lv_style_set_border_width(&s_fl_btn_style, 0);
    lv_style_init(&s_fl_btn_pressed);
    lv_style_set_bg_color(&s_fl_btn_pressed, lv_color_hex(0x2E2E2E));
    lv_style_init(&s_fl_icon_style);
    lv_style_set_text_color(&s_fl_icon_style, lv_color_hex(0x40A0FF));
    lv_style_init(&s_fl_label_style);
    lv_style_set_text_color(&s_fl_label_style, lv_color_hex(0xFFFFFF));
    s_fl_styles_ready = true;
}

static lv_obj_t *funclist_add_item(lv_obj_t *parent, const char *icon,
                                   const char *text, lv_event_cb_t cb)
{
    funclist_styles_init();

    lv_obj_t *btn = lv_btn_create(parent);
    lv_obj_set_size(btn, 292, 46);
    lv_obj_add_style(btn, &s_fl_btn_style, 0);
    lv_obj_add_style(btn, &s_fl_btn_pressed, LV_STATE_PRESSED);

    lv_obj_t *ic = lv_label_create(btn);
    lv_label_set_text(ic, icon);
    lv_obj_align(ic, LV_ALIGN_LEFT_MID, 14, 0);
    lv_obj_add_style(ic, &s_fl_icon_style, 0);

    lv_obj_t *lb = lv_label_create(btn);
    lv_label_set_text(lb, text);
    lv_obj_align(lb, LV_ALIGN_LEFT_MID, 60, 0);
    lv_obj_add_style(lb, &s_fl_label_style, 0);
    /* 只给中文文本标签用 CN 字体; 图标标签必须留 montserrat —— FontAwesome
     * 符号(0xEF00 段)不在中文字库里, 给图标换字体图标会变方块 */
    fonts_apply_cn(lb);

    /* 真正的入口回调经 user_data 转发, 外面统一套误触防护 */
    lv_obj_add_event_cb(btn, funclist_item_cb_wrapper, LV_EVENT_CLICKED, (void *)cb);
    return btn;
}

void ui_funclist_open(void)
{
    if (s_funclist_overlay != NULL) return;
    ESP_LOGI("FUNCLIST", "功能列表打开(延迟打开完成, 开启 400ms 误触防护窗)");
    s_funclist_open_ms = (uint32_t)esp_log_timestamp();
    ui_status_bar_set_visible(false);

    s_funclist_overlay = lv_obj_create(guider_ui.image);
    lv_obj_set_size(s_funclist_overlay, LCD_WID, LCD_HIGH);
    lv_obj_align(s_funclist_overlay, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(s_funclist_overlay, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_funclist_overlay, LV_OPA_COVER, 0);
    /* 不加全屏 radius+clip_corner: 底屏本就是黑色, 圆角裁切纯浪费(列表滚动
     * 每帧都要过遮罩, 是滚动卡顿的一大来源); 四角在圆屏上本来不可见 */
    lv_obj_set_style_border_width(s_funclist_overlay, 0, 0);
    lv_obj_set_style_pad_all(s_funclist_overlay, 0, 0);
    lv_obj_remove_flag(s_funclist_overlay, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(s_funclist_overlay);
    lv_label_set_text(title, "功能列表");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 44);
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), 0);
    fonts_apply_cn(title);

    /* 显式退出按钮(标题右侧): 滑动退出已移除, 关闭唯一入口 */
    lv_obj_t *close_btn = lv_btn_create(s_funclist_overlay);
    lv_obj_set_size(close_btn, 56, 34);
    /* 圆屏 y=53 处可视区右缘 x≈307: 按钮(56 宽)须整体落在圆内才好点 */
    lv_obj_align(close_btn, LV_ALIGN_TOP_RIGHT, -58, 36);
    lv_obj_add_style(close_btn, &s_fl_btn_style, 0);
    lv_obj_add_style(close_btn, &s_fl_btn_pressed, LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(close_btn, 0, 0);
    lv_obj_t *close_ic = lv_label_create(close_btn);
    lv_label_set_text(close_ic, LV_SYMBOL_CLOSE);
    lv_obj_center(close_ic);
    lv_obj_add_style(close_ic, &s_fl_icon_style, 0);
    lv_obj_add_event_cb(close_btn, funclist_close_event_cb, LV_EVENT_CLICKED, NULL);

    /* 可滚动列表(圆屏上下留安全边距); 从列表进入的子页叠在列表之上,
     * 关闭子页后回到列表继续选 */
    lv_obj_t *list = lv_obj_create(s_funclist_overlay);
    lv_obj_set_size(list, LCD_WID, LCD_HIGH - 84);
    lv_obj_align(list, LV_ALIGN_TOP_MID, 0, 74);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_pad_top(list, 0, 0);
    lv_obj_set_style_pad_bottom(list, 14, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(list, 8, 0);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    /* 只开垂直滚动: 双向二维滚动是"滚动卡顿"的来源(每帧二维弹性计算+重绘)。
     * 左右滑动改由手势层处理(左右滑均可退出列表) —— 可滚方向外的拖动会
     * 触发 LV_EVENT_GESTURE 而非条目点击, 同时解决"左右滑误触标签"。 */
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_AUTO);

    funclist_add_item(list, LV_SYMBOL_IMAGE,    "相册浏览",         funclist_go_gallery);
    funclist_add_item(list, LV_SYMBOL_PLAY,     "视频播放",         funclist_go_video);
    funclist_add_item(list, "MIC",              "语音对话(PTT)",    ui_home_mic_cb);
    funclist_add_item(list, LV_SYMBOL_WIFI,     "WiFi 配网",        funclist_go_wifi);
    funclist_add_item(list, "BT",               "蓝牙详情",         funclist_go_ble);
    funclist_add_item(list, "NFC",              "NFC 设置",         funclist_go_nfc);
    funclist_add_item(list, "NFC",              "NFC 卡片绑定",     funclist_go_nfcbind);
    funclist_add_item(list, LV_SYMBOL_SETTINGS, "设置",             funclist_go_settings);
    funclist_add_item(list, LV_SYMBOL_STOP,     "停止动态壁纸",     funclist_go_gifstop);
    funclist_add_item(list, LV_SYMBOL_LIST,     "关于/诊断",        funclist_go_about);
    funclist_add_item(list, LV_SYMBOL_OK,       "首次配置向导",     funclist_go_wizard);

    /* 退出只走显式关闭按钮: 滑动退出在圆屏上会与列表滚动/条目点击互相干扰
     * (滚动中删除对象还引发过 UAF 崩溃), 已按用户要求移除。 */
}

/* ---------- 首次配置向导(WiFi + 时间同步 + BLE 配对) ----------
 * 首次开机(NVS 无 setup_done 标志)时全屏引导用户完成基本配置。
 * 步骤: 0 欢迎 -> 1 WiFi -> 2 时间同步 -> 3 BLE配对(可选) -> 4 完成 */
#define WIZARD_NVS_NS   "config"
#define WIZARD_NVS_KEY  "setup_done"

static lv_obj_t *s_wizard_overlay = NULL;
static lv_obj_t *s_wizard_title   = NULL;
static lv_obj_t *s_wizard_body    = NULL;
static lv_obj_t *s_wizard_hint    = NULL;   /* 底部提示/状态 */
static lv_obj_t *s_wizard_btn1    = NULL;   /* 主按钮 */
static lv_obj_t *s_wizard_btn2    = NULL;   /* 次按钮(跳过/取消) */
static lv_timer_t *s_wizard_timer = NULL;
static int s_wizard_step = 0;

bool ui_setup_wizard_is_done(void)
{
    nvs_handle_t h;
    uint8_t v = 0;
    if (nvs_open(WIZARD_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u8(h, WIZARD_NVS_KEY, &v) == ESP_OK && v) {
            nvs_close(h);
            return true;
        }
        nvs_close(h);
    }
    return false;
}

static void ui_setup_wizard_mark_done(void)
{
    nvs_handle_t h;
    if (nvs_open(WIZARD_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, WIZARD_NVS_KEY, 1);
        nvs_commit(h);
        nvs_close(h);
    }
}

/* 清除配置完成标志(设置页"恢复出厂"可调用, 下次开机重新进向导) */
void ui_setup_wizard_reset(void)
{
    nvs_handle_t h;
    if (nvs_open(WIZARD_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, WIZARD_NVS_KEY);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void wizard_set_step(int step);

static void wizard_close(void)
{
    if (s_wizard_timer) { lv_timer_del(s_wizard_timer); s_wizard_timer = NULL; }
    /* P1-07 补充: 唯一调用点是"完成"按钮的 CLICKED 回调(wizard_btn1_cb case 4),
     * 原来在这里同步 lv_obj_del(s_wizard_overlay) 删除按钮自身的祖先容器。
     * 改为摘 NULL + 异步删除; s_wizard_overlay 是静态可摘句柄, 摘后
     * ui_setup_wizard_is_open() 立即返回 false, 重复关闭直接返回 false。 */
    ui_overlay_close_async(&s_wizard_overlay);
    s_wizard_title = s_wizard_body = s_wizard_hint = NULL;
    s_wizard_btn1 = s_wizard_btn2 = NULL;
    s_wizard_step = 0;
    ui_status_bar_set_visible(true);
}

/* 步骤2/3: 跳过(时间同步/BLE配对均可跳过) */
static void wizard_skip_btn_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    wizard_set_step(s_wizard_step + 1);
}

static void wizard_btn_label(lv_obj_t *btn, const char *txt)
{
    if (btn == NULL) return;
    lv_obj_t *l = lv_obj_get_child(btn, 0);
    if (l) lv_label_set_text(l, txt);
}

static void wizard_show_btn2(bool show)
{
    if (s_wizard_btn2) {
        if (show) lv_obj_remove_flag(s_wizard_btn2, LV_OBJ_FLAG_HIDDEN);
        else      lv_obj_add_flag(s_wizard_btn2, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_wizard_btn1) {
        /* 只有一个按钮时必须居中; 两个按钮并存时主按钮左移给"跳过"让位 */
        lv_obj_align(s_wizard_btn1, LV_ALIGN_BOTTOM_MID, show ? -34 : 0, -40);
    }
}

static void wizard_timer_cb(lv_timer_t *t)
{
    LV_UNUSED(t);
    switch (s_wizard_step) {
    case 1: /* WiFi: 等待连接成功后自动进入时间同步 */
        if (wifi_is_connected()) {
            wizard_set_step(2);
        } else {
            char buf[80];
            snprintf(buf, sizeof(buf), "WiFi: %s",
                     wifi_is_connected() ? wifi_get_connected_ssid() : "未连接");
            lv_label_set_text(s_wizard_hint, buf);
        }
        break;
    case 2: /* 时间同步: 等待 SNTP 完成后自动进入 BLE 配对 */
        if (time_sync_is_valid()) {
            wizard_set_step(3);
        } else if (wifi_is_connected()) {
            lv_label_set_text(s_wizard_hint, "正在同步时间...");
        } else {
            lv_label_set_text(s_wizard_hint, "WiFi 未连接, 跳过时间同步");
        }
        break;
    case 3: /* BLE 配对: 检测到连接则提示可完成 */
        if (ble_is_connected()) {
            lv_label_set_text(s_wizard_hint, "蓝牙已配对连接");
            wizard_btn_label(s_wizard_btn1, "完成");
            wizard_show_btn2(false);
        } else {
            lv_label_set_text(s_wizard_hint, "等待手机配对...");
        }
        break;
    default:
        break;
    }
}

static void wizard_set_step(int step)
{
    s_wizard_step = step;
    if (s_wizard_title == NULL) return;

    switch (step) {
    case 0: /* 欢迎 */
        lv_label_set_text(s_wizard_title, "欢迎使用");
        lv_label_set_text(s_wizard_body,
            "电子吧唧首次使用需完成简单配置:\n"
            "1. 连接 WiFi\n"
            "2. 同步时间\n"
            "3. 配对蓝牙(可选)");
        lv_label_set_text(s_wizard_hint, "");
        wizard_btn_label(s_wizard_btn1, "开始配置");
        wizard_show_btn2(false);
        break;
    case 1: /* WiFi */
        lv_label_set_text(s_wizard_title, "步骤 1/3  WiFi");
        lv_label_set_text(s_wizard_body,
            "请连接 WiFi 以同步时间和使用在线功能。\n"
            "点击下方按钮选择网络。");
        if (wifi_is_connected()) {
            char buf[80];
            snprintf(buf, sizeof(buf), "已连接: %s", wifi_get_connected_ssid());
            lv_label_set_text(s_wizard_hint, buf);
            wizard_btn_label(s_wizard_btn1, "下一步");
            wizard_show_btn2(false);
            s_wizard_step = 2;  /* 已连接直接进入时间同步 */
            wizard_set_step(2);
            return;
        } else {
            lv_label_set_text(s_wizard_hint, "WiFi: 未连接");
            wizard_btn_label(s_wizard_btn1, "选择WiFi");
            wizard_show_btn2(false);
        }
        break;
    case 2: /* 时间同步 */
        lv_label_set_text(s_wizard_title, "步骤 2/3  时间同步");
        lv_label_set_text(s_wizard_body,
            "连接 WiFi 后将自动通过 NTP 同步时间。\n"
            "同步完成后自动进入下一步。");
        if (time_sync_is_valid()) {
            lv_label_set_text(s_wizard_hint, "时间已同步");
            wizard_btn_label(s_wizard_btn1, "下一步");
            wizard_show_btn2(false);
            s_wizard_step = 3;
            wizard_set_step(3);
            return;
        } else if (!wifi_is_connected()) {
            lv_label_set_text(s_wizard_hint, "WiFi 未连接, 可跳过");
            wizard_btn_label(s_wizard_btn1, "跳过");
            wizard_show_btn2(false);
        } else {
            lv_label_set_text(s_wizard_hint, "正在同步时间...");
            wizard_btn_label(s_wizard_btn1, "跳过");
            wizard_show_btn2(false);
        }
        break;
    case 3: /* BLE 配对(可选) */
        lv_label_set_text(s_wizard_title, "步骤 3/3  蓝牙配对");
        lv_label_set_text(s_wizard_body,
            "通过手机 APP 搜索并配对本设备蓝牙,\n"
            "配对后可使用语音对话和图片推送。\n"
            "此步骤可选, 可随时跳过。");
        if (ble_is_connected()) {
            lv_label_set_text(s_wizard_hint, "蓝牙已配对连接");
            wizard_btn_label(s_wizard_btn1, "完成");
            wizard_show_btn2(false);
        } else {
            lv_label_set_text(s_wizard_hint, "等待手机配对...");
            wizard_btn_label(s_wizard_btn1, "完成");
            wizard_show_btn2(true);
        }
        break;
    case 4: /* 完成 */
        lv_label_set_text(s_wizard_title, "配置完成");
        lv_label_set_text(s_wizard_body,
            "配置已完成!\n"
            "现在可以开始使用电子吧唧了。\n"
            "后续可在设置中修改各项配置。");
        lv_label_set_text(s_wizard_hint, "");
        wizard_btn_label(s_wizard_btn1, "开始使用");
        wizard_show_btn2(false);
        break;
    default:
        break;
    }
}

/* btn1 的点击根据当前步骤分发 */
static void wizard_btn1_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    switch (s_wizard_step) {
    case 0:
        wizard_set_step(1);
        break;
    case 1:
        /* 已连接时 btn1="下一步", 否则="选择WiFi" */
        if (wifi_is_connected()) wizard_set_step(2);
        else app_wifi_page_open();
        break;
    case 2:
        /* btn1="跳过" 或 "下一步"(已同步) */
        wizard_set_step(3);
        break;
    case 3:
        /* btn1="完成" */
        wizard_set_step(4);
        break;
    case 4:
        ui_setup_wizard_mark_done();
        wizard_close();
        break;
    default:
        break;
    }
}

bool ui_setup_wizard_is_open(void)
{
    return s_wizard_overlay != NULL;
}

void ui_setup_wizard_open(void)
{
    if (s_wizard_overlay) return;
    ui_status_bar_set_visible(false);

    s_wizard_overlay = lv_obj_create(guider_ui.image);
    lv_obj_set_size(s_wizard_overlay, LCD_WID, LCD_HIGH);
    lv_obj_align(s_wizard_overlay, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(s_wizard_overlay, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_wizard_overlay, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_wizard_overlay, LCD_WID / 2, 0);
    lv_obj_set_style_clip_corner(s_wizard_overlay, true, 0);
    lv_obj_set_style_border_width(s_wizard_overlay, 0, 0);
    lv_obj_set_style_pad_all(s_wizard_overlay, 0, 0);
    lv_obj_remove_flag(s_wizard_overlay, LV_OBJ_FLAG_SCROLLABLE);

    /* 标题 */
    s_wizard_title = lv_label_create(s_wizard_overlay);
    lv_obj_set_width(s_wizard_title, 260);
    lv_label_set_long_mode(s_wizard_title, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(s_wizard_title, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_align(s_wizard_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_wizard_title, LV_ALIGN_TOP_MID, 0, 60);
    fonts_apply_cn(s_wizard_title);

    /* 正文 */
    s_wizard_body = lv_label_create(s_wizard_overlay);
    lv_obj_set_width(s_wizard_body, 280);
    lv_label_set_long_mode(s_wizard_body, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(s_wizard_body, lv_color_hex(0xD0D0D0), 0);
    lv_obj_set_style_text_align(s_wizard_body, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_wizard_body, LV_ALIGN_CENTER, 0, -20);
    fonts_apply_cn(s_wizard_body);

    /* 状态提示 */
    s_wizard_hint = lv_label_create(s_wizard_overlay);
    lv_obj_set_width(s_wizard_hint, 260);
    lv_label_set_long_mode(s_wizard_hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(s_wizard_hint, lv_color_hex(0x88CC88), 0);
    lv_obj_set_style_text_align(s_wizard_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_wizard_hint, LV_ALIGN_BOTTOM_MID, 0, -96);
    fonts_apply_cn(s_wizard_hint);

    /* 主按钮 */
    s_wizard_btn1 = lv_btn_create(s_wizard_overlay);
    lv_obj_set_size(s_wizard_btn1, 120, 38);
    lv_obj_align(s_wizard_btn1, LV_ALIGN_BOTTOM_MID, -34, -40);
    lv_obj_set_style_radius(s_wizard_btn1, 19, 0);
    lv_obj_add_event_cb(s_wizard_btn1, wizard_btn1_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *l1 = lv_label_create(s_wizard_btn1);
    lv_label_set_text(l1, "开始配置");
    lv_obj_center(l1);
    fonts_apply_cn(l1);

    /* 次按钮(跳过) */
    s_wizard_btn2 = lv_btn_create(s_wizard_overlay);
    lv_obj_set_size(s_wizard_btn2, 90, 38);
    lv_obj_align(s_wizard_btn2, LV_ALIGN_BOTTOM_MID, 80, -40);
    lv_obj_set_style_radius(s_wizard_btn2, 19, 0);
    lv_obj_set_style_bg_color(s_wizard_btn2, lv_color_hex(0x333333), 0);
    lv_obj_add_event_cb(s_wizard_btn2, wizard_skip_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *l2 = lv_label_create(s_wizard_btn2);
    lv_label_set_text(l2, "跳过");
    lv_obj_center(l2);
    fonts_apply_cn(l2);
    lv_obj_add_flag(s_wizard_btn2, LV_OBJ_FLAG_HIDDEN);

    wizard_set_step(0);
    s_wizard_timer = lv_timer_create(wizard_timer_cb, 1000, NULL);
}

/* 首次开机时调用: 若未配置过则弹出向导 */
void ui_setup_wizard_maybe_show(void)
{
    if (ui_setup_wizard_is_done()) return;
    ui_setup_wizard_open();
}

