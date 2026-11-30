/* Gallery page (thumb strip / main preview / background decode / swipe / delete)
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

#define GALLERY_MAX_IMGS   32      /* 最多 32 张; 缩略图按选择位置开窗解码 + LRU */
#define GALLERY_THUMB_SIZE 56
/* 圆屏(360x360, 圆心 180,180 半径 180)安全区布局:
 *   顶部索引 y=6 / 主预览 180 圆形 y=32..212 / 缩略图条 260x64 @y=216 /
 *   底部操作按钮 208x34 @y=284。
 * 旧版把缩略图条贴在屏幕最底部(y≈284..348, 宽 300): 圆屏 y=348 处可视宽度
 * 只剩约 130px, 两侧缩略图被物理遮挡, 中间那张下半截也被切掉, 再加上缩略图
 * 条目没有点击事件 —— 这就是"点不中图片"的两个根因。 */
#define GALLERY_MAIN_SZ    180
#define GALLERY_STRIP_W    260
#define GALLERY_STRIP_H    64
/* 缩略图解码缩放: 1/8 of 360 ≈ 45px, 单张缓冲 ~4KB, 16 张共 ~64KB */
#define GALLERY_THUMB_SCALE 3

static bool gallery_open;
static bool gallery_ready;
static int gallery_index;
static uint8_t gallery_count;
static char gallery_names[GALLERY_MAX_IMGS][FAT_IMG_NAME_LEN];

/* ---- 缩略图缓存(按相册槽位索引, rebuild 时整体释放) ---- */
typedef struct {
    uint8_t *data;          /* RGB565 解码数据, NULL=未就绪/失败 */
    uint16_t w, h;
    bool decoding;          /* 解码任务进行中 */
    bool failed;            /* 解码失败, 不再重试 */
    lv_obj_t *img_obj;      /* 对应 strip 项中的 lv_image (可能为 NULL) */
    char name[FAT_IMG_NAME_LEN];  /* 本缓存对应的文件名, 用于检测错位 */
    lv_image_dsc_t dsc;   /* 每槽位独立描述符: 共享一个会被后应用者覆盖, 全部缩略图显示最后一张 */
} gallery_thumb_t;
static gallery_thumb_t s_thumbs[GALLERY_MAX_IMGS];
static volatile bool s_thumb_decode_running = false;
static char gallery_selected[FAT_IMG_NAME_LEN];

static lv_obj_t *gallery_overlay;
static lv_obj_t *gallery_preview_frame;
static lv_obj_t *gallery_preview;
static lv_obj_t *gallery_index_label;
static lv_obj_t *gallery_strip;
static lv_obj_t *gallery_empty_label;
static lv_obj_t *gallery_actions;     /* 底部操作按钮容器(设壁纸/删除/退出) */

static uint8_t *gallery_preview_data;
static lv_image_dsc_t gallery_preview_dsc;
static esp_jpeg_image_output_t gallery_outdata;
static volatile bool gallery_decode_busy;
static uint32_t gallery_decode_seq;

typedef struct {
    char path[64];
    uint32_t seq;
} gallery_decode_req_t;

typedef struct {
    uint32_t seq;
    uint8_t *data;
    esp_jpeg_image_output_t out;
    bool ok;
} gallery_decode_result_t;

static void gallery_free_preview_data(void)
{
    if (gallery_preview_data) {
        free(gallery_preview_data);
        gallery_preview_data = NULL;
    }
}

static void gallery_set_index(int index);
static void gallery_request_delete(void);

/* ===================== 缩略图缓存与后台解码 ===================== */
static void gallery_thumb_clear_all(void)
{
    for (int i = 0; i < GALLERY_MAX_IMGS; i++) {
        if (s_thumbs[i].data) {
            free(s_thumbs[i].data);
        }
        s_thumbs[i].data = NULL;
        s_thumbs[i].w = s_thumbs[i].h = 0;
        s_thumbs[i].decoding = false;
        s_thumbs[i].failed = false;
        s_thumbs[i].img_obj = NULL;
        s_thumbs[i].name[0] = '\0';
    }
    s_thumb_decode_running = false;
}

/* 把已缓存的缩略图应用到对应 strip 项的 lv_image */
static void gallery_thumb_apply_to_obj(int idx)
{
    if (idx < 0 || idx >= GALLERY_MAX_IMGS) return;
    gallery_thumb_t *t = &s_thumbs[idx];
    lv_obj_t *img = t->img_obj;
    if (img == NULL || t->data == NULL) return;

    lv_image_dsc_t *dsc = &t->dsc;   /* 每槽位独立描述符 */
    memset(dsc, 0, sizeof(*dsc));
    dsc->header.cf = LV_COLOR_FORMAT_RGB565;
    dsc->header.magic = LV_IMAGE_HEADER_MAGIC;
    dsc->header.w = t->w;
    dsc->header.h = t->h;
    dsc->data_size = (uint32_t)t->w * t->h * 2;
    dsc->data = t->data;
    lv_image_set_src(img, dsc);
    lv_obj_invalidate(img);
}

typedef struct {
    int idx;
    uint8_t *data;
    uint16_t w, h;
    bool ok;
} thumb_result_t;

/* 前向声明: apply_cb 会触发下一轮解码 */
static void gallery_thumb_decode_pump(void);

