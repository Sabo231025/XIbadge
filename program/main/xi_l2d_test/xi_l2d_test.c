#include "xi_l2d_test.h"

#if XI_L2D_TEST_ENABLE

#include "xi_idle.h"
#include "xi_mouth.h"
#include "gpio.h"
#include "lcd.h"

#include "lvgl.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_system.h"

#define CANVAS        240                        /* 画面画布 */
#define CANVAS_X      ((LCD_WID - CANVAS) / 2)   /* 居中于 360x360 圆屏 */
#define CANVAS_Y      ((LCD_HIGH - CANVAS) / 2)
#define FRAME_MS      80                         /* 12.5 fps */
#define TALK_SPAN     16                         /* 16 帧待机 / 16 帧说话交替 */
#define STAT_FRAMES   16                         /* 每 16 帧（1.28 s）打一次统计 */

#define BG_R 18
#define BG_G 28
#define BG_B 40

static const char *TAG = "XI-L2D";
static uint8_t *s_canvas;          /* PSRAM: 240x240 RGB565 */
static uint16_t s_bg565;
static int s_frame;
static int64_t s_win_start, s_sum_compose, s_sum_blit, s_max_blit;
static int64_t s_prev_ts;

static inline uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static inline uint16_t blend565(uint16_t dst, uint16_t src, uint8_t a)
{
    uint16_t dr = (dst >> 11) & 0x1F, dg = (dst >> 5) & 0x3F, db = dst & 0x1F;
    uint16_t sr = (src >> 11) & 0x1F, sg = (src >> 5) & 0x3F, sb = src & 0x1F;
    uint16_t r = (uint16_t)((sr * a + dr * (255 - a)) / 255);
    uint16_t g = (uint16_t)((sg * a + dg * (255 - a)) / 255);
    uint16_t b = (uint16_t)((sb * a + db * (255 - a)) / 255);
    return (uint16_t)((r << 11) | (g << 5) | b);
}

/* 把一张 RGB565A8 贴到 dst 的 (x,y)：XIP 直读 Flash，逐像素 alpha 混合 */
static void blit_a8(uint8_t *dst, const lv_image_dsc_t *dsc, int x, int y)
{
    int w = dsc->header.w;
    int h = dsc->header.h;
    const uint8_t *color = dsc->data;
    const uint8_t *alpha = color + (size_t)w * h * 2;

    for (int row = 0; row < h; row++) {
        uint16_t *d = (uint16_t *)dst + (size_t)(y + row) * CANVAS + x;
        const uint16_t *s = (const uint16_t *)(color + (size_t)row * w * 2);
        const uint8_t *a = alpha + (size_t)row * w;
        for (int col = 0; col < w; col++) {
            uint8_t av = a[col];
            if (av == 0) {
                continue;
            }
            if (av == 255) {
                d[col] = s[col];
            } else {
                d[col] = blend565(d[col], s[col], av);
            }
        }
    }
}

static void compose(int idx, int mouth)
{
    /* 整块 240x240 每帧都会刷出去，先铺底色避免上一帧残影 */
    uint16_t *p = (uint16_t *)s_canvas;
    for (int i = 0; i < CANVAS * CANVAS; i++) {
        p[i] = s_bg565;
    }
    blit_a8(s_canvas, xi_idle_frames[idx], XI_IDLE_X, XI_IDLE_Y);
    if (mouth >= 0) {
        blit_a8(s_canvas, xi_mouth_frames[mouth], XI_MOUTH_X, XI_MOUTH_Y);
    }
}

