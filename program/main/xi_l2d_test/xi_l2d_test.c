#include "xi_l2d_test.h"

#include "xi_idle.h"
#include "xi_mouth.h"
#include "lcd.h"

#include <string.h>

#include "lvgl.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_system.h"

/* 实测（方案 B，上板 P0）：单帧工作 compose 31ms(idle)/36ms(talk) + blit 16ms ≈ 47ms。
 * LVGL 定时器由 FreeRTOS tick（10ms）量化，请求 80ms 时实际周期 80~90ms、偶发 128ms，
 * 16 帧窗口 fps 仅 10.4~11.5；请求 64ms 时实际周期约 70ms，fps 12.25~13.36（均值 12.9）。
 * 故取 64ms 以满足 ≥12.5fps；动画略快于原设计 80ms/帧，属可接受偏差（见方案 10.2）。 */
#define FRAME_MS      64
#define STAT_FRAMES   16                         /* 每 16 帧（约 1.1 s）打一次统计 */

/* 只合成并搬运待机帧实际占用的 bbox（222x190），而不是整块 240x240：
 * 方案 B 的待机帧是不透明 RGB565，四周 60px 透明边由页面底色承担。 */
#define BUF_W         XI_IDLE_W
#define BUF_H         XI_IDLE_H
#define MOUTH_DX      (XI_MOUTH_X - XI_IDLE_X)
#define MOUTH_DY      (XI_MOUTH_Y - XI_IDLE_Y)

static const char *TAG = "XI-L2D";
static uint8_t *s_buf;             /* PSRAM: 222x190 RGB565 = 84,360 B */
static int      s_anchor_x = 60;   /* 240x240 画布锚点（角色 bbox 再加 XI_IDLE_X/Y） */
static int      s_anchor_y = 88;
static bool     s_running;
static lv_timer_t *s_timer;
static int      s_frame;
static int64_t  s_win_start, s_sum_compose, s_sum_blit, s_max_blit;
static int64_t  s_prev_ts;
/* P1-A: 真实 RMS 电平(0..100)与上一档嘴型, 用于把「说话嘴动、静音闭嘴」接到音频链路 */
static volatile uint8_t s_level;
static int      s_last_mouth = -1;

/* 把一张 RGB565A8 贴到 dst 的 (x,y)：XIP 直读 Flash，逐像素 alpha 混合。
 * 仅嘴型叠层仍走这里（待机帧不透明后不再需要 A8 混合）。 */
static void blend_a8(uint8_t *dst, const lv_image_dsc_t *dsc, int x, int y)
{
    int w = dsc->header.w;
    int h = dsc->header.h;
    const uint8_t *color = dsc->data;
    const uint8_t *alpha = color + (size_t)w * h * 2;

    for (int row = 0; row < h; row++) {
        uint16_t *d = (uint16_t *)dst + (size_t)(y + row) * BUF_W + x;
        const uint16_t *s = (const uint16_t *)(color + (size_t)row * w * 2);
        const uint8_t *a = alpha + (size_t)row * w;
        for (int col = 0; col < w; col++) {
            uint8_t av = a[col];
            if (av == 0) {
                continue;
            } else if (av == 255) {
                d[col] = s[col];
            } else {
                uint16_t dr = (d[col] >> 11) & 0x1F, dg = (d[col] >> 5) & 0x3F, db = d[col] & 0x1F;
                uint16_t sr = (s[col] >> 11) & 0x1F, sg = (s[col] >> 5) & 0x3F, sb = s[col] & 0x1F;
                d[col] = (uint16_t)((((sr * av + dr * (255 - av)) / 255) << 11) |
                                    (((sg * av + dg * (255 - av)) / 255) << 5) |
                                    ((sb * av + db * (255 - av)) / 255));
            }
        }
    }
}

static void compose(int idx, int mouth)
{
#if XI_IDLE_HAS_ALPHA
    /* 旧格式兼容：先铺底色（与页面底色一致），再按 alpha 混合 */
    uint16_t bg = (uint16_t)(((XI_IDLE_BG_R & 0xF8) << 8) |
                             ((XI_IDLE_BG_G & 0xFC) << 3) | (XI_IDLE_BG_B >> 3));
    uint16_t *p = (uint16_t *)s_buf;
    for (int i = 0; i < BUF_W * BUF_H; i++) {
        p[i] = bg;
    }
    blend_a8(s_buf, xi_idle_frames[idx], 0, 0);
#else
    /* 不透明 RGB565：一步 memcpy 代替「逐像素 alpha 混合」，这是方案 B 的主要收益 */
    memcpy(s_buf, xi_idle_frames[idx]->data, (size_t)BUF_W * BUF_H * 2);
#endif
    if (mouth >= 0) {
        blend_a8(s_buf, xi_mouth_frames[mouth], MOUTH_DX, MOUTH_DY);
    }
}