static void gallery_thumb_apply_cb(void *arg)
{
    thumb_result_t *r = (thumb_result_t *)arg;
    if (r == NULL) { s_thumb_decode_running = false; return; }

    int idx = r->idx;
    if (idx >= 0 && idx < GALLERY_MAX_IMGS && gallery_open) {
        gallery_thumb_t *t = &s_thumbs[idx];
        t->decoding = false;
        if (r->ok && r->data) {
            if (t->data) free(t->data);
            t->data = r->data;
            t->w = r->w;
            t->h = r->h;
            r->data = NULL;   /* 所有权转移 */
            /* 记录本缓存对应的文件名, 供 rebuild 校验复用 */
            snprintf(t->name, sizeof(t->name), "%s", gallery_names[idx]);
            gallery_thumb_apply_to_obj(idx);
        } else {
            t->failed = true;
        }
    } else {
        if (r->data) free(r->data);
    }
    free(r);
    s_thumb_decode_running = false;
    /* 触发下一张待解码的(由 gallery_thumb_decode_pump 驱动) */
    gallery_thumb_decode_pump();
}

/* 后台顺序解码任务: 一次解码一张, 完成后通过 async 回到 LVGL 线程 */
static void gallery_thumb_decode_task(void *arg)
{
    int idx = (int)arg;
    char path[64];
    snprintf(path, sizeof(path), IMG_BASE_PATH "/%s", gallery_names[idx]);

    thumb_result_t *r = calloc(1, sizeof(*r));
    if (r == NULL) {
        s_thumb_decode_running = false;
        return;   /* P4.1: 池内执行, 不可 vTaskDelete */
    }
    r->idx = idx;

    size_t int_before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t ps_before = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    uint8_t *data = NULL;
    esp_jpeg_image_output_t out = {0};
    esp_err_t ret = DecodeImgScaled(path, GALLERY_THUMB_SCALE, &data, &out);
    /* 临时诊断: 定位相册浏览时内部堆被谁打穿 */
    ESP_LOGW("HEAP2", "%s: ret=%s 内部 %u->%uKB (Δ%d) PSRAM %u->%uKB",
             strrchr(path, '/') ? strrchr(path, '/') + 1 : path,
             esp_err_to_name(ret),
             (unsigned)(int_before / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (int)((int64_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL) - (int64_t)int_before) / 1024,
             (unsigned)(ps_before / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    r->ok = (ret == ESP_OK);
    if (r->ok && data) {
        r->data = data;
        r->w = out.width > 0 ? out.width : (360 >> GALLERY_THUMB_SCALE);
        r->h = out.height > 0 ? out.height : (360 >> GALLERY_THUMB_SCALE);
    }

    /* P2-35: 投递失败时回调永不执行。必须在这里释放并复位流水线, 否则
     * 该缩略图永久未解码、s_thumb_decode_running 永久为 true(后续缩略图全停)。
     * 标 failed 让 5s 重试定时器重新驱动; 不在此处递归提交, 避免 LVGL 卡锁时打转。 */
    if (!ui_async_call(gallery_thumb_apply_cb, r)) {
        if (r->data) free(r->data);
        if (r->idx >= 0 && r->idx < GALLERY_MAX_IMGS) {
            s_thumbs[r->idx].decoding = false;
            s_thumbs[r->idx].failed = true;
        }
        s_thumb_decode_running = false;
        free(r);
        ESP_LOGW("GALLERY", "缩略图 UI 投递失败, 已标 failed 等待重试");
    }
    /* P4.1: 池内执行, return 即交还 worker */
}

/* SD 掉线窗口(2-4s)过后自动重试失败的缩略图: 掉线期间 fopen 全失败,
 * 缩略图被标 failed 后原本永久黑图。每 5s 清一次 failed 标志重试。 */
static lv_timer_t *s_thumb_retry_timer = NULL;
static void thumb_retry_timer_cb(lv_timer_t *t)
{
    LV_UNUSED(t);
    if (!gallery_open || s_thumb_decode_running || gallery_count == 0) return;
    bool any = false;
    for (int i = 0; i < gallery_count; i++) {
        if (s_thumbs[i].failed && s_thumbs[i].data == NULL) {
            s_thumbs[i].failed = false;
            any = true;
        }
    }
    if (any) {
        ESP_LOGI("GALLERY", "重试失败的缩略图解码");
        gallery_thumb_decode_pump();
    }
}

/* 缩略图是否落在缩略图条的可视范围内(用绝对坐标判断, 不受滚动/内边距影响) */
static bool gallery_thumb_slot_visible(int idx)
{
    if (gallery_strip == NULL) return false;
    lv_obj_t *item = lv_obj_get_child(gallery_strip, idx);
    if (item == NULL) return false;
    lv_area_t ia, sa;
    lv_obj_get_coords(item, &ia);
    lv_obj_get_coords(gallery_strip, &sa);
    return (ia.x1 < sa.x2 && ia.x2 > sa.x1);
}

/* 扫描缓存, 为下一个"未解码且未失败且未进行中"的槽位启动解码任务 */
static void gallery_thumb_decode_pump(void)
{
    if (s_thumb_decode_running || !gallery_open || gallery_count == 0) return;
    lv_obj_update_layout(gallery_strip);

    for (int i = 0; i < gallery_count; i++) {
        gallery_thumb_t *t = &s_thumbs[i];
        if (t->decoding || t->failed || t->data) continue;
        /* 开窗解码: 解"选中位置 ±2"以及"当前滚动可见"的缩略图。
         * 全量解码在照片多时又慢又占内存; 可见窗口保证手动滑动缩略图条时
         * 露出来的条目也能补解码, 不会一直是占位图标。 */
        if (abs(i - gallery_index) > 2 && !gallery_thumb_slot_visible(i)) continue;
        t->decoding = true;
        s_thumb_decode_running = true;
        /* P4.1: 一次性任务 → worker 池 */
        if (!pages_worker_submit(gallery_thumb_decode_task, (void *)i)) {
            t->decoding = false;
            t->failed = true;
            s_thumb_decode_running = false;
            continue;
        }
        return;   /* 一次只跑一个, 完成回调里会再 pump */
    }
}

static void gallery_shrink_main_ui(bool shrink)
{
    if (shrink) {
        lv_obj_add_flag(guider_ui.image_time, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(guider_ui.image_data, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(guider_ui.image_img_1, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(guider_ui.image_time, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(guider_ui.image_data, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(guider_ui.image_img_1, LV_OBJ_FLAG_HIDDEN);
    }
}

static void gallery_set_main_preview_visible(bool visible);
static void gallery_style_main_preview(void);

static void gallery_update_index_label(void)
{
    if (gallery_index_label == NULL) {
        return;
    }
    if (gallery_count == 0) {
        lv_label_set_text(gallery_index_label, "相册 无图片");
        return;
    }
    char text[32];
    snprintf(text, sizeof(text), "相册 %d / %d", gallery_index + 1, gallery_count);
    lv_label_set_text(gallery_index_label, text);
}

static void gallery_strip_center_active(lv_anim_enable_t anim)
{
    if (gallery_strip == NULL || gallery_count == 0 ||
        gallery_index < 0 || gallery_index >= gallery_count) {
        return;
    }

    lv_obj_t *item = lv_obj_get_child(gallery_strip, gallery_index);
    if (item == NULL) {
        return;
    }

    lv_obj_update_layout(gallery_strip);

    int32_t strip_w = lv_obj_get_width(gallery_strip);
    int32_t item_x = lv_obj_get_x(item);
    int32_t item_w = lv_obj_get_width(item);
    int32_t scroll_x = item_x + item_w / 2 - strip_w / 2;

    if (scroll_x < 0) {
        scroll_x = 0;
    }

    lv_obj_scroll_to_x(gallery_strip, scroll_x, anim);
}

/* 缩略图条目样式：普通/选中两套共享样式。逐条目 set_style 会为每个对象各分配
 * 一份局部样式(32 张缩略图很吃内部 RAM)，共享样式零额外分配。 */
static lv_style_t s_thumb_style;
static lv_style_t s_thumb_sel_style;
static bool s_thumb_styles_ready = false;

static void gallery_thumb_styles_init(void)
{
    if (s_thumb_styles_ready) return;

    lv_style_init(&s_thumb_style);
    lv_style_set_radius(&s_thumb_style, 10);
    lv_style_set_bg_color(&s_thumb_style, lv_color_hex(0x111111));
    lv_style_set_bg_opa(&s_thumb_style, LV_OPA_COVER);
    lv_style_set_border_color(&s_thumb_style, lv_color_hex(0x333333));
    lv_style_set_border_width(&s_thumb_style, 1);
    lv_style_set_pad_all(&s_thumb_style, 2);
    lv_style_set_clip_corner(&s_thumb_style, true);

    lv_style_init(&s_thumb_sel_style);
    lv_style_set_bg_color(&s_thumb_sel_style, lv_color_hex(0x16324F));
    lv_style_set_border_color(&s_thumb_sel_style, lv_color_hex(0x4A90E2));
    lv_style_set_border_width(&s_thumb_sel_style, 3);

    s_thumb_styles_ready = true;
}

static void gallery_refresh_strip_highlight(lv_anim_enable_t scroll_anim)
{
    if (gallery_strip == NULL) {
        return;
    }

    gallery_thumb_styles_init();
    uint32_t child_cnt = lv_obj_get_child_count(gallery_strip);
    for (uint32_t i = 0; i < child_cnt; i++) {
        lv_obj_t *item = lv_obj_get_child(gallery_strip, i);
        bool sel = (i == (uint32_t)gallery_index);
        /* 选中态: 3px 蓝色边框 + 蓝调底色, 缩略图条里一眼可辨;
         * 旧版只有 1~2px 细边框, 在 56px 小图上几乎看不出来 */
        lv_obj_remove_style(item, &s_thumb_sel_style, 0);
        if (sel) {
            lv_obj_add_style(item, &s_thumb_sel_style, 0);
        }
    }

    /* 主预览外圈同步用强调色, 让"当前选中哪张"在上下两处一致 */
    if (gallery_preview_frame) {
        lv_obj_set_style_border_color(gallery_preview_frame,
                                      lv_color_hex(gallery_count ? 0x4A90E2 : 0x333333), 0);
    }

    if (gallery_count > 0 && gallery_index >= 0 && gallery_index < gallery_count) {
        gallery_strip_center_active(scroll_anim);
    }
}

/* 缩略图条目点击: 直接选中该张(之前条目没有 CLICKED 事件, 点击只会冒泡到
 * 只处理长按/双击/手势的外层回调, 所以怎么点都选不中) */
static void gallery_thumb_click_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    lv_event_stop_bubbling(e);
    if (idx < 0 || idx >= gallery_count) {
        return;
    }
    gallery_set_index(idx);
}

/* 缩略图双击: 选中并直接设为壁纸(保留原"双击设壁纸"的快捷操作) */
static void gallery_thumb_double_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    lv_event_stop_bubbling(e);
    if (idx < 0 || idx >= gallery_count) {
        return;
    }
    gallery_set_index(idx);
    app_gallery_apply();
}

static void gallery_rebuild_strip(void)
{
    if (gallery_strip == NULL) {
        return;
    }

    /* 共享样式必须在条目创建前就绪 */
    gallery_thumb_styles_init();

    lv_obj_clean(gallery_strip);
    /* strip 子项被销毁, 缓存里的 img_obj 指针全部失效, 重新绑定 */
    for (int i = 0; i < GALLERY_MAX_IMGS; i++) {
        s_thumbs[i].img_obj = NULL;
    }
    /* 列表可能已变化(增删图片): 槽位文件名与缓存不一致则释放, 避免错位 */
    for (int i = 0; i < GALLERY_MAX_IMGS; i++) {
        const char *cur_name = (i < gallery_count) ? gallery_names[i] : "";
        if (s_thumbs[i].data && strncmp(s_thumbs[i].name, cur_name, FAT_IMG_NAME_LEN) != 0) {
            free(s_thumbs[i].data);
            s_thumbs[i].data = NULL;
            s_thumbs[i].w = s_thumbs[i].h = 0;
            s_thumbs[i].name[0] = '\0';
            s_thumbs[i].failed = false;   /* 名字变了, 允许重新解码 */
        }
        if (i >= gallery_count && s_thumbs[i].data) {
            /* 槽位已超出新列表, 释放 */
            free(s_thumbs[i].data);
            s_thumbs[i].data = NULL;
            s_thumbs[i].w = s_thumbs[i].h = 0;
            s_thumbs[i].name[0] = '\0';
        }
    }

    if (gallery_count == 0) {
        gallery_thumb_clear_all();
        if (gallery_empty_label) {
            lv_obj_remove_flag(gallery_empty_label, LV_OBJ_FLAG_HIDDEN);
        }
        if (gallery_actions) {
            lv_obj_add_flag(gallery_actions, LV_OBJ_FLAG_HIDDEN);
        }
        if (gallery_preview_frame) {
            gallery_set_main_preview_visible(false);
        }
        gallery_update_index_label();
        return;
    }

    if (gallery_empty_label) {
        lv_obj_add_flag(gallery_empty_label, LV_OBJ_FLAG_HIDDEN);
    }
    if (gallery_actions) {
        lv_obj_remove_flag(gallery_actions, LV_OBJ_FLAG_HIDDEN);
    }
    if (gallery_preview_frame) {
        gallery_set_main_preview_visible(true);
    }

    for (int i = 0; i < gallery_count; i++) {
        lv_obj_t *item = lv_obj_create(gallery_strip);
        lv_obj_set_size(item, GALLERY_THUMB_SIZE, GALLERY_THUMB_SIZE);
        lv_obj_add_style(item, &s_thumb_style, 0);
        lv_obj_remove_flag(item, LV_OBJ_FLAG_SCROLLABLE);
        /* 关键: 条目本身必须可点, 并把自己的槽位号带进回调 */
        lv_obj_add_flag(item, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(item, gallery_thumb_click_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)i);
        lv_obj_add_event_cb(item, gallery_thumb_double_cb, LV_EVENT_DOUBLE_CLICKED,
                            (void *)(intptr_t)i);

        /* 缩略图主体: lv_image 居中填充 */
        lv_obj_t *img = lv_image_create(item);
        lv_obj_set_size(img, GALLERY_THUMB_SIZE - 4, GALLERY_THUMB_SIZE - 4);
        lv_obj_center(img);
        lv_image_set_inner_align(img, LV_IMAGE_ALIGN_COVER);
        lv_obj_set_style_radius(img, 8, 0);
        lv_obj_set_style_clip_corner(img, true, 0);
        s_thumbs[i].img_obj = img;

        /* 已有缓存则直接套用; 否则显示占位图标 */
        if (i < GALLERY_MAX_IMGS && s_thumbs[i].data) {
            gallery_thumb_apply_to_obj(i);
        } else {
            lv_obj_t *ph = lv_label_create(item);
            lv_label_set_text(ph, LV_SYMBOL_IMAGE);
            lv_obj_set_style_text_color(ph, lv_color_hex(0x555555), 0);
            lv_obj_center(ph);
            lv_obj_move_background(ph);
        }
    }

    gallery_refresh_strip_highlight(LV_ANIM_OFF);
    gallery_update_index_label();
    /* 启动后台顺序解码缺失的缩略图 */
    gallery_thumb_decode_pump();
}

static void gallery_style_main_preview(void)
{
    if (gallery_preview_frame) {
        lv_obj_set_size(gallery_preview_frame, GALLERY_MAIN_SZ, GALLERY_MAIN_SZ);
        lv_obj_align(gallery_preview_frame, LV_ALIGN_TOP_MID, 0, 32);
        lv_obj_set_style_radius(gallery_preview_frame, GALLERY_MAIN_SZ / 2, 0);
        lv_obj_set_style_clip_corner(gallery_preview_frame, true, 0);
    }

    if (gallery_preview) {
        lv_obj_set_size(gallery_preview, GALLERY_MAIN_SZ, GALLERY_MAIN_SZ);
        lv_obj_center(gallery_preview);
        lv_image_set_inner_align(gallery_preview, LV_IMAGE_ALIGN_COVER);
        lv_image_set_pivot(gallery_preview, lv_pct(50), lv_pct(50));
    }
}

static void gallery_set_main_preview_visible(bool visible)
{
    if (gallery_preview_frame) {
        if (visible) {
            lv_obj_remove_flag(gallery_preview_frame, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(gallery_preview_frame, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void gallery_start_decode_task(uint32_t seq);

static void gallery_apply_preview_ui_cb(void *arg)
{
    gallery_decode_result_t *result = arg;
    gallery_decode_busy = false;

    if (result == NULL) {
        return;
    }

    if (!gallery_open || gallery_preview == NULL || gallery_count == 0 ||
        result->seq != gallery_decode_seq) {
        uint32_t seq = result->seq;
        if (result->data) {
            free(result->data);
        }
        free(result);
        if (seq != gallery_decode_seq) {
            gallery_start_decode_task(gallery_decode_seq);
        }
        return;
    }

    gallery_free_preview_data();

    if (!result->ok || result->data == NULL) {
        lv_image_set_src(gallery_preview, NULL);
        free(result);
        return;
    }

    gallery_preview_data = result->data;
    gallery_outdata = result->out;
    free(result);

    gallery_preview_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    gallery_preview_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    gallery_preview_dsc.header.w = gallery_outdata.width > 0 ? gallery_outdata.width : 360;
    gallery_preview_dsc.header.h = gallery_outdata.height > 0 ? gallery_outdata.height : 360;
    gallery_preview_dsc.data_size = (uint32_t)gallery_preview_dsc.header.w * gallery_preview_dsc.header.h * 2;
    gallery_preview_dsc.data = gallery_preview_data;

    lv_image_set_src(gallery_preview, &gallery_preview_dsc);
    gallery_style_main_preview();
    lv_obj_invalidate(gallery_preview_frame);
}

static void gallery_decode_task(void *arg)
{
    gallery_decode_req_t *req = arg;
    if (req == NULL) {
        gallery_decode_busy = false;
        return;   /* P4.1: 池内执行, 不可 vTaskDelete */
    }

    char path[64];
    uint32_t seq = req->seq;
    strncpy(path, req->path, sizeof(path) - 1);
    path[sizeof(path) - 1] = '\0';
    free(req);

    gallery_decode_result_t *result = calloc(1, sizeof(*result));
    if (result == NULL) {
        gallery_decode_busy = false;
        return;   /* P4.1: 池内执行, 不可 vTaskDelete */
    }
    result->seq = seq;

    /* 大图预览按 180x180 预览框自动选档解码, 避免 4K/1080p 全尺寸爆内存 */
    esp_err_t ret = DecodeImgScaledAuto(path, GALLERY_MAIN_SZ, &result->data, &result->out);
    result->ok = (ret == ESP_OK);
    if (!result->ok) {
        ESP_LOGE("GALLERY", "decode failed: %s", path);
        if (result->data) {
            free(result->data);
            result->data = NULL;
        }
    }

    /* P2-35: 投递失败 → 回调不会运行, 这里补做回调的清理与流水线复位
     * (否则 gallery_decode_busy 永久为 true, 之后换图不再解码)。 */
    if (!ui_async_call(gallery_apply_preview_ui_cb, result)) {
        if (result->data) free(result->data);
        free(result);
        gallery_decode_busy = false;
        if (seq != gallery_decode_seq) {
            gallery_start_decode_task(gallery_decode_seq);
        }
        ESP_LOGW("GALLERY", "预览 UI 投递失败, 已复位解码流水线");
    }
    /* P4.1: 池内执行, return 即交还 worker */
}

static void gallery_start_decode_task(uint32_t seq)
{
    if (!gallery_open || gallery_count == 0 || gallery_index < 0 || gallery_index >= gallery_count) {
        return;
    }

    gallery_decode_req_t *req = malloc(sizeof(*req));
    if (req == NULL) {
        ESP_LOGE("GALLERY", "decode req alloc failed");
        return;
    }

    snprintf(req->path, sizeof(req->path), IMG_BASE_PATH "/%s", gallery_names[gallery_index]);
    req->seq = seq;

    gallery_decode_busy = true;
    /* P4.1: 一次性任务 → worker 池 */
    if (!pages_worker_submit(gallery_decode_task, req)) {
        gallery_decode_busy = false;
        free(req);
        ESP_LOGE("GALLERY", "decode 任务提交失败");
    }
}

static void gallery_load_preview(void)
{
    if (!gallery_open || gallery_count == 0 || gallery_index < 0 || gallery_index >= gallery_count) {
        return;
    }

    gallery_decode_seq++;
    if (gallery_decode_busy) {
        return;
    }

    gallery_start_decode_task(gallery_decode_seq);
}

static void gallery_reload_list_apply(void);

typedef struct {
    uint8_t count;
    char names[GALLERY_MAX_IMGS][FAT_IMG_NAME_LEN];
} gallery_list_result_t;

static void gallery_reload_list_apply_cb(void *arg)
{
    gallery_list_result_t *result = arg;
    if (result == NULL) {
        return;
    }

    if (!gallery_open) {
        free(result);
        return;
    }

    gallery_count = result->count;
    for (int i = 0; i < GALLERY_MAX_IMGS; i++) {
        strncpy(gallery_names[i], result->names[i], FAT_IMG_NAME_LEN - 1);
        gallery_names[i][FAT_IMG_NAME_LEN - 1] = '\0';
    }
    free(result);

    gallery_reload_list_apply();
}

static void gallery_reload_list_task(void *arg)
{
    LV_UNUSED(arg);

    gallery_list_result_t *result = calloc(1, sizeof(*result));
    if (result == NULL) {
        ESP_LOGE("GALLERY", "list result alloc failed");
        return;   /* P4.1: 池内执行, 不可 vTaskDelete */
    }

    result->count = fat_get_all_img_names(result->names, GALLERY_MAX_IMGS);
    /* P2-35: 投递失败时回调不会 free, 这里兜底, 避免每次列表刷新泄漏一份结果 */
    if (!ui_async_call(gallery_reload_list_apply_cb, result)) {
        free(result);
        ESP_LOGW("GALLERY", "列表 UI 投递失败, 已释放结果");
    }
    /* P4.1: 池内执行, return 即交还 worker */
}

static void gallery_reload_list_start(void)
{
    /* P4.1: 一次性任务 → worker 池; 池不可用时降级为 LVGL 线程同步扫描 */
    if (!pages_worker_submit(gallery_reload_list_task, NULL)) {
        ESP_LOGE("GALLERY", "list 任务提交失败, 降级同步扫描");
        gallery_count = fat_get_all_img_names(gallery_names, GALLERY_MAX_IMGS);
        gallery_reload_list_apply();
    }
}

static void gallery_reload_list_apply(void)
{
    if (gallery_count == 0) {
        gallery_index = 0;
        gallery_selected[0] = '\0';
        gallery_rebuild_strip();
        gallery_free_preview_data();
        if (gallery_preview) {
            lv_image_set_src(gallery_preview, NULL);
        }
        return;
    }

    if (gallery_index >= gallery_count) {
        gallery_index = gallery_count - 1;
    }
    if (gallery_index < 0) {
        gallery_index = 0;
    }

    char cur_name[FAT_IMG_NAME_LEN];
    if (nvs_img_filename_copy(cur_name, sizeof(cur_name)) > 0) {
        for (int i = 0; i < gallery_count; i++) {
            if (strcmp(gallery_names[i], cur_name) == 0) {
                gallery_index = i;
                break;
            }
        }
    }

    strncpy(gallery_selected, gallery_names[gallery_index], sizeof(gallery_selected) - 1);
    gallery_selected[sizeof(gallery_selected) - 1] = '\0';
    gallery_rebuild_strip();
    gallery_load_preview();
}

static void gallery_reload_list(void)
{
    gallery_reload_list_start();
}

static void gallery_set_index(int index)
{
    if (gallery_count == 0) {
        return;
    }

    if (index < 0) {
        index = gallery_count - 1;
    } else if (index >= gallery_count) {
        index = 0;
    }

    gallery_index = index;
    strncpy(gallery_selected, gallery_names[gallery_index], sizeof(gallery_selected) - 1);
    gallery_selected[sizeof(gallery_selected) - 1] = '\0';
    gallery_refresh_strip_highlight(LV_ANIM_ON);
    gallery_update_index_label();
    gallery_load_preview();

    gallery_thumb_decode_pump();   /* 选择移动 → 解码新位置 ±2 的缩略图 */
}

static void gallery_delete_current(void)
{
    if (gallery_count == 0 || gallery_index < 0 || gallery_index >= gallery_count) {
        return;
    }

    char path[64];
    snprintf(path, sizeof(path), IMG_BASE_PATH "/%s", gallery_names[gallery_index]);
    if (remove(path) != 0) {
        ESP_LOGE("GALLERY", "delete failed: %s", path);
        return;
    }

    ESP_LOGI("GALLERY", "deleted: %s", path);

    for (int i = gallery_index; i < gallery_count - 1; i++) {
        strncpy(gallery_names[i], gallery_names[i + 1], FAT_IMG_NAME_LEN);
    }
    gallery_count--;

    if (gallery_count == 0) {
        gallery_index = 0;
        gallery_selected[0] = '\0';
        gallery_free_preview_data();
        gallery_rebuild_strip();
        if (gallery_preview) {
            lv_image_set_src(gallery_preview, NULL);
        }
        return;
    }

    if (gallery_index >= gallery_count) {
        gallery_index = gallery_count - 1;
    }

    strncpy(gallery_selected, gallery_names[gallery_index], sizeof(gallery_selected) - 1);
    gallery_selected[sizeof(gallery_selected) - 1] = '\0';
    gallery_rebuild_strip();
    gallery_load_preview();
}

static void gallery_bind_overlay_events(void);

/* ---- 底部操作按钮: 选中任意缩略图后即可直接点按钮, 不用记隐藏手势 ---- */
static void gallery_btn_apply_cb(lv_event_t *e)  { LV_UNUSED(e); app_gallery_apply(); }
static void gallery_btn_delete_cb(lv_event_t *e) { LV_UNUSED(e); gallery_request_delete(); }
static void gallery_btn_close_cb(lv_event_t *e)  { LV_UNUSED(e); app_gallery_close(); }

static lv_obj_t *gallery_action_btn(lv_obj_t *parent, const char *text,
                                    lv_event_cb_t cb, bool danger)
{
    lv_obj_t *btn = lv_btn_create(parent);
    lv_obj_set_size(btn, 66, 32);
    lv_obj_set_style_radius(btn, 16, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(danger ? 0x5A2323 : 0x1A1A1A), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_pad_left(btn, 4, 0);
    lv_obj_set_style_pad_right(btn, 4, 0);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lb = lv_label_create(btn);
    lv_label_set_text(lb, text);
    lv_obj_set_style_text_color(lb, lv_color_hex(0xFFFFFF), 0);
    lv_obj_center(lb);
    fonts_apply_cn(lb);
    return btn;
}

/* 缩略图条滚动时补解码"刚滑进可视区"的条目 */
static void gallery_strip_scroll_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_SCROLL) return;
    gallery_thumb_decode_pump();
}

static void gallery_create_ui(void)
{
    if (gallery_ready) {
        return;
    }

    gallery_overlay = lv_obj_create(guider_ui.image);
    lv_obj_set_size(gallery_overlay, LCD_WID, LCD_HIGH);
    lv_obj_set_pos(gallery_overlay, 0, 0);
    lv_obj_set_style_bg_color(gallery_overlay, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(gallery_overlay, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(gallery_overlay, 0, 0);
    lv_obj_set_style_pad_all(gallery_overlay, 0, 0);
    lv_obj_remove_flag(gallery_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(gallery_overlay, LV_OBJ_FLAG_HIDDEN);
    /* 不再给全屏 overlay 加 radius+clip_corner: 圆屏本身物理遮掉四角,
     * 全屏圆角裁切每帧都要走遮罩; 本页所有控件已统一收进圆内安全区 */

    gallery_preview_frame = lv_obj_create(gallery_overlay);
    lv_obj_set_size(gallery_preview_frame, GALLERY_MAIN_SZ, GALLERY_MAIN_SZ);
    lv_obj_align(gallery_preview_frame, LV_ALIGN_TOP_MID, 0, 32);
    lv_obj_set_style_bg_color(gallery_preview_frame, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(gallery_preview_frame, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(gallery_preview_frame, GALLERY_MAIN_SZ / 2, 0);
    lv_obj_set_style_clip_corner(gallery_preview_frame, true, 0);
    lv_obj_set_style_border_width(gallery_preview_frame, 2, 0);
    lv_obj_set_style_border_color(gallery_preview_frame, lv_color_hex(0x333333), 0);
    lv_obj_set_style_pad_all(gallery_preview_frame, 0, 0);
    lv_obj_remove_flag(gallery_preview_frame, LV_OBJ_FLAG_SCROLLABLE);

    gallery_preview = lv_image_create(gallery_preview_frame);
    gallery_style_main_preview();

    gallery_index_label = lv_label_create(gallery_overlay);
    lv_obj_set_style_text_color(gallery_index_label, lv_color_hex(0xFFFFFF), 0);
    /* 索引放顶部(圆屏 y=6 处可视宽约 172px, 短文本安全) */
    lv_obj_align(gallery_index_label, LV_ALIGN_TOP_MID, 0, 6);
    fonts_apply_cn(gallery_index_label);

    gallery_strip = lv_obj_create(gallery_overlay);
    /* 缩略图条落在圆屏中下部安全区: y=216..280, 该区间可视宽度 ≥298px */
    lv_obj_set_size(gallery_strip, GALLERY_STRIP_W, GALLERY_STRIP_H);
    lv_obj_align(gallery_strip, LV_ALIGN_TOP_MID, 0, 216);
    lv_obj_set_style_bg_color(gallery_strip, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(gallery_strip, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(gallery_strip, 0, 0);
    lv_obj_set_style_pad_column(gallery_strip, 8, 0);
    lv_obj_set_style_pad_all(gallery_strip, 4, 0);
    lv_obj_set_flex_flow(gallery_strip, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(gallery_strip, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scroll_snap_x(gallery_strip, LV_SCROLL_SNAP_CENTER);
    lv_obj_add_flag(gallery_strip, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(gallery_strip, LV_DIR_HOR);
    lv_obj_set_scrollbar_mode(gallery_strip, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(gallery_strip, gallery_strip_scroll_cb, LV_EVENT_SCROLL, NULL);

    /* 底部三个显式入口(选中即生效), 全部落在圆屏可视区内 */
    gallery_actions = lv_obj_create(gallery_overlay);
    lv_obj_set_size(gallery_actions, 208, 34);
    lv_obj_align(gallery_actions, LV_ALIGN_TOP_MID, 0, 284);
    lv_obj_set_style_bg_opa(gallery_actions, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(gallery_actions, 0, 0);
    lv_obj_set_style_pad_all(gallery_actions, 0, 0);
    lv_obj_remove_flag(gallery_actions, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(gallery_actions, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(gallery_actions, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(gallery_actions, 5, 0);
    lv_obj_add_flag(gallery_actions, LV_OBJ_FLAG_HIDDEN);   /* 无图片时隐藏 */
    gallery_action_btn(gallery_actions, "设壁纸", gallery_btn_apply_cb, false);
    gallery_action_btn(gallery_actions, "删除", gallery_btn_delete_cb, true);
    gallery_action_btn(gallery_actions, "退出", gallery_btn_close_cb, false);

    gallery_empty_label = lv_label_create(gallery_overlay);
    lv_label_set_text(gallery_empty_label, "Flash 中暂无图片");
    lv_obj_set_style_text_color(gallery_empty_label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_align(gallery_empty_label, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(gallery_empty_label, LV_OBJ_FLAG_HIDDEN);
    fonts_apply_cn(gallery_empty_label);

    gallery_bind_overlay_events();
    gallery_ready = true;
}

static void gallery_open_impl(void)
{
    if (gallery_open) {
        return;
    }

    gallery_create_ui();
    gallery_open = true;
    gallery_decode_busy = false;
    gallery_decode_seq = 0;
    /* SD 掉线(2-4s)过后自动补齐失败的缩略图 */
    if (s_thumb_retry_timer == NULL) {
        s_thumb_retry_timer = lv_timer_create(thumb_retry_timer_cb, 5000, NULL);
    }
    /* 每次打开重新解码缩略图(避免上次残留与当前列表不一致) */
    gallery_thumb_clear_all();

    gallery_shrink_main_ui(true);
    lv_obj_remove_flag(gallery_overlay, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(gallery_overlay);

    if (gallery_index_label) {
        lv_label_set_text(gallery_index_label, "加载中...");
    }
    if (gallery_preview_frame) {
        gallery_set_main_preview_visible(false);
    }

    gallery_reload_list();
}

static void gallery_close_impl(void)
{
    if (!gallery_open) {
        return;
    }

    gallery_open = false;
    if (s_thumb_retry_timer != NULL) {
        lv_timer_del(s_thumb_retry_timer);
        s_thumb_retry_timer = NULL;
    }
    gallery_decode_busy = false;
    gallery_free_preview_data();
    /* 关闭时释放缩略图缓存, 避免长期占用堆 */
    gallery_thumb_clear_all();

    if (gallery_overlay) {
        lv_obj_add_flag(gallery_overlay, LV_OBJ_FLAG_HIDDEN);
    }

    gallery_shrink_main_ui(false);
}

static void gallery_overlay_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);

    if (code == LV_EVENT_LONG_PRESSED) {
        app_gallery_close();
        return;
    }

    if (code == LV_EVENT_DOUBLE_CLICKED) {
        app_gallery_apply();
        return;
    }

    if (code == LV_EVENT_GESTURE) {
        lv_dir_t dir = lv_indev_get_gesture_dir(lv_indev_active());
        app_gallery_handle_gesture(dir);
    }
}

static void gallery_delete_yes_cb(lv_event_t *e)
{
    lv_obj_t *mbox = (lv_obj_t *)lv_event_get_user_data(e);
    lv_msgbox_close(mbox);
    gallery_delete_current();
}

static void gallery_delete_no_cb(lv_event_t *e)
{
    lv_obj_t *mbox = (lv_obj_t *)lv_event_get_user_data(e);
    lv_msgbox_close(mbox);
}

/* 上滑删除前先弹确认，避免误删（圆屏无撤销） */
static void gallery_request_delete(void)
{
    if (gallery_count == 0) {
        return;
    }
    lv_obj_t *mbox = lv_msgbox_create(gallery_overlay);
    lv_msgbox_add_title(mbox, "删除图片");
    lv_msgbox_add_text(mbox, "确定删除这张图片？此操作不可撤销。");
    lv_obj_t *btn_yes = lv_msgbox_add_footer_button(mbox, "确定");
    lv_obj_add_event_cb(btn_yes, gallery_delete_yes_cb, LV_EVENT_CLICKED, mbox);
    lv_obj_t *btn_no = lv_msgbox_add_footer_button(mbox, "取消");
    lv_obj_add_event_cb(btn_no, gallery_delete_no_cb, LV_EVENT_CLICKED, mbox);
    lv_obj_align(mbox, LV_ALIGN_CENTER, 0, 0);
    fonts_apply_cn_tree(mbox);
}

static void gallery_bind_overlay_events(void)
{
    if (gallery_overlay == NULL) {
        return;
    }

    lv_obj_add_flag(gallery_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(gallery_overlay, gallery_overlay_event_cb, LV_EVENT_ALL, NULL);

    if (gallery_preview_frame) {
        lv_obj_add_flag(gallery_preview_frame, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(gallery_preview_frame, gallery_overlay_event_cb, LV_EVENT_ALL, NULL);
    }
    if (gallery_preview) {
        lv_obj_add_flag(gallery_preview, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(gallery_preview, gallery_overlay_event_cb, LV_EVENT_ALL, NULL);
    }
    if (gallery_strip) {
        lv_obj_add_event_cb(gallery_strip, gallery_overlay_event_cb, LV_EVENT_ALL, NULL);
    }
}

static void gallery_open_async_cb(void *arg)
{
    LV_UNUSED(arg);
    gallery_open_impl();
}

static void gallery_close_async_cb(void *arg)
{
    LV_UNUSED(arg);
    gallery_close_impl();
}

void app_gallery_open(void)
{
    ui_async_call(gallery_open_async_cb, NULL);
}

void app_gallery_close(void)
{
    ui_async_call(gallery_close_async_cb, NULL);
}

void app_gallery_apply(void)
{
    if (!gallery_open || gallery_count == 0 || gallery_selected[0] == '\0') {
        return;
    }

    /* 手动换壁纸 = 显式取消点: 停掉上一次刷卡动作的媒体, 再覆盖壁纸。
     * (LVGL 锁是递归锁, 本线程持有锁时 gif_wallpaper_stop 仍可进入) */
    nfc_action_cancel_current();

    nvs_change_img(gallery_selected);
    app_img_change();
    app_gallery_close();
}

bool app_gallery_is_open(void)
{
    return gallery_open;
}

bool app_gallery_handle_gesture(lv_dir_t dir)
{
    if (!gallery_open) {
        return false;
    }

    switch (dir) {
    case LV_DIR_LEFT:
        gallery_set_index(gallery_index + 1);
        return true;
    case LV_DIR_RIGHT:
        gallery_set_index(gallery_index - 1);
        return true;
    case LV_DIR_TOP:
        gallery_request_delete();
        return true;
    default:
        return false;
    }
}
