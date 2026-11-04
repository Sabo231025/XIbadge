/*
* Copyright 2026 NXP
* NXP Proprietary. This software is owned or controlled by NXP and may only be used strictly in
* accordance with the applicable license terms. By expressly accepting such terms or by downloading, installing,
* activating and/or otherwise using the software, you are agreeing that you have read, and that you agree to
* comply with and are bound by, such license terms.  If you do not agree to be bound by the applicable license
* terms, then you may not retain, install, activate or otherwise use the software.
*/

#include "lvgl.h"
#include <stdio.h>
#include "gui_guider.h"
#include "events_init.h"
#include "widgets_init.h"
#include "custom.h"



void setup_scr_image(lv_ui *ui)
{
    //Write codes image
    ui->image = lv_obj_create(NULL);
    lv_obj_set_size(ui->image, 360, 360);
    lv_obj_set_scrollbar_mode(ui->image, LV_SCROLLBAR_MODE_OFF);

    //Write style for image, Part: LV_PART_MAIN, State: LV_STATE_DEFAULT.
    lv_obj_set_style_bg_color(ui->image, lv_color_hex(0x000000), LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(ui->image, LV_OPA_COVER, LV_PART_MAIN|LV_STATE_DEFAULT);

    //Write codes image_img_1
    ui->image_img_1 = lv_image_create(ui->image);
    lv_obj_set_pos(ui->image_img_1, 0, 0);
    lv_obj_set_size(ui->image_img_1, 360, 360);
    lv_obj_add_flag(ui->image_img_1, LV_OBJ_FLAG_CLICKABLE);
    lv_image_set_pivot(ui->image_img_1, 50,50);
    lv_image_set_rotation(ui->image_img_1, 0);

    //Write style for image_img_1, Part: LV_PART_MAIN, State: LV_STATE_DEFAULT.
    lv_obj_set_style_image_recolor_opa(ui->image_img_1, 0, LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_image_opa(ui->image_img_1, 255, LV_PART_MAIN|LV_STATE_DEFAULT);

    //Write codes image_time
    ui->image_time = lv_label_create(ui->image);
    lv_obj_set_pos(ui->image_time, 90, 140);
    lv_obj_set_size(ui->image_time, 180, 60);
    lv_label_set_text(ui->image_time, "20:09");
    lv_label_set_long_mode(ui->image_time, LV_LABEL_LONG_WRAP);

    //Write style for image_time, Part: LV_PART_MAIN, State: LV_STATE_DEFAULT.
    lv_obj_set_style_border_width(ui->image_time, 0, LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_radius(ui->image_time, 0, LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(ui->image_time, lv_color_hex(0xffffff), LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_text_font(ui->image_time, &lv_font_Acme_Regular_50, LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_text_opa(ui->image_time, 255, LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_text_letter_space(ui->image_time, 1, LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_text_line_space(ui->image_time, 0, LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_text_align(ui->image_time, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(ui->image_time, 0, LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_pad_top(ui->image_time, 8, LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_pad_right(ui->image_time, 0, LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_pad_bottom(ui->image_time, 0, LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_pad_left(ui->image_time, 0, LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_width(ui->image_time, 0, LV_PART_MAIN|LV_STATE_DEFAULT);

    //Write codes image_data
    ui->image_data = lv_label_create(ui->image);
    lv_obj_set_pos(ui->image_data, 105, 200);
    lv_obj_set_size(ui->image_data, 150, 32);
    lv_label_set_text(ui->image_data, "2月5日 星期四");
    lv_label_set_long_mode(ui->image_data, LV_LABEL_LONG_WRAP);

    //Write style for image_data, Part: LV_PART_MAIN, State: LV_STATE_DEFAULT.
    lv_obj_set_style_border_width(ui->image_data, 0, LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_radius(ui->image_data, 0, LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(ui->image_data, lv_color_hex(0xffffff), LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_text_font(ui->image_data, &lv_font_aaa_16, LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_text_opa(ui->image_data, 255, LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_text_letter_space(ui->image_data, 0, LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_text_line_space(ui->image_data, 0, LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_text_align(ui->image_data, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(ui->image_data, 0, LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_pad_top(ui->image_data, 0, LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_pad_right(ui->image_data, 0, LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_pad_bottom(ui->image_data, 0, LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_pad_left(ui->image_data, 0, LV_PART_MAIN|LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_width(ui->image_data, 0, LV_PART_MAIN|LV_STATE_DEFAULT);

    //The custom code of image.


    //Update current screen layout.
    lv_obj_update_layout(ui->image);

    //Init events for screen.
    events_init_image(ui);
}
