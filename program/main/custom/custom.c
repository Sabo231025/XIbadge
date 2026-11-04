/*
* Copyright 2024 NXP
* NXP Proprietary. This software is owned or controlled by NXP and may only be used strictly in
* accordance with the applicable license terms. By expressly accepting such terms or by downloading, installing,
* activating and/or otherwise using the software, you are agreeing that you have read, and that you agree to
* comply with and are bound by, such license terms.  If you do not agree to be bound by the applicable license
* terms, then you may not retain, install, activate or otherwise use the software.
*/


/*********************
 *      INCLUDES
 *********************/
#include <stdio.h>
#include <time.h>
#include "lvgl.h"
#include "custom.h"
#include "fonts.h"
#include "time_sync.h"
#include "nvs_flash.h"

/*********************
 *      DEFINES
 *********************/

/**********************
 *      TYPEDEFS
 **********************/

/**********************
 *  STATIC PROTOTYPES
 **********************/


/**********************
 *  STATIC VARIABLES
 **********************/

 bool AclockisValid = false;
 int AClock_Hour_Value = 3;
 int AClock_Min_Value = 32;
 int AClock_Sec_Value = 46;

static lv_ui *s_ui;
static lv_timer_t *s_clock_timer;
static bool s_24h = true;   /* true=24小时制, false=12小时制(AM/PM) */

static void clock_load_prefs(void)
{
    nvs_handle_t h;
    if (nvs_open("config", NVS_READONLY, &h) == ESP_OK) {
        uint8_t v = 1;
        if (nvs_get_u8(h, "clock_24h", &v) == ESP_OK) {
            s_24h = (v != 0);
        }
        nvs_close(h);
    }
}

static void clock_save_prefs(void)
{
    nvs_handle_t h;
    if (nvs_open("config", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "clock_24h", s_24h ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void clock_apply_label_style(lv_ui *ui)
{
    if (ui->image_time) {
        lv_obj_move_foreground(ui->image_time);
    }
    if (ui->image_data) {
        lv_obj_move_foreground(ui->image_data);
        fonts_apply_cn(ui->image_data);
    }
}

static void clock_update_labels(lv_ui *ui)
{
    if (ui == NULL || ui->image_time == NULL || ui->image_data == NULL) {
        return;
    }

    if (!time_sync_is_valid()) {
        lv_label_set_text(ui->image_time, "--:--");
        lv_label_set_text(ui->image_data, "等待同步");
        fonts_apply_cn(ui->image_data);
        return;
    }

    time_t now = 0;
    struct tm tm_info = {0};
    time(&now);
    localtime_r(&now, &tm_info);

    char time_str[16];
    if (s_24h) {
        snprintf(time_str, sizeof(time_str), "%02d:%02d", tm_info.tm_hour, tm_info.tm_min);
    } else {
        int h12 = tm_info.tm_hour % 12;
        if (h12 == 0) h12 = 12;
        const char *ap = (tm_info.tm_hour < 12) ? "AM" : "PM";
        snprintf(time_str, sizeof(time_str), "%d:%02d %s", h12, tm_info.tm_min, ap);
    }
    lv_label_set_text(ui->image_time, time_str);

    static const char *weekdays[] = {
        "星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六"
    };
    char date_str[24];
    snprintf(date_str, sizeof(date_str), "%d月%d日 %s",
             tm_info.tm_mon + 1, tm_info.tm_mday, weekdays[tm_info.tm_wday]);
    lv_label_set_text(ui->image_data, date_str);
    fonts_apply_cn(ui->image_data);
}

static void clock_update_async_cb(void *arg)
{
    clock_update_labels((lv_ui *)arg);
}

static void clock_timer_cb(lv_timer_t *timer)
{
    clock_update_labels((lv_ui *)lv_timer_get_user_data(timer));
}

static void time_synced_cb(void)
{
    if (s_ui) {
        lv_async_call(clock_update_async_cb, s_ui);
    }
}

/* 点按时钟标签: 在 12/24 小时制之间切换并持久化 */
static void clock_label_click_cb(lv_event_t *e)
{
    (void)e;
    custom_set_time_format(!s_24h);
}

void custom_set_time_format(bool use_24h)
{
    if (s_24h == use_24h) return;
    s_24h = use_24h;
    clock_save_prefs();
    if (s_ui) {
        clock_update_labels(s_ui);   /* 立即刷新显示, 不等 1s 周期 */
    }
}

bool custom_is_24h(void)
{
    return s_24h;
}

void custom_init(lv_ui *ui)
{
    s_ui = ui;
    clock_apply_label_style(ui);
    clock_load_prefs();

    if (ui->image_time) {
        lv_obj_add_flag(ui->image_time, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(ui->image_time, clock_label_click_cb, LV_EVENT_CLICKED, NULL);
    }

    time_sync_set_synced_cb(time_synced_cb);
    s_clock_timer = lv_timer_create(clock_timer_cb, 1000, ui);
    clock_update_labels(ui);
}
