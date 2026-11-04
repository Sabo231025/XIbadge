/*
* Copyright 2026 NXP
* NXP Proprietary. This software is owned or controlled by NXP and may only be used strictly in
* accordance with the applicable license terms. By expressly accepting such terms or by downloading, installing,
* activating and/or otherwise using the software, you are agreeing that you have read, and that you agree to
* comply with and are bound by, such license terms.  If you do not agree to be bound by the applicable license
* terms, then you may not retain, install, activate or otherwise use the software.
*/

#include "events_init.h"
#include <stdio.h>
#include "lvgl.h"
#include "pages.h"

#if LV_USE_GUIDER_SIMULATOR && LV_USE_FREEMASTER
#include "freemaster_client.h"
#endif


static bool s_image_events_ready;

static void image_event_handler (lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    switch (code) {
    case LV_EVENT_LONG_PRESSED:
        if (!app_gallery_is_open()) {
            ui_home_ui_toggle_visible();
        }
        break;
    case LV_EVENT_DOUBLE_CLICKED:
        if (app_gallery_is_open()) {
            app_gallery_apply();
        }
        break;
    case LV_EVENT_GESTURE:
    {
        lv_dir_t dir = lv_indev_get_gesture_dir(lv_indev_active());
        if (app_gallery_is_open()) {
            if (app_gallery_handle_gesture(dir)) {
                break;
            }
        }
        switch(dir) {
        case LV_DIR_TOP:
        {
            if (app_gallery_is_open()) {
                break;
            }
            ui_animation(guider_ui.image_data, 200, 0, lv_obj_get_y(guider_ui.image_data), -20, &lv_anim_path_ease_out, -1, -1, -1, -1, (lv_anim_exec_xcb_t)lv_obj_set_y, NULL, NULL, NULL);
            ui_animation(guider_ui.image_time, 200, 0, lv_obj_get_y(guider_ui.image_time), -60, &lv_anim_path_ease_out, -1, -1, -1, -1, (lv_anim_exec_xcb_t)lv_obj_set_y, NULL, NULL, NULL);
            break;
        }
        case LV_DIR_BOTTOM:
        {
            if (app_gallery_is_open()) {
                break;
            }
            ui_animation(guider_ui.image_data, 200, 0, lv_obj_get_y(guider_ui.image_data), 200, &lv_anim_path_overshoot, -1, -1, -1, -1, (lv_anim_exec_xcb_t)lv_obj_set_y, NULL, NULL, NULL);
            ui_animation(guider_ui.image_time, 200, 0, lv_obj_get_y(guider_ui.image_time), 140, &lv_anim_path_overshoot, -1, -1, -1, -1, (lv_anim_exec_xcb_t)lv_obj_set_y, NULL, NULL, NULL);
            break;
        }
        case LV_DIR_LEFT:
        case LV_DIR_RIGHT:
        {
            /* 左/右滑导航已收编到 pages_ui.c 的 home_gesture_cb(左滑=功能列表)。
             * 此处遗留的 app_wifi_page_open()/app_settings_page_open() 与之双重
             * 触发 —— 两个手势处理器挂在同一组首页对象上, 左滑时 WiFi 页直接
             * 盖掉功能列表, 导致"左滑进不了功能列表"。功能列表内已有
             * WiFi 配网/设置入口, 这里不再重复导航。 */
            break;
        }
        default:
            break;
        }
        break;
    }
    default:
        break;
    }
}

void events_init_image (lv_ui *ui)
{
    if (s_image_events_ready) {
        return;
    }
    s_image_events_ready = true;

    lv_obj_remove_flag(ui->image, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(ui->image_img_1, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(ui->image_time, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(ui->image_data, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_add_flag(ui->image, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(ui->image_img_1, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(ui->image_time, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(ui->image_data, LV_OBJ_FLAG_CLICKABLE);

    /* Long press is delivered to the touched widget, not the screen parent. */
    lv_obj_add_event_cb(ui->image, image_event_handler, LV_EVENT_ALL, ui);
    lv_obj_add_event_cb(ui->image_img_1, image_event_handler, LV_EVENT_ALL, ui);
    lv_obj_add_event_cb(ui->image_time, image_event_handler, LV_EVENT_ALL, ui);
    lv_obj_add_event_cb(ui->image_data, image_event_handler, LV_EVENT_ALL, ui);

    lv_indev_t *indev = lv_indev_get_next(NULL);
    while (indev) {
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
            lv_indev_set_long_press_time(indev, 350);
            break;
        }
        indev = lv_indev_get_next(indev);
    }
}


void events_init(lv_ui *ui)
{

}
