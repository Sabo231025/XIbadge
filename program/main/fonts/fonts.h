#ifndef FONTS_H
#define FONTS_H

#include "lvgl.h"

LV_FONT_DECLARE(lv_font_cn_16)

void fonts_init(void);
const lv_font_t *fonts_get_cn(void);
void fonts_apply_cn(lv_obj_t *obj);
void fonts_apply_cn_tree(lv_obj_t *obj);

#endif
