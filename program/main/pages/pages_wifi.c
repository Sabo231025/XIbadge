/* WiFi config page (scan list / password keyboard / connect flow)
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

static lv_obj_t *wifi_screen;
static lv_obj_t *wifi_status_label;
static lv_obj_t *wifi_list;
static lv_obj_t *pwd_panel;
static lv_obj_t *pwd_title_label;
static lv_obj_t *pwd_ta;
static lv_obj_t *pwd_kb;
static wifi_ap_record_t *wifi_scan_records;
static uint16_t wifi_scan_count;
static bool wifi_page_ready;
static char wifi_selected_ssid[33];

static void wifi_page_set_status(const char *text);
static void wifi_page_hide_password_panel(void);
static void wifi_page_show_password_panel(const char *ssid);
static void wifi_page_refresh_list(void);
static void wifi_page_ui_event(wifi_ui_event_t event, void *data);
static void wifi_back_btn_cb(lv_event_t *e);
static void wifi_scan_btn_cb(lv_event_t *e);
static void wifi_clear_btn_cb(lv_event_t *e);
static void wifi_clear_yes_cb(lv_event_t *e);
static void wifi_ap_click_cb(lv_event_t *e);
static void wifi_connect_btn_cb(lv_event_t *e);
static void wifi_cancel_btn_cb(lv_event_t *e);
static void wifi_page_create(void);

#define WIFI_ROUND_SIZE   LCD_WID
#define WIFI_SAFE_W       248
#define WIFI_HEADER_H     40
#define WIFI_HEADER_Y     64   /* 圆屏顶部窄，下移使返回/扫描按钮落在可见圆内 */
#define WIFI_STATUS_Y     108  /* 放在顶栏下方, 避免与返回/标题/扫描按钮重叠 */
#define WIFI_LIST_Y       124
#define WIFI_LIST_H       188
#define WIFI_KB_H         108
#define WIFI_KB_BOTTOM    24