/* 跑在 LVGL 任务里：不加新任务/不加新栈，DIRAM 增量只剩定时器与缓冲指针 */
static void xi_char_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (s_buf == NULL) {
        return;
    }

    int idx = s_frame % XI_IDLE_COUNT;
    /* P1-A: 嘴型档位由真实 RMS 电平决定（P0 的固定节奏已移除）。
     * 8..30 -> 0 档, 31..53 -> 1 档, 54..76 -> 2 档, >=77 -> 3 档; <8 视为静音闭嘴。 */
    uint8_t level = s_level;
    int mouth = -1;
    if (level >= 8) {
        mouth = (level - 8) / 23;
        if (mouth > XI_MOUTH_COUNT - 1) mouth = XI_MOUTH_COUNT - 1;
    }
    if (mouth != s_last_mouth) {
        ESP_LOGI(TAG, "嘴型 %d -> %d (电平=%u)", s_last_mouth, mouth, level);
        s_last_mouth = mouth;
    }

    int64_t t0 = esp_timer_get_time();
    int64_t period = (s_prev_ts == 0) ? 0 : t0 - s_prev_ts;
    s_prev_ts = t0;
    compose(idx, mouth);
    int64_t t1 = esp_timer_get_time();
    lcd_blit_rgb565(s_anchor_x + XI_IDLE_X, s_anchor_y + XI_IDLE_Y,
                    BUF_W, BUF_H, (const uint16_t *)s_buf);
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
                 "AI-ANIM: f=%d mouth=%d level=%u compose=%lld.%02lldms blit=%lld.%02lldms(max=%lld.%02lld) "
                 "period=%lld.%02lldms fps=%.2f heap=%uKB psram=%uKB",
                 s_frame, mouth, level,
                 (long long)(s_sum_compose / STAT_FRAMES / 1000),
                 (long long)(s_sum_compose / STAT_FRAMES % 1000 / 10),
                 (long long)(s_sum_blit / STAT_FRAMES / 1000),
                 (long long)(s_sum_blit / STAT_FRAMES % 1000 / 10),
                 (long long)(s_max_blit / 1000), (long long)(s_max_blit % 1000 / 10),
                 (long long)(period / 1000), (long long)(period % 1000 / 10),
                 (double)STAT_FRAMES * 1000000.0 / (double)span,
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
        s_win_start = t2;
        s_sum_compose = s_sum_blit = s_max_blit = 0;
    }
}

void xi_char_start(int canvas_x, int canvas_y)
{
    if (s_running) {
        return;
    }
    unsigned before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);

    s_buf = heap_caps_malloc((size_t)BUF_W * BUF_H * 2, MALLOC_CAP_SPIRAM);
    if (s_buf == NULL) {
        ESP_LOGE(TAG, "%dx%d PSRAM 画布分配失败", BUF_W, BUF_H);
        return;
    }
    s_anchor_x = canvas_x;
    s_anchor_y = canvas_y;
    s_frame = 0;
    s_level = 0;
    s_last_mouth = -1;
    s_win_start = esp_timer_get_time();
    s_prev_ts = 0;
    s_sum_compose = s_sum_blit = s_max_blit = 0;
    s_timer = lv_timer_create(xi_char_timer_cb, FRAME_MS, NULL);
    s_running = true;

    ESP_LOGI(TAG, "资源: idle %d 帧 %dx%d 单帧=%uB 格式=%s; mouth %d 档 %dx%d 单档=%uB",
             XI_IDLE_COUNT, XI_IDLE_W, XI_IDLE_H,
             (unsigned)xi_idle_frames[0]->data_size,
             XI_IDLE_HAS_ALPHA ? "RGB565A8" : "RGB565(不透明/底色烘焙)",
             XI_MOUTH_COUNT, XI_MOUTH_W, XI_MOUTH_H,
             (unsigned)xi_mouth_frames[0]->data_size);
    ESP_LOGI(TAG, "Flash 地址: idle[0]=%p mouth[0]=%p（0x3C 段=Flash 映射，非 RAM）；"
             "屏幕 bbox=(%d,%d)+(%d,%d)，内部堆增量=%dKB",
             (const void *)xi_idle_frames[0]->data, (const void *)xi_mouth_frames[0]->data,
             s_anchor_x + XI_IDLE_X, s_anchor_y + XI_IDLE_Y, BUF_W, BUF_H,
             (int)(before - heap_caps_get_free_size(MALLOC_CAP_INTERNAL)) / 1024);
}

void xi_char_stop(void)
{
    if (!s_running) {
        return;
    }
    if (s_timer != NULL) {
        lv_timer_delete(s_timer);
        s_timer = NULL;
    }
    if (s_buf != NULL) {
        heap_caps_free(s_buf);
        s_buf = NULL;
    }
    s_running = false;
    s_level = 0;
    ESP_LOGI(TAG, "角色渲染已停止，PSRAM 缓冲已释放");
}

void xi_char_set_level(uint8_t level_0_100)
{
    s_level = (level_0_100 > 100) ? 100 : level_0_100;
}

bool xi_char_is_running(void)
{
    return s_running;
}

void xi_l2d_test_open(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x121C28), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(scr, 180, 0);
    lv_obj_set_style_clip_corner(scr, true, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_screen_load(scr);
    lv_refr_now(NULL);
    xi_char_start(60, 88);
}