/* 跑在 LVGL 任务里：不加新任务/不加新栈，DIRAM 增量只剩定时器与屏幕对象 */
static void xi_l2d_timer_cb(lv_timer_t *t)
{
    (void)t;
    int idx = s_frame % XI_IDLE_COUNT;
    int phase = s_frame % (TALK_SPAN * 2);
    int mouth = -1;
    if (phase >= TALK_SPAN) {
        mouth = ((phase - TALK_SPAN) / 2) % XI_MOUTH_COUNT;
    }

    int64_t t0 = esp_timer_get_time();
    int64_t period = (s_prev_ts == 0) ? 0 : t0 - s_prev_ts;
    s_prev_ts = t0;
    compose(idx, mouth);
    int64_t t1 = esp_timer_get_time();
    lcd_blit_rgb565(CANVAS_X, CANVAS_Y, CANVAS, CANVAS, (const uint16_t *)s_canvas);
    int64_t t2 = esp_timer_get_time();

    s_sum_compose += t1 - t0;
    s_sum_blit += t2 - t1;
    if (t2 - t1 > s_max_blit) {
        s_max_blit = t2 - t1;
    }
    s_frame++;

    if (s_frame % STAT_FRAMES == 0) {
        int64_t span = t2 - s_win_start;
        ESP_LOGI(TAG,
                 "f=%d mode=%s compose=%lld.%02lldms blit=%lld.%02lldms(max=%lld.%02lld) "
                 "period=%lld.%02lldms fps=%.2f 总堆=%uKB 内部堆=%uKB 最大连续=%uKB",
                 s_frame, mouth >= 0 ? "talk" : "idle",
                 (long long)(s_sum_compose / STAT_FRAMES / 1000),
                 (long long)(s_sum_compose / STAT_FRAMES % 1000 / 10),
                 (long long)(s_sum_blit / STAT_FRAMES / 1000),
                 (long long)(s_sum_blit / STAT_FRAMES % 1000 / 10),
                 (long long)(s_max_blit / 1000), (long long)(s_max_blit % 1000 / 10),
                 (long long)(period / 1000), (long long)(period % 1000 / 10),
                 (double)STAT_FRAMES * 1000000.0 / (double)span,
                 (unsigned)(esp_get_free_heap_size() / 1024),
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                 (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024));
        s_win_start = t2;
        s_sum_compose = s_sum_blit = s_max_blit = 0;
    }
}

void xi_l2d_test_open(void)
{
    unsigned before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);

    s_bg565 = rgb565(BG_R, BG_G, BG_B);
    s_canvas = heap_caps_malloc(CANVAS * CANVAS * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    if (s_canvas == NULL) {
        ESP_LOGE(TAG, "240x240 PSRAM 画布分配失败, 自检页不启动");
        return;
    }

    /* 只放一块纯色底屏：240x240 区域由 lcd_blit_rgb565 直接接管 */
    lv_obj_t *scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x121C28), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_screen_load(scr);
    lv_refr_now(NULL);

    ESP_LOGI(TAG, "资源: idle %d 帧 %dx%d @(%d,%d) 单帧=%uB 合计=%uB; "
             "mouth %d 档 %dx%d @(%d,%d) 单档=%uB 合计=%uB",
             XI_IDLE_COUNT, XI_IDLE_W, XI_IDLE_H, XI_IDLE_X, XI_IDLE_Y,
             (unsigned)xi_idle_frames[0]->data_size,
             (unsigned)(xi_idle_frames[0]->data_size * XI_IDLE_COUNT),
             XI_MOUTH_COUNT, XI_MOUTH_W, XI_MOUTH_H, XI_MOUTH_X, XI_MOUTH_Y,
             (unsigned)xi_mouth_frames[0]->data_size,
             (unsigned)(xi_mouth_frames[0]->data_size * XI_MOUTH_COUNT));
    ESP_LOGI(TAG, "Flash 地址: idle[0]=%p mouth[0]=%p（0x3C 段=Flash 映射，非 RAM）",
             (const void *)xi_idle_frames[0]->data, (const void *)xi_mouth_frames[0]->data);

    unsigned after = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    ESP_LOGI(TAG, "建页后内部堆: 前=%uKB 后=%uKB 增量=%dKB（画布在 PSRAM）",
             before / 1024, after / 1024, (int)(before - after) / 1024);

    s_win_start = esp_timer_get_time();
    lv_timer_create(xi_l2d_timer_cb, FRAME_MS, NULL);
}

#endif