static void wifi_page_apply_round_screen(lv_obj_t *screen)
{
    lv_obj_set_size(screen, WIFI_ROUND_SIZE, WIFI_ROUND_SIZE);
    lv_obj_set_style_radius(screen, WIFI_ROUND_SIZE / 2, 0);
    lv_obj_set_style_clip_corner(screen, true, 0);
    lv_obj_set_style_border_width(screen, 0, 0);
    lv_obj_set_style_pad_all(screen, 0, 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
}

static void wifi_page_style_icon_btn(lv_obj_t *btn)
{
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
}

static void wifi_page_layout_password_mode(bool show)
{
    if (show) {
        lv_obj_add_flag(wifi_list, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(wifi_status_label, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(pwd_panel, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(pwd_kb, LV_OBJ_FLAG_HIDDEN);
        lv_keyboard_set_textarea(pwd_kb, pwd_ta);
    } else {
        lv_obj_remove_flag(wifi_list, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(wifi_status_label, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(pwd_panel, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(pwd_kb, LV_OBJ_FLAG_HIDDEN);
    }
}

static void wifi_page_set_status(const char *text)
{
    if (wifi_status_label) {
        lv_label_set_text(wifi_status_label, text);
    }
}

static void wifi_page_hide_password_panel(void)
{
    wifi_page_layout_password_mode(false);
}

static void wifi_page_show_password_panel(const char *ssid)
{
    strncpy(wifi_selected_ssid, ssid, sizeof(wifi_selected_ssid) - 1);
    wifi_selected_ssid[sizeof(wifi_selected_ssid) - 1] = '\0';

    char title[48];
    snprintf(title, sizeof(title), "连接: %s", wifi_selected_ssid);
    lv_label_set_text(pwd_title_label, title);

    char saved_pwd[65] = {0};
    if (wifi_load_password(wifi_selected_ssid, saved_pwd, sizeof(saved_pwd))) {
        lv_textarea_set_text(pwd_ta, saved_pwd);
    } else {
        lv_textarea_set_text(pwd_ta, "");
    }
    wifi_page_layout_password_mode(true);
}

static void wifi_page_refresh_list(void)
{
    if (wifi_list == NULL) {
        return;
    }

    lv_obj_clean(wifi_list);

    if (wifi_scan_records) {
        free(wifi_scan_records);
        wifi_scan_records = NULL;
    }
    wifi_scan_count = 0;

    esp_err_t err = wifi_scan_list(&wifi_scan_count, &wifi_scan_records);
    if (err != ESP_OK) {
        wifi_page_set_status("获取列表失败");
        return;
    }

    /* 诊断: 打印扫描到的 AP 及其 RSSI/信道/认证方式,
     * 用于判断连接失败是信号弱还是安全配置不匹配 */
    for (int i = 0; i < wifi_scan_count && i < 10; i++) {
        ESP_LOGI("WIFI_UI", "AP[%d] ssid='%s' rssi=%d ch=%d auth=%d",
                 i, (char *)wifi_scan_records[i].ssid, wifi_scan_records[i].rssi,
                 wifi_scan_records[i].primary, (int)wifi_scan_records[i].authmode);
    }

    if (wifi_scan_count == 0) {
        wifi_page_set_status("未发现 WiFi");
        lv_obj_t *empty = lv_list_add_text(wifi_list, "附近没有可用网络");
        fonts_apply_cn(empty);
        return;
    }

    char item_text[64];
    int strongest_idx = -1;
    int best_rssi = -127;
    for (int i = 0; i < wifi_scan_count; i++) {
        if (wifi_scan_records[i].ssid[0] != '\0' &&
            (strongest_idx < 0 || wifi_scan_records[i].rssi > best_rssi)) {
            strongest_idx = i;
            best_rssi = wifi_scan_records[i].rssi;
        }
    }

    for (int i = 0; i < wifi_scan_count; i++) {
        const char *ssid = (char *)wifi_scan_records[i].ssid;
        /* 加密类型简标: 开放网络不标, 加密网络标 WPA2/WPA3 等 */
        const char *auth_tag = "";
        switch (wifi_scan_records[i].authmode) {
        case WIFI_AUTH_OPEN:           auth_tag = ""; break;
        case WIFI_AUTH_WEP:            auth_tag = " WEP"; break;
        case WIFI_AUTH_WPA_PSK:        auth_tag = " WPA"; break;
        case WIFI_AUTH_WPA2_PSK:       auth_tag = " WPA2"; break;
        case WIFI_AUTH_WPA_WPA2_PSK:   auth_tag = " WPA/WPA2"; break;
        case WIFI_AUTH_WPA3_PSK:       auth_tag = " WPA3"; break;
        case WIFI_AUTH_WPA2_WPA3_PSK:  auth_tag = " WPA2/WPA3"; break;
        default:                       auth_tag = " 加密"; break;
        }
        /* 开放网络用开放图标, 加密网络用锁标 */
        const char *icon = (wifi_scan_records[i].authmode == WIFI_AUTH_OPEN)
                         ? LV_SYMBOL_WIFI : LV_SYMBOL_EYE_CLOSE;
        if (i == strongest_idx) {
            if (strlen(ssid) > 8) {
                snprintf(item_text, sizeof(item_text), "* %.6s.. (%d)%s", ssid, wifi_scan_records[i].rssi, auth_tag);
            } else {
                snprintf(item_text, sizeof(item_text), "* %s (%d)%s", ssid, wifi_scan_records[i].rssi, auth_tag);
            }
        } else if (strlen(ssid) > 12) {
            snprintf(item_text, sizeof(item_text), "%.10s.. (%d)%s",
                     ssid, wifi_scan_records[i].rssi, auth_tag);
        } else {
            snprintf(item_text, sizeof(item_text), "%s (%d)%s", ssid, wifi_scan_records[i].rssi, auth_tag);
        }
        lv_obj_t *btn = lv_list_add_btn(wifi_list, icon, item_text);
        lv_obj_set_style_min_height(btn, 44, 0);
        lv_obj_set_style_radius(btn, 12, 0);
        lv_obj_set_style_pad_left(btn, 8, 0);
        fonts_apply_cn(btn);
        lv_obj_add_event_cb(btn, wifi_ap_click_cb, LV_EVENT_CLICKED, &wifi_scan_records[i]);
    }

    if (wifi_is_connected()) {
        /* D2: 连接详情(IP/网关) */
        char status[96];
        esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (sta) {
            esp_netif_ip_info_t ip;
            if (esp_netif_get_ip_info(sta, &ip) == ESP_OK && ip.ip.addr != 0) {
                snprintf(status, sizeof(status), "已连接: %s\n" IPSTR,
                         wifi_get_connected_ssid(), IP2STR(&ip.ip));
            } else {
                snprintf(status, sizeof(status), "已连接: %s (获取IP中)",
                         wifi_get_connected_ssid());
            }
        } else {
            snprintf(status, sizeof(status), "已连接: %s", wifi_get_connected_ssid());
        }
        wifi_page_set_status(status);
    } else {
        wifi_page_set_status("请选择 WiFi 网络");
    }
}

static void wifi_page_ui_async_cb(void *arg);
static void app_wifi_page_open_impl(void);
static void app_wifi_page_close_impl(void);

typedef struct {
    wifi_ui_event_t event;
    uint8_t disconnect_reason;
    bool has_disconnect_reason;
    char need_password_ssid[33];
    bool has_need_password;
} wifi_ui_async_t;

static const char *wifi_disconnect_msg(uint8_t reason)
{
    switch (reason) {
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
        return "密码错误";
    case WIFI_REASON_NO_AP_FOUND:
        return "找不到网络";
    case WIFI_REASON_AUTH_EXPIRE:
        return "认证超时(密码错或信号弱)";
    case WIFI_REASON_CONNECTION_FAIL:
        return "连接超时，请重试";
    default:
        return "连接失败，请重试";
    }
}

static void wifi_page_ui_event(wifi_ui_event_t event, void *data)
{
    wifi_ui_async_t *msg = malloc(sizeof(wifi_ui_async_t));
    if (msg == NULL) {
        return;
    }
    msg->event = event;
    msg->has_disconnect_reason = false;
    msg->disconnect_reason = 0;
    msg->has_need_password = false;
    msg->need_password_ssid[0] = '\0';
    if (event == WIFI_UI_EVENT_DISCONNECTED && data != NULL) {
        wifi_event_sta_disconnected_t *disc = (wifi_event_sta_disconnected_t *)data;
        msg->has_disconnect_reason = true;
        msg->disconnect_reason = disc->reason;
    } else if (event == WIFI_UI_EVENT_NEED_PASSWORD && data != NULL) {
        wifi_need_password_t *info = (wifi_need_password_t *)data;
        msg->has_need_password = true;
        strncpy(msg->need_password_ssid, info->ssid, sizeof(msg->need_password_ssid) - 1);
        msg->need_password_ssid[sizeof(msg->need_password_ssid) - 1] = '\0';
    }
    if (lv_async_call(wifi_page_ui_async_cb, msg) != LV_RESULT_OK) {
        ESP_LOGW("WIFI_UI", "lv_async_call 失败, 释放 msg");
        free(msg);
    }
}

static void wifi_page_ui_async_cb(void *arg)
{
    wifi_ui_async_t *msg = (wifi_ui_async_t *)arg;
    if (msg == NULL) {
        return;
    }

    switch (msg->event) {
    case WIFI_UI_EVENT_SCAN_DONE:
        wifi_page_refresh_list();
        break;
    case WIFI_UI_EVENT_NEED_PASSWORD:
        if (!wifi_page_ready) {
            break;
        }
        wifi_page_refresh_list();
        if (msg->has_need_password) {
            wifi_page_set_status("信号最强，请输入密码");
            wifi_page_show_password_panel(msg->need_password_ssid);
        }
        break;
    case WIFI_UI_EVENT_CONNECTED:
        wifi_page_set_status("正在获取 IP...");
        break;
    case WIFI_UI_EVENT_GOT_IP: {
        char status[96];
        esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (sta) {
            esp_netif_ip_info_t ip;
            if (esp_netif_get_ip_info(sta, &ip) == ESP_OK && ip.ip.addr != 0) {
                snprintf(status, sizeof(status), "已连接: %s\n" IPSTR,
                         wifi_get_connected_ssid(), IP2STR(&ip.ip));
            } else {
                snprintf(status, sizeof(status), "已连接: %s", wifi_get_connected_ssid());
            }
        } else {
            snprintf(status, sizeof(status), "已连接: %s", wifi_get_connected_ssid());
        }
        wifi_page_set_status(status);
        wifi_page_hide_password_panel();
        break;
    }
    case WIFI_UI_EVENT_DISCONNECTED: {
        const char *m = msg->has_disconnect_reason
                        ? wifi_disconnect_msg(msg->disconnect_reason)
                        : "连接失败，请重试";
        wifi_page_set_status(m);
        /* 密码面板打开时状态栏被隐藏, 失败原因必须同步显示在面板标题上,
         * 否则用户点"连接"后完全看不到任何反馈 */
        if (pwd_panel && !lv_obj_has_flag(pwd_panel, LV_OBJ_FLAG_HIDDEN)) {
            lv_label_set_text(pwd_title_label, m);
        }
        break;
    }
    default:
        break;
    }

    free(msg);
}

static void wifi_back_btn_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    app_wifi_page_close();
}

static void wifi_page_start_scan(void)
{
    /* 无凭据开机时 WiFi 协议栈尚未启动, 这里会先惰性拉起再扫描;
     * 启动期间给用户明确提示, 避免只看到"扫描中"却不知在等协议栈初始化. */
    wifi_page_set_status(wifi_get_state() == WIFI_STATE_NOT_STARTED
                         ? "正在启动 WiFi..."
                         : "正在扫描...");
    lv_obj_clean(wifi_list);
    lv_obj_t *scanning = lv_list_add_text(wifi_list, "扫描中，请稍候...");
    fonts_apply_cn(scanning);

    /* 扫描发起失败必须显示出来: 连接中/重连退避时 esp_wifi_scan_start 会返回
     * ESP_ERR_WIFI_STATE, 之前忽略了返回值, 界面就永远停在"扫描中" */
    esp_err_t err = wifi_scan_refresh();
    if (err != ESP_OK) {
        char hint[64];
        snprintf(hint, sizeof(hint), "扫描失败(%s), 请稍后重试", esp_err_to_name(err));
        wifi_page_set_status(hint);
        lv_obj_clean(wifi_list);
        lv_obj_t *e = lv_list_add_text(wifi_list, hint);
        fonts_apply_cn(e);
        ESP_LOGW("WIFI_UI", "wifi_scan_refresh: %s", esp_err_to_name(err));
    }
}

static void wifi_scan_btn_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    wifi_page_start_scan();
}

/* 清除已保存凭据: 点"清"按钮 → 弹确认框 → 确认后调 wifi_clear_credentials() */
static void wifi_clear_no_cb(lv_event_t *e)
{
    lv_obj_t *mbox = (lv_obj_t *)lv_event_get_user_data(e);
    lv_msgbox_close(mbox);
}

static void wifi_clear_yes_cb(lv_event_t *e)
{
    lv_obj_t *mbox = (lv_obj_t *)lv_event_get_user_data(e);
    lv_msgbox_close(mbox);
    esp_err_t err = wifi_clear_credentials();
    if (err == ESP_OK) {
        wifi_page_set_status("已清除保存的 WiFi 密码");
    } else {
        wifi_page_set_status("清除失败");
    }
}

static void wifi_clear_btn_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    lv_obj_t *mbox = lv_msgbox_create(wifi_screen);
    lv_msgbox_add_title(mbox, "清除已保存凭据");
    lv_msgbox_add_text(mbox, "将删除所有曾保存过的 WiFi 密码（不影响当前连接）。确认？");
    lv_obj_t *btn_no = lv_msgbox_add_footer_button(mbox, "取消");
    lv_obj_add_event_cb(btn_no, wifi_clear_no_cb, LV_EVENT_CLICKED, mbox);
    lv_obj_t *btn_yes = lv_msgbox_add_footer_button(mbox, "确定");
    lv_obj_add_event_cb(btn_yes, wifi_clear_yes_cb, LV_EVENT_CLICKED, mbox);
    lv_obj_align(mbox, LV_ALIGN_CENTER, 0, 0);
    fonts_apply_cn_tree(mbox);
}

static void wifi_ap_click_cb(lv_event_t *e)
{
    wifi_ap_record_t *ap = lv_event_get_user_data(e);
    if (ap == NULL) {
        ESP_LOGW("WIFI_UI", "点击列表项但 ap 为 NULL");
        return;
    }
    ESP_LOGI("WIFI_UI", "点击网络: ssid='%s' authmode=%d", (char *)ap->ssid, (int)ap->authmode);

    if (ap->authmode == WIFI_AUTH_OPEN) {
        strncpy(wifi_selected_ssid, (char *)ap->ssid, sizeof(wifi_selected_ssid) - 1);
        wifi_selected_ssid[sizeof(wifi_selected_ssid) - 1] = '\0';
        wifi_page_set_status("正在连接...");
        wifi_connect_ap(wifi_selected_ssid, "");
        return;
    }

    char saved_pwd[65] = {0};
    if (wifi_load_password((char *)ap->ssid, saved_pwd, sizeof(saved_pwd))) {
        wifi_page_set_status("正在连接...");
        wifi_connect_ap((char *)ap->ssid, saved_pwd);
        return;
    }

    wifi_page_show_password_panel((char *)ap->ssid);
}

static void wifi_connect_btn_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    const char *password = lv_textarea_get_text(pwd_ta);

    ESP_LOGI("WIFI_UI", "点击连接: ssid='%s' 密码长度=%u",
             wifi_selected_ssid, (unsigned)(password ? strlen(password) : 0));

    if (wifi_selected_ssid[0] == '\0') {
        wifi_page_set_status("未选择网络");
        lv_label_set_text(pwd_title_label, "未选择网络");
        return;
    }

    /* 密码面板打开时状态栏被隐藏, 必须在这里给用户可见反馈 */
    lv_label_set_text(pwd_title_label, "连接中...");
    wifi_page_set_status("正在连接...");
    esp_err_t err = wifi_connect_ap(wifi_selected_ssid, password ? password : "");
    if (err != ESP_OK) {
        lv_label_set_text_fmt(pwd_title_label, "失败: %s", esp_err_to_name(err));
        ESP_LOGE("WIFI_UI", "wifi_connect_ap 失败: %s", esp_err_to_name(err));
    }
}

static void wifi_cancel_btn_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    wifi_page_hide_password_panel();
}

static void wifi_page_create(void)
{
    if (wifi_page_ready) {
        return;
    }

    wifi_screen = lv_obj_create(NULL);
    wifi_page_apply_round_screen(wifi_screen);
    lv_obj_set_style_bg_color(wifi_screen, lv_color_hex(0x121212), 0);
    lv_obj_set_style_bg_opa(wifi_screen, LV_OPA_COVER, 0);

    lv_obj_t *header = lv_obj_create(wifi_screen);
    lv_obj_set_size(header, WIFI_SAFE_W, WIFI_HEADER_H);
    lv_obj_align(header, LV_ALIGN_TOP_MID, 0, WIFI_HEADER_Y);
    lv_obj_set_style_bg_opa(header, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(header, 0, 0);
    lv_obj_set_style_pad_all(header, 0, 0);
    lv_obj_remove_flag(header, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *back_btn = lv_btn_create(header);
    lv_obj_set_size(back_btn, 40, 40);
    lv_obj_align(back_btn, LV_ALIGN_LEFT_MID, 0, 0);
    wifi_page_style_icon_btn(back_btn);
    lv_obj_add_event_cb(back_btn, wifi_back_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *back_label = lv_label_create(back_btn);
    lv_label_set_text(back_label, LV_SYMBOL_LEFT);
    lv_obj_center(back_label);

    lv_obj_t *title = lv_label_create(header);
    lv_label_set_text(title, "WiFi");
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), 0);
    lv_obj_align(title, LV_ALIGN_CENTER, 0, 0);

    lv_obj_t *scan_btn = lv_btn_create(header);
    lv_obj_set_size(scan_btn, 40, 40);
    lv_obj_align(scan_btn, LV_ALIGN_RIGHT_MID, -44, 0);
    wifi_page_style_icon_btn(scan_btn);
    lv_obj_add_event_cb(scan_btn, wifi_scan_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *scan_label = lv_label_create(scan_btn);
    lv_label_set_text(scan_label, LV_SYMBOL_REFRESH);
    lv_obj_center(scan_label);

    /* 清除已保存凭据按钮: 放最右, 紧挨着扫描按钮 */
    lv_obj_t *clear_btn = lv_btn_create(header);
    lv_obj_set_size(clear_btn, 40, 40);
    lv_obj_align(clear_btn, LV_ALIGN_RIGHT_MID, 0, 0);
    wifi_page_style_icon_btn(clear_btn);
    lv_obj_set_style_bg_color(clear_btn, lv_color_hex(0x332222), 0);
    lv_obj_set_style_bg_opa(clear_btn, LV_OPA_COVER, 0);
    lv_obj_add_event_cb(clear_btn, wifi_clear_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *clear_label = lv_label_create(clear_btn);
    lv_label_set_text(clear_label, "清");
    lv_obj_center(clear_label);
    lv_obj_set_style_text_color(clear_label, lv_color_hex(0xFF9090), 0);

    wifi_status_label = lv_label_create(wifi_screen);
    lv_label_set_text(wifi_status_label, "正在扫描...");
    lv_obj_set_width(wifi_status_label, WIFI_SAFE_W - 16);
    lv_label_set_long_mode(wifi_status_label, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_color(wifi_status_label, lv_color_hex(0xAAAAAA), 0);
    lv_obj_set_style_text_align(wifi_status_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(wifi_status_label, LV_ALIGN_TOP_MID, 0, WIFI_STATUS_Y);

    wifi_list = lv_list_create(wifi_screen);
    lv_obj_set_size(wifi_list, WIFI_SAFE_W, WIFI_LIST_H);
    lv_obj_align(wifi_list, LV_ALIGN_TOP_MID, 0, WIFI_LIST_Y);
    lv_obj_set_style_bg_color(wifi_list, lv_color_hex(0x1E1E1E), 0);
    lv_obj_set_style_border_width(wifi_list, 0, 0);
    lv_obj_set_style_radius(wifi_list, 18, 0);
    lv_obj_set_style_clip_corner(wifi_list, true, 0);
    lv_obj_set_style_pad_row(wifi_list, 4, 0);
    lv_obj_set_style_pad_all(wifi_list, 6, 0);
    lv_obj_set_scrollbar_mode(wifi_list, LV_SCROLLBAR_MODE_OFF);
    lv_list_add_text(wifi_list, "扫描中，请稍候...");

    pwd_panel = lv_obj_create(wifi_screen);
    lv_obj_set_size(pwd_panel, WIFI_SAFE_W - 20, 92);
    /* 密码面板改放顶部安全区（圆屏底部太窄，键盘放底部会被圆角裁掉边缘按键） */
    lv_obj_align(pwd_panel, LV_ALIGN_TOP_MID, 0, 64);
    lv_obj_set_style_bg_color(pwd_panel, lv_color_hex(0x2A2A2A), 0);
    lv_obj_set_style_radius(pwd_panel, 16, 0);
    lv_obj_set_style_clip_corner(pwd_panel, true, 0);
    lv_obj_set_style_border_width(pwd_panel, 0, 0);
    lv_obj_set_style_pad_all(pwd_panel, 8, 0);
    lv_obj_add_flag(pwd_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(pwd_panel, LV_OBJ_FLAG_SCROLLABLE);

    pwd_title_label = lv_label_create(pwd_panel);
    lv_label_set_text(pwd_title_label, "输入密码");
    lv_obj_set_width(pwd_title_label, WIFI_SAFE_W - 36);
    lv_label_set_long_mode(pwd_title_label, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_color(pwd_title_label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_align(pwd_title_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(pwd_title_label, LV_ALIGN_TOP_MID, 0, 0);

    pwd_ta = lv_textarea_create(pwd_panel);
    lv_obj_set_size(pwd_ta, WIFI_SAFE_W - 36, 34);
    lv_obj_align(pwd_ta, LV_ALIGN_TOP_MID, 0, 22);
    lv_textarea_set_password_mode(pwd_ta, true);
    lv_textarea_set_one_line(pwd_ta, true);
    lv_textarea_set_placeholder_text(pwd_ta, "WiFi 密码");
    lv_obj_set_style_radius(pwd_ta, 10, 0);

    lv_obj_t *btn_row = lv_obj_create(pwd_panel);
    lv_obj_set_size(btn_row, WIFI_SAFE_W - 36, 32);
    lv_obj_align(btn_row, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_opa(btn_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(btn_row, 0, 0);
    lv_obj_set_style_pad_all(btn_row, 0, 0);
    lv_obj_set_flex_flow(btn_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(btn_row, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *cancel_btn = lv_btn_create(btn_row);
    lv_obj_set_size(cancel_btn, 96, 30);
    lv_obj_set_style_radius(cancel_btn, 15, 0);
    lv_obj_add_event_cb(cancel_btn, wifi_cancel_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cancel_label = lv_label_create(cancel_btn);
    lv_label_set_text(cancel_label, "取消");
    lv_obj_center(cancel_label);

    lv_obj_t *connect_btn = lv_btn_create(btn_row);
    lv_obj_set_size(connect_btn, 96, 30);
    lv_obj_set_style_radius(connect_btn, 15, 0);
    lv_obj_add_event_cb(connect_btn, wifi_connect_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *connect_label = lv_label_create(connect_btn);
    lv_label_set_text(connect_label, "连接");
    lv_obj_center(connect_label);

    pwd_kb = lv_keyboard_create(wifi_screen);
    lv_obj_set_size(pwd_kb, WIFI_SAFE_W - 12, WIFI_KB_H);
    /* 键盘置于中部宽安全带，避免圆屏底部按键被裁切 */
    lv_obj_align(pwd_kb, LV_ALIGN_TOP_MID, 0, 168);
    lv_obj_set_style_radius(pwd_kb, 16, 0);
    lv_keyboard_set_mode(pwd_kb, LV_KEYBOARD_MODE_TEXT_LOWER);
    lv_keyboard_set_textarea(pwd_kb, pwd_ta);
    lv_obj_add_flag(pwd_kb, LV_OBJ_FLAG_HIDDEN);

    fonts_apply_cn(wifi_status_label);
    fonts_apply_cn(pwd_title_label);
    fonts_apply_cn(pwd_ta);
    fonts_apply_cn(cancel_label);
    fonts_apply_cn(connect_label);

    wifi_set_ui_callback(wifi_page_ui_event);
    page_enable_swipe_back(wifi_screen, app_wifi_page_close);
    wifi_page_ready = true;
}

static void app_wifi_page_open_impl(void)
{
    wifi_page_create();
    lv_scr_load(wifi_screen);
    wifi_page_hide_password_panel();
    if (wifi_is_connected()) {
        char status[64];
        snprintf(status, sizeof(status), "已连接: %s", wifi_get_connected_ssid());
        wifi_page_set_status(status);
    } else if (wifi_get_state() == WIFI_STATE_STARTING) {
        wifi_page_set_status("正在连接...");
    } else {
        wifi_page_set_status("正在扫描...");
    }
    lv_obj_clean(wifi_list);
    lv_obj_t *scanning = lv_list_add_text(wifi_list, "扫描中，请稍候...");
    fonts_apply_cn(scanning);
}

static void app_wifi_page_open_async_cb(void *arg)
{
    LV_UNUSED(arg);
    app_wifi_page_open_impl();
    wifi_page_start_scan();
}

void app_wifi_page_open(void)
{
    lv_async_call(app_wifi_page_open_async_cb, NULL);
}

static void app_wifi_page_close_impl(void)
{
    wifi_page_hide_password_panel();
    lv_scr_load(guider_ui.image);
}

static void app_wifi_page_close_async_cb(void *arg)
{
    LV_UNUSED(arg);
    app_wifi_page_close_impl();
}

void app_wifi_page_close(void)
{
    lv_async_call(app_wifi_page_close_async_cb, NULL);
}
