#include "fonts.h"
#include "esp_log.h"

static const char *TAG = "FONTS";

/* 字库生成: 从 main/ 下所有 .c/.h 的字符串字面量提取非 ASCII 字符,
 * 汇总到 fonts/cn_symbols_full.txt, 再执行
 *   npx lv_font_conv --font C:/Windows/Fonts/simhei.ttf --size 16 --bpp 4 \
 *     -r 0x20-0x7F --symbols "<cn_symbols_full.txt 的内容>" \
 *     --format lvgl --no-compress --force-fast-kern-format -o lv_font_cn_16.c
 * 新增界面文案后需要重跑, 否则新字会显示成方块。 */
static const char *FONTS_CN_SYMBOLS_FILE = "fonts/cn_symbols_full.txt";

void fonts_init(void)
{
    ESP_LOGI(TAG, "Chinese font loaded: lv_font_cn_16 (charset: %s)", FONTS_CN_SYMBOLS_FILE);
}

const lv_font_t *fonts_get_cn(void)
{
    return &lv_font_cn_16;
}

void fonts_apply_cn(lv_obj_t *obj)
{
    if (obj == NULL) {
        return;
    }
    lv_obj_set_style_text_font(obj, fonts_get_cn(), LV_PART_MAIN);
}

void fonts_apply_cn_tree(lv_obj_t *obj)
{
    if (obj == NULL) {
        return;
    }

    fonts_apply_cn(obj);

    uint32_t count = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < count; i++) {
        fonts_apply_cn_tree(lv_obj_get_child(obj, i));
    }
}
